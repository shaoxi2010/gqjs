/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Library Test Suite 1: Unified GumQuickVm embedding lifecycle, explicit
 * event-loop & multi-thread VM binding, eval/dofile/bytecode, globals,
 * unified GumQuickFuncDef + GumQuickCall, GumQuickCallback, GumQuickPromise,
 * 4-phase GumQuickBindingDef native classes, multi-VM isolation, interrupt,
 * terminate, hotplug & error recovery.
 */

#include <gumquick.h>
#include <glib/gstdio.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef G_OS_UNIX
# include <sys/stat.h>
#endif
#ifdef __linux__
# include <sys/syscall.h>
#endif

static guint64 test_current_tid(void) {
#ifdef __linux__
    return (guint64)syscall(SYS_gettid);
#else
    return (guint64)(gsize)g_thread_self();
#endif
}

typedef struct {
    gint unhandled_hits;
    gint last_signum;
    gint destroys;
} ExternalSignalTestState;

static void on_ext_sig_unhandled(GumQuickVm *vm, gint signum, gpointer ud) {
    ExternalSignalTestState *st = ud;
    (void)vm;
    st->unhandled_hits++;
    st->last_signum = signum;
}

static void on_ext_sig_destroy(gpointer ud) {
    ExternalSignalTestState *st = ud;
    st->destroys++;
}

static GumQuickVm *new_private_vm(GError **err) {
    GMainContext *ctx = g_main_context_new();
    GumQuickVm *vm = gum_quick_vm_new(ctx, err);
    g_main_context_unref(ctx);
    return vm;
}

/* Host-managed worker thread running its own GMainContext (simulates Qt QThread). */
typedef struct {
    GMutex mutex;
    GCond cond;
    gboolean ready;
    GMainContext *ctx;
    GumQuickVm *vm;
    GThread *thread;
} HostWorkerVm;

static gpointer host_worker_vm_main(gpointer ud) {
    HostWorkerVm *w = ud;
    GError *err = NULL;

    /* Push worker context as thread-default so gum_quick_vm_new(NULL) picks it up. */
    g_main_context_push_thread_default(w->ctx);
    GumQuickVm *vm = gum_quick_vm_new(NULL, &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_main_context(vm) == w->ctx);
    g_assert_true(gum_quick_vm_is_owner_thread(vm));

    g_mutex_lock(&w->mutex);
    w->vm = vm;
    w->ready = TRUE;
    g_cond_signal(&w->cond);
    g_mutex_unlock(&w->mutex);

    gum_quick_vm_run(vm, FALSE);
    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    g_main_context_pop_thread_default(w->ctx);
    return NULL;
}

static void host_worker_vm_start(HostWorkerVm *w, const char *name) {
    memset(w, 0, sizeof(*w));
    g_mutex_init(&w->mutex);
    g_cond_init(&w->cond);
    w->ctx = g_main_context_new();
    w->thread = g_thread_new(name, host_worker_vm_main, w);

    g_mutex_lock(&w->mutex);
    while (!w->ready)
        g_cond_wait(&w->cond, &w->mutex);
    g_mutex_unlock(&w->mutex);
}

static void host_worker_vm_stop(HostWorkerVm *w) {
    gum_quick_vm_quit(w->vm);
    g_thread_join(w->thread);
    g_main_context_unref(w->ctx);
    g_cond_clear(&w->cond);
    g_mutex_clear(&w->mutex);
}

/* ── Shared test helpers ─────────────────────────────────────────────────── */

typedef struct {
    int error_count;
    char *last_msg;
    char *last_stack;
    char *last_file;
    int last_line;
    int log_count;
    GumQuickLogLevel last_level;
    char *last_log;
} CaptureState;

static void capture_reset(CaptureState *st) {
    st->error_count = 0;
    st->log_count = 0;
    st->last_line = 0;
    g_clear_pointer(&st->last_msg, g_free);
    g_clear_pointer(&st->last_stack, g_free);
    g_clear_pointer(&st->last_file, g_free);
    g_clear_pointer(&st->last_log, g_free);
}

static void on_capture_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    CaptureState *st = ud;
    (void)vm;
    st->error_count++;
    g_free(st->last_msg);
    g_free(st->last_stack);
    g_free(st->last_file);
    st->last_msg = g_strdup(info->message ? info->message : "");
    st->last_stack = g_strdup(info->stack ? info->stack : "");
    st->last_file = g_strdup(info->file_name ? info->file_name : "");
    st->last_line = info->line_number;
}

static void on_capture_log(GumQuickVm *vm, GumQuickLogLevel level, const gchar *text, gpointer ud) {
    CaptureState *st = ud;
    (void)vm;
    st->log_count++;
    st->last_level = level;
    g_free(st->last_log);
    st->last_log = g_strdup(text ? text : "");
}

/* ── 1. Single constructor: thread-default (GTK/Qt/QThread) & explicit ctx ─ */

typedef struct {
    GMainLoop *loop;
    GThread *ui_thread;
    gboolean ui_timer_fired;
    gboolean default_done;
    gboolean worker_done;
    gboolean error_seen;
    guint64 default_tid;
    guint64 worker_tid;
} DualLoopState;

static void maybe_quit_dual(DualLoopState *st) {
    if (st->ui_timer_fired && st->default_done && st->worker_done && st->loop != NULL)
        g_main_loop_quit(st->loop);
}

static gboolean on_ui_timer(gpointer ud) {
    DualLoopState *st = ud;
    g_assert_true(g_thread_self() == st->ui_thread);
    st->ui_timer_fired = TRUE;
    maybe_quit_dual(st);
    return G_SOURCE_REMOVE;
}

static gboolean on_guard_timeout(gpointer ud) {
    DualLoopState *st = ud;
    if (st->loop != NULL)
        g_main_loop_quit(st->loop);
    return G_SOURCE_REMOVE;
}

static gboolean on_dual_report_main(gpointer ud) {
    DualLoopState *st = ud;
    maybe_quit_dual(st);
    return G_SOURCE_REMOVE;
}

static JSValue dual_report_fn(GumQuickCall *call, gpointer ud) {
    DualLoopState *st = ud;
    const gchar *tag = NULL;
    guint64 tid = 0;
    if (!gum_quick_call_parse_args(call, "sQ", &tag, &tid))
        return JS_EXCEPTION;
    if (g_strcmp0(tag, "default") == 0) {
        st->default_tid = tid;
        st->default_done = TRUE;
        maybe_quit_dual(st);
    } else if (g_strcmp0(tag, "worker") == 0) {
        st->worker_tid = tid;
        g_atomic_int_set(&st->worker_done, TRUE);
        g_main_context_invoke(NULL, on_dual_report_main, st);
    }
    return JS_UNDEFINED;
}

static void on_dual_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    DualLoopState *st = ud;
    (void)vm;
    fprintf(stderr, "Unexpected error in dual-loop test: %s\n",
            info->stack ? info->stack : info->message);
    st->error_seen = TRUE;
    if (st->loop != NULL)
        g_main_loop_quit(st->loop);
}

static void test_explicit_constructors_and_dual_loops(void) {
    GError *err = NULL;

    /* 1a. Caller-created GMainContext isolated from g_main_context_default() */
    GumQuickVm *priv_vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_main_context(priv_vm) != g_main_context_default());
    g_assert_true(gum_quick_vm_is_owner_thread(priv_vm));
    gum_quick_vm_close(priv_vm);
    gum_quick_vm_unref(priv_vm);

    /* 1b. gum_quick_vm_new(NULL) on main thread (GTK/Qt main loop) +
     *     gum_quick_vm_new(NULL) on worker with pushed thread-default (Qt QThread) */
    DualLoopState st = { 0 };
    st.ui_thread = g_thread_self();
    st.loop = g_main_loop_new(NULL, FALSE);

    GumQuickVm *ui_vm = gum_quick_vm_new(NULL, &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_main_context(ui_vm) == g_main_context_default());
    g_assert_true(gum_quick_vm_is_owner_thread(ui_vm));

    HostWorkerVm worker;
    host_worker_vm_start(&worker, "qt-like-worker");
    g_assert_true(gum_quick_vm_get_main_context(worker.vm) != g_main_context_default());
    g_assert_false(gum_quick_vm_is_owner_thread(worker.vm));

    gum_quick_vm_set_error_handler(ui_vm, on_dual_error, &st, NULL);
    gum_quick_vm_set_error_handler(worker.vm, on_dual_error, &st, NULL);

    gum_quick_vm_register_func(ui_vm, "report", dual_report_fn, 2, &st, NULL);
    gum_quick_vm_register_func(worker.vm, "report", dual_report_fn, 2, &st, NULL);

    const char *ui_src =
        "(async () => {\n"
        "  const r = await Subprocess.exec(['/bin/echo', 'UI_LOOP']);\n"
        "  if (r.stdout.trim() !== 'UI_LOOP') throw new Error('ui subproc');\n"
        "  setTimeout(() => report('default', Process.getTid()), 15);\n"
        "})();\n";
    const char *worker_src =
        "(async () => {\n"
        "  const r = await Subprocess.exec(['/bin/echo', 'WORKER_LOOP']);\n"
        "  if (r.stdout.trim() !== 'WORKER_LOOP') throw new Error('worker subproc');\n"
        "  setTimeout(() => report('worker', Process.getTid()), 15);\n"
        "})();\n";

    g_assert_true(gum_quick_vm_exec(ui_vm, ui_src, "ui.js", &err));
    g_assert_true(gum_quick_vm_exec(worker.vm, worker_src, "worker.js", &err));

    g_timeout_add(10, on_ui_timer, &st);
    guint guard = g_timeout_add(5000, on_guard_timeout, &st);
    g_main_loop_run(st.loop);
    g_source_remove(guard);

    while (g_main_context_iteration(NULL, FALSE)) {}

    g_assert_false(st.error_seen);
    g_assert_true(st.ui_timer_fired);
    g_assert_true(st.default_done);
    g_assert_true(st.worker_done);

    guint64 main_tid = test_current_tid();
    g_assert_cmpuint(st.default_tid, ==, main_tid);
    g_assert_cmpuint(st.worker_tid, !=, main_tid);

    gum_quick_vm_close(ui_vm);
    gum_quick_vm_unref(ui_vm);
    host_worker_vm_stop(&worker);
    g_main_loop_unref(st.loop);

    /* 1c. Explicit GMainLoop context binding via g_main_loop_get_context() */
    GMainContext *custom_ctx = g_main_context_new();
    GMainLoop *custom_loop = g_main_loop_new(custom_ctx, FALSE);
    GumQuickVm *loop_vm = gum_quick_vm_new(g_main_loop_get_context(custom_loop), &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_main_context(loop_vm) == custom_ctx);
    g_assert_true(gum_quick_vm_exec(loop_vm,
        "globalThis.done = false; setTimeout(() => { globalThis.done = true; }, 10);",
        "loop.js", &err));
    gum_quick_vm_run(loop_vm, TRUE);
    GVariant *done = NULL;
    g_assert_true(gum_quick_vm_get_global(loop_vm, "done", &done, &err));
    g_assert_no_error(err);
    g_assert_true(g_variant_get_boolean(done));
    g_variant_unref(done);

    gum_quick_vm_close(loop_vm);
    gum_quick_vm_unref(loop_vm);
    g_main_loop_unref(custom_loop);
    g_main_context_unref(custom_ctx);
}

/* ── 2. eval / exec / dofile / compile / load_bytes / ESM / globals ──────── */

static void test_eval_dofile_bytecode_and_globals(void) {
    GError *err = NULL;
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    GVariant *v1 = NULL;
    g_assert_true(gum_quick_vm_eval(vm, "21 * 2", "calc.js", &v1, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(v1), ==, 42);
    g_variant_unref(v1);

    GVariant *v_undef = NULL;
    g_assert_true(gum_quick_vm_eval(vm, "void 0", "u.js", &v_undef, &err));
    g_assert_no_error(err);
    g_assert_null(v_undef);

    GVariant *v_obj = NULL;
    g_assert_true(gum_quick_vm_eval(vm, "({ name: 'gqjs', nums: [1, 2], opt: null })", "obj.js", &v_obj, &err));
    g_assert_no_error(err);
    g_assert_nonnull(v_obj);
    const gchar *name = NULL;
    g_assert_true(g_variant_lookup(v_obj, "name", "&s", &name));
    g_assert_cmpstr(name, ==, "gqjs");
    g_variant_unref(v_obj);

    g_assert_true(gum_quick_vm_set_global(vm, "App.config.fps", g_variant_new_int32(60), &err));
    g_assert_no_error(err);
    GVariant *fps = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "App.config.fps", &fps, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(fps), ==, 60);
    g_variant_unref(fps);

    g_assert_false(gum_quick_vm_exec(vm, "const = ;", "bad.js", &err));
    g_assert_nonnull(err);
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(vm, "function f() { throw new Error('SYNC_ERR'); } f();", "rt.js", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "SYNC_ERR"));
    g_assert_nonnull(strstr(err->message, "at f"));
    g_clear_error(&err);

    /* compile + load_bytes + classic bytecode returning unsettled Promise */
    GBytes *bc = gum_quick_compile_bytecode("globalThis.fromBc = 99; new Promise(() => {});", "bc.js", &err);
    g_assert_no_error(err);
    g_assert_nonnull(bc);
    g_assert_true(gum_quick_vm_load_bytes(vm, bc, &err));
    g_assert_no_error(err);
    GVariant *from_bc = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "fromBc", &from_bc, &err));
    g_assert_cmpint(g_variant_get_int32(from_bc), ==, 99);
    g_variant_unref(from_bc);

    GBytes *junk = g_bytes_new_static("NOT_BYTECODE_12345", 18);
    g_assert_false(gum_quick_vm_load_bytes(vm, junk, &err));
    g_assert_nonnull(err);
    g_clear_error(&err);
    g_bytes_unref(junk);

    gchar *tmp_dir = g_dir_make_tmp("gqjs-dofile-XXXXXX", &err);
    g_assert_no_error(err);
    gchar *js_path = g_build_filename(tmp_dir, "hello.js", NULL);
    gchar *qjs_path = g_build_filename(tmp_dir, "hello.qjs", NULL);
    g_assert_true(g_file_set_contents(js_path, "globalThis.fromFile = 'JS_OK';", -1, &err));
    gsize bc_len = 0;
    const gchar *bc_data = g_bytes_get_data(bc, &bc_len);
    g_assert_true(g_file_set_contents(qjs_path, bc_data, (gssize)bc_len, &err));
    g_bytes_unref(bc);

    g_assert_true(gum_quick_vm_dofile(vm, js_path, &err));
    GVariant *ff = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "fromFile", &ff, &err));
    g_assert_cmpstr(g_variant_get_string(ff, NULL), ==, "JS_OK");
    g_variant_unref(ff);
    g_assert_true(gum_quick_vm_dofile(vm, qjs_path, &err));

    g_unlink(js_path);
    g_unlink(qjs_path);
    g_rmdir(tmp_dir);
    g_free(js_path);
    g_free(qjs_path);
    g_free(tmp_dir);

    g_assert_true(gum_quick_vm_exec(vm, "export const v = 1; globalThis.esmRan = v + 4;", "mod.mjs", &err));
    GVariant *esm = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "esmRan", &esm, &err));
    g_assert_cmpint(g_variant_get_int32(esm), ==, 5);
    g_variant_unref(esm);

    g_assert_false(gum_quick_vm_exec(vm, "export const x = 1; throw new Error('ESM_BOOM');", "bad.mjs", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "ESM_BOOM"));
    g_clear_error(&err);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
}

/* ── 3. Unified GumQuickFuncDef + GumQuickCall (GVariant, optional, variadic, raw) */

typedef struct {
    int destroy_count;
    int factor;
    GVariant *stolen;
} ModUserData;

static void on_mod_ud_destroy(gpointer ud) {
    ModUserData *m = ud;
    m->destroy_count++;
    g_clear_pointer(&m->stolen, g_variant_unref);
}

static JSValue mod_echo_variant(GumQuickCall *call, gpointer ud) {
    ModUserData *m = ud;
    GVariant *v = NULL;
    if (!gum_quick_call_parse_args(call, "G?", &v))
        return JS_EXCEPTION;
    if (v != NULL && m->stolen == NULL) {
        GVariant *owned = gum_quick_call_steal_variant(call, v);
        m->stolen = g_variant_ref(owned);
        return gum_quick_variant_take_to_js(call->ctx, owned);
    }
    return gum_quick_variant_to_js(call->ctx, v);
}

static JSValue mod_opt_greet(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *who = NULL;
    gint repeat = 1;
    if (!gum_quick_call_parse_args(call, "s?|i", &who, &repeat))
        return JS_EXCEPTION;
    return gum_quick_string_take_to_js(call->ctx,
        g_strdup_printf("hi %s x%d", who ? who : "world", repeat));
}

static JSValue mod_sum_variadic(GumQuickCall *call, gpointer ud) {
    ModUserData *m = ud;
    gint total = 0;
    for (int i = 0; i < call->argc; i++) {
        int32_t x = 0;
        if (JS_ToInt32(call->ctx, &x, call->argv[i]) != 0)
            return JS_EXCEPTION;
        total += x;
    }
    return JS_NewInt32(call->ctx, total * m->factor);
}

static JSValue mod_fast_scale(GumQuickCall *call, gpointer ud) {
    ModUserData *m = ud;
    int32_t x = 0;
    if (call->argc < 1 || JS_ToInt32(call->ctx, &x, call->argv[0]) != 0)
        return gum_quick_call_throw(call, "expected int");
    return JS_NewInt32(call->ctx, x * m->factor);
}

static const GumQuickFuncDef k_mod_unified[] = {
    GUM_QUICK_FUNC("echoVar",     mod_echo_variant, 1),
    GUM_QUICK_FUNC("greet",       mod_opt_greet,    1),
    GUM_QUICK_FUNC("sumVariadic", mod_sum_variadic, 0),
    GUM_QUICK_FUNC("fastScale",   mod_fast_scale,   1),
    GUM_QUICK_FUNC_END,
};

static void test_unified_host_modules_and_args_parse(void) {
    GError *err = NULL;
    ModUserData ud = { .destroy_count = 0, .factor = 3 };

    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    /* One unified GumQuickFuncDef table handles GVariant, optional, variadic, and raw JS */
    gum_quick_vm_register_module(vm, "Demo", k_mod_unified, &ud, on_mod_ud_destroy);

    g_assert_true(gum_quick_vm_exec(vm,
        "const eq = (a, b) => { if (JSON.stringify(a) !== JSON.stringify(b)) throw new Error(JSON.stringify(a) + ' != ' + JSON.stringify(b)); };\n"
        "eq(Demo.echoVar({ a: 1, b: [true, 'x', null] }), { a: 1, b: [true, 'x', null] });\n"
        "eq(Demo.echoVar(null), null);\n"
        "eq(Demo.greet('alice', 2), 'hi alice x2');\n"
        "eq(Demo.greet(null), 'hi world x1');\n"
        "eq(Demo.sumVariadic(1, 2, 3, 4), 30);\n"
        "eq(Demo.fastScale(7), 21);\n",
        "mod_test.js", &err));
    g_assert_no_error(err);

    g_assert_nonnull(ud.stolen);
    g_assert_cmpint(ud.destroy_count, ==, 0);
    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    /* Destroy callback must fire exactly once on VM close */
    g_assert_cmpint(ud.destroy_count, ==, 1);
    g_assert_null(ud.stolen);
}

/* ── 4. Async Host Promises (sync, timer, worker thread, abandoned, close) ─ */

static JSValue async_resolve_sync(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint n = 0;
    if (!gum_quick_call_parse_args(call, "i", &n))
        return JS_EXCEPTION;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    gum_quick_promise_resolve(p, g_variant_new_int32(n * 10));
    gum_quick_promise_unref(p);
    return ret;
}

static gboolean on_async_bytes_timer(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    (void)ctx;
    (void)ud;
    GBytes *b = g_bytes_new_static("PING", 4);
    gum_quick_promise_resolve_bytes(p, b);
    g_bytes_unref(b);
    return G_SOURCE_REMOVE;
}

static JSValue async_bytes_later(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return gum_quick_call_watch_source(call, NULL, g_timeout_source_new(10),
                                       on_async_bytes_timer, NULL, NULL);
}

static gpointer worker_resolve_thread(gpointer ud) {
    GumQuickPromise *p = ud;
    g_usleep(10 * 1000);
    gum_quick_promise_resolve(p, g_variant_new_string("FROM_WORKER"));
    gum_quick_promise_unref(p);
    return NULL;
}

static JSValue async_from_worker(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    GThread *t = g_thread_new("p-worker", worker_resolve_thread, p);
    g_thread_unref(t);
    return ret;
}

static JSValue async_reject_now(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    gum_quick_promise_reject_literal(p, "ASYNC_HOST_DENIED");
    gum_quick_promise_unref(p);
    return ret;
}

static JSValue async_abandoned(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    /* Unref without resolving/rejecting -> must auto-reject safely */
    gum_quick_promise_unref(p);
    return ret;
}

static JSValue async_never_settle(GumQuickCall *call, gpointer ud) {
    GumQuickPromise **slot = ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    *slot = p;
    return ret;
}

static void test_async_host_promises(void) {
    GError *err = NULL;
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    GumQuickPromise *dangling = NULL;
    const GumQuickFuncDef regs[] = {
        GUM_QUICK_FUNC("syncTen",    async_resolve_sync, 1),
        GUM_QUICK_FUNC("bytesLater", async_bytes_later,  0),
        GUM_QUICK_FUNC("rejectNow",  async_reject_now,   0),
        GUM_QUICK_FUNC("abandoned",  async_abandoned,    0),
        GUM_QUICK_FUNC("fromWorker", async_from_worker,  0),
        GUM_QUICK_FUNC_END,
    };
    gum_quick_vm_register_module(vm, "AsyncHost", regs, NULL, NULL);
    gum_quick_vm_register_func(vm, "neverSettle", async_never_settle, 0, &dangling, NULL);

    g_assert_true(gum_quick_vm_exec(vm,
        "(async () => {\n"
        "  const a = await AsyncHost.syncTen(4);\n"
        "  const b = new Uint8Array(await AsyncHost.bytesLater());\n"
        "  const w = await AsyncHost.fromWorker();\n"
        "  let rejMsg = '';\n"
        "  try { await AsyncHost.rejectNow(); } catch (e) { rejMsg = e.message; }\n"
        "  let abMsg = '';\n"
        "  try { await AsyncHost.abandoned(); } catch (e) { abMsg = e.message; }\n"
        "  globalThis.res = `${a}:${b[0]}:${w}:${rejMsg}:${abMsg.includes('abandoned')}`;\n"
        "})();\n",
        "async_host.js", &err));
    gum_quick_vm_run(vm, TRUE);

    GVariant *res = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "res", &res, &err));
    g_assert_nonnull(res);
    g_assert_cmpstr(g_variant_get_string(res, NULL), ==,
                    "40:80:FROM_WORKER:ASYNC_HOST_DENIED:true");
    g_variant_unref(res);

    /* Close VM while a host Promise is still pending -> must not hang or UAF */
    g_assert_true(gum_quick_vm_exec(vm, "neverSettle().catch(() => {});", "hang.js", &err));
    g_assert_nonnull(dangling);
    g_assert_true(gum_quick_vm_has_pending_activity(vm));
    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    /* Post-close resolve & unref must be safe no-ops */
    gum_quick_promise_resolve(dangling, g_variant_new_int32(1));
    gum_quick_promise_unref(dangling);

    /* Cross-thread worker resolve into a host-managed worker VM */
    HostWorkerVm worker;
    host_worker_vm_start(&worker, "promise-worker");
    gum_quick_vm_register_func(worker.vm, "fromWorker", async_from_worker, 0, NULL, NULL);
    g_assert_true(gum_quick_vm_exec(worker.vm,
        "(async () => { globalThis.w = await fromWorker(); })();", "w.js", &err));
    while (gum_quick_vm_has_pending_activity(worker.vm))
        g_usleep(2000);
    GVariant *wv = NULL;
    g_assert_true(gum_quick_vm_get_global(worker.vm, "w", &wv, &err));
    g_assert_nonnull(wv);
    g_assert_cmpstr(g_variant_get_string(wv, NULL), ==, "FROM_WORKER");
    g_variant_unref(wv);
    host_worker_vm_stop(&worker);
}

/* ── 5. GumQuickCallback & C -> JS sync/async calls (re-entrant + post-close) ─ */

typedef struct {
    GumQuickCallback *cb;
    gboolean async_done;
    gchar *async_res;
    gchar *async_err;
    gboolean async_destroyed;
} CallbackTestState;

static JSValue reg_cb_fn(GumQuickCall *call, gpointer ud) {
    CallbackTestState *st = ud;
    JSValue fn = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "F", &fn))
        return JS_EXCEPTION;
    g_clear_pointer(&st->cb, gum_quick_callback_unref);
    st->cb = gum_quick_call_dup_callback(call, fn);
    return JS_UNDEFINED;
}

static JSValue trigger_reentrant_fn(GumQuickCall *call, gpointer ud) {
    CallbackTestState *st = ud;
    gint n = 0;
    GError *err = NULL;
    if (!gum_quick_call_parse_args(call, "i", &n))
        return JS_EXCEPTION;
    GVariant *r = NULL;
    if (!gum_quick_callback_call_va(st->cb, &r, &err, "(i)", n + 1))
        return gum_quick_call_throw_error(call, &err);
    return gum_quick_variant_take_to_js(call->ctx, r);
}

static void on_async_js_call_ready(GVariant *res, const GError *err, gpointer ud) {
    CallbackTestState *st = ud;
    if (res != NULL)
        st->async_res = g_strdup(g_variant_get_string(res, NULL));
    if (err != NULL)
        st->async_err = g_strdup(err->message);
    st->async_done = TRUE;
}

static void on_async_js_call_destroy(gpointer ud) {
    CallbackTestState *st = ud;
    st->async_destroyed = TRUE;
}

static void test_callbacks_and_c_to_js_calls(void) {
    GError *err = NULL;
    CallbackTestState st = { 0 };

    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_register_func(vm, "setCb", reg_cb_fn, 1, &st, NULL);
    gum_quick_vm_register_func(vm, "reenter", trigger_reentrant_fn, 1, &st, NULL);

    g_assert_true(gum_quick_vm_exec(vm,
        "globalThis.counter = {\n"
        "  base: 100,\n"
        "  add(x, y) { return this.base + x + y; },\n"
        "  async greetAsync(who) {\n"
        "    await new Promise(r => setTimeout(r, 10));\n"
        "    return 'hello ' + who;\n"
        "  },\n"
        "  async failAsync() {\n"
        "    await Promise.resolve();\n"
        "    throw new Error('ASYNC_CALL_FAIL');\n"
        "  },\n"
        "  neverFinish() { return new Promise(() => {}); },\n"
        "};\n"
        "setCb(n => n * 2);\n",
        "cb_test.js", &err));

    GVariant *sum = NULL;
    g_assert_true(gum_quick_vm_call_va(vm, "counter.add", &sum, &err, "(ii)", 10, 5));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(sum), ==, 115);
    g_variant_unref(sum);

    g_assert_true(gum_quick_callback_is_valid(st.cb));
    GVariant *cb_res = NULL;
    g_assert_true(gum_quick_callback_call_va(st.cb, &cb_res, &err, "(i)", 21));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(cb_res), ==, 42);
    g_variant_unref(cb_res);

    GVariant *re_res = NULL;
    g_assert_true(gum_quick_vm_eval(vm, "reenter(9)", "re.js", &re_res, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(re_res), ==, 20);
    g_variant_unref(re_res);

    gum_quick_vm_call_async(vm, "counter.greetAsync", g_variant_new("(s)", "lua"),
        on_async_js_call_ready, &st, on_async_js_call_destroy);
    while (!st.async_done)
        gum_quick_vm_pump(vm, TRUE);
    g_assert_cmpstr(st.async_res, ==, "hello lua");
    g_assert_null(st.async_err);
    g_assert_true(st.async_destroyed);

    st.async_done = FALSE;
    st.async_destroyed = FALSE;
    g_clear_pointer(&st.async_res, g_free);
    g_clear_pointer(&st.async_err, g_free);
    gum_quick_vm_call_async(vm, "counter.failAsync", NULL,
        on_async_js_call_ready, &st, on_async_js_call_destroy);
    while (!st.async_done)
        gum_quick_vm_pump(vm, TRUE);
    g_assert_nonnull(st.async_err);
    g_assert_nonnull(strstr(st.async_err, "ASYNC_CALL_FAIL"));
    g_assert_true(st.async_destroyed);

    CallbackTestState unsettled = { 0 };
    gum_quick_vm_call_async(vm, "counter.neverFinish", NULL,
        on_async_js_call_ready, &unsettled, on_async_js_call_destroy);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    g_assert_true(unsettled.async_done);
    g_assert_nonnull(unsettled.async_err);
    g_assert_true(unsettled.async_destroyed);
    g_free(unsettled.async_res);
    g_free(unsettled.async_err);

    g_assert_false(gum_quick_callback_is_valid(st.cb));
    GVariant *after = NULL;
    g_assert_false(gum_quick_callback_call_va(st.cb, &after, &err, "(i)", 1));
    g_assert_null(after);
    g_assert_nonnull(err);
    g_clear_error(&err);
    gum_quick_callback_unref(st.cb);

    g_free(st.async_res);
    g_free(st.async_err);
}

/* ── 6. Three simultaneous live VMs sharing one explicit GMainContext ────── */

static void test_multi_vm_class_isolation(void) {
    GMainContext *ctx = g_main_context_new();
    GError *err = NULL;

    const char *src =
        "globalThis.exercise = function (tag) {\n"
        "  const n = Number(BigInt(tag) + 10n);\n"
        "  const buf = new Int32Array(4); buf[0] = n;\n"
        "  const kf = new KeyFile().loadFromData('[g]\\nk=' + buf[0]);\n"
        "  const h = new Checksum('sha256'); h.update(kf.getString('g', 'k'));\n"
        "  let v = n;\n"
        "  if (typeof SqliteDatabase !== 'undefined') {\n"
        "    const db = SqliteDatabase.open(':memory:');\n"
        "    db.exec('CREATE TABLE t(v INT); INSERT INTO t VALUES(' + n + ')');\n"
        "    v = db.prepare('SELECT v FROM t').step()[0];\n"
        "    db.close();\n"
        "  }\n"
        "  return v + ':' + h.getString().slice(0, 8);\n"
        "};\n";

    GumQuickVm *vms[3];
    for (int i = 0; i < 3; i++) {
        vms[i] = gum_quick_vm_new(ctx, &err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(vms[i], src, "iso.js", &err));
    }

    for (int i = 0; i < 3; i++) {
        GVariant *res = NULL;
        g_assert_true(gum_quick_vm_call_va(vms[i], "exercise", &res, &err, "(i)", (i + 1) * 100));
        g_assert_no_error(err);
        char expect[32];
        snprintf(expect, sizeof(expect), "%d:", (i + 1) * 100 + 10);
        g_assert_true(g_str_has_prefix(g_variant_get_string(res, NULL), expect));
        g_variant_unref(res);
    }

    for (int i = 0; i < 3; i++) {
        gum_quick_vm_close(vms[i]);
        gum_quick_vm_unref(vms[i]);
    }
    g_main_context_unref(ctx);
}

/* ── 7. Direct QuickJS escape hatch & typed log handler ──────────────────── */

static void test_raw_quickjs_scope_and_logs(void) {
    GError *err = NULL;
    CaptureState cap = { 0 };

    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_set_log_handler(vm, on_capture_log, &cap, NULL);

    g_assert_true(gum_quick_vm_exec(vm,
        "console.debug('d'); console.warn('w'); console.error('e');\n"
        "globalThis.readRaw = () => globalThis.HOST_RAW_VAL;\n",
        "raw.js", &err));
    g_assert_cmpint(cap.log_count, ==, 3);
    g_assert_cmpint(cap.last_level, ==, GUM_QUICK_LOG_ERROR);
    g_assert_cmpstr(cap.last_log, ==, "e");

    JSContext *qctx = gum_quick_vm_get_js_context(vm);
    JSRuntime *qrt = gum_quick_vm_get_js_runtime(vm);
    g_assert_nonnull(qctx);
    g_assert_nonnull(qrt);

    g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
    g_assert_nonnull(scope);
    JSValue global_obj = JS_GetGlobalObject(qctx);
    JS_SetPropertyStr(qctx, global_obj, "HOST_RAW_VAL", JS_NewInt32(qctx, 777));
    JSValue fn = JS_GetPropertyStr(qctx, global_obj, "readRaw");
    JSValue ret = JS_Call(qctx, fn, JS_UNDEFINED, 0, NULL);
    g_assert_false(JS_IsException(ret));
    int32_t val = 0;
    g_assert_cmpint(JS_ToInt32(qctx, &val, ret), ==, 0);
    g_assert_cmpint(val, ==, 777);
    JS_FreeValue(qctx, ret);
    JS_FreeValue(qctx, fn);
    JS_FreeValue(qctx, global_obj);
    gum_quick_scope_leave(g_steal_pointer(&scope));

    capture_reset(&cap);
    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
}

/* ── 8. Interrupt infinite JS loop & terminate running worker VM ─────────── */

static JSValue on_spin_started(GumQuickCall *call, gpointer ud) {
    (void)call;
    g_atomic_int_set((gint *)ud, TRUE);
    return JS_UNDEFINED;
}

static void test_interrupt_and_terminate(void) {
    GError *err = NULL;
    gint spin_started = FALSE;
    CaptureState cap = { 0 };

    HostWorkerVm w1;
    host_worker_vm_start(&w1, "spin-worker");
    gum_quick_vm_set_error_handler(w1.vm, on_capture_error, &cap, NULL);
    gum_quick_vm_register_func(w1.vm, "markSpin", on_spin_started, 0, &spin_started, NULL);

    g_assert_true(gum_quick_vm_exec(w1.vm,
        "globalThis.ping = () => 'STILL_ALIVE';\n"
        "setTimeout(() => { markSpin(); while (true) {} }, 5);\n",
        "spin.js", &err));

    while (!g_atomic_int_get(&spin_started))
        g_usleep(1000);
    gum_quick_vm_interrupt(w1.vm);

    GVariant *alive = NULL;
    g_assert_true(gum_quick_vm_call(w1.vm, "ping", NULL, &alive, &err));
    g_assert_no_error(err);
    g_assert_cmpstr(g_variant_get_string(alive, NULL), ==, "STILL_ALIVE");
    g_variant_unref(alive);
    g_assert_cmpint(cap.error_count, ==, 0);
    host_worker_vm_stop(&w1);

    HostWorkerVm w2;
    host_worker_vm_start(&w2, "term-worker");
    g_assert_true(gum_quick_vm_exec(w2.vm, "setInterval(() => {}, 10);", "term.js", &err));
    gum_quick_vm_terminate(w2.vm);
    host_worker_vm_stop(&w2);
    capture_reset(&cap);
}

/* ── 9. Mid-flight cancel on close + 50x rapid VM hotplug ────────────────── */

static JSValue on_armed_fn(GumQuickCall *call, gpointer ud) {
    (void)call;
    *(gboolean *)ud = TRUE;
    return JS_UNDEFINED;
}

static void test_hotplug_50x_and_midflight_cancel(void) {
    GError *err = NULL;

    gboolean armed = FALSE;
    GumQuickVm *pvm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_register_func(pvm, "markArmed", on_armed_fn, 0, &armed, NULL);

    g_assert_true(gum_quick_vm_exec(pvm,
        "(async () => {\n"
        "  const l = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });\n"
        "  const p = Subprocess.spawn(['sleep', '30']);\n"
        "  Subprocess.exec(['sleep', '30']).catch(() => {});\n"
        "  Fs.watch(Path.getTmpDir(), () => {});\n"
        "  Os.Unix.onSignal('SIGUSR1', () => true);\n"
        "  markArmed();\n"
        "  l.accept().catch(() => {});\n"
        "  p.wait().catch(() => {});\n"
        "})();\n",
        "pending.js", &err));
    while (!armed)
        gum_quick_vm_pump(pvm, TRUE);
    g_assert_true(gum_quick_vm_has_pending_activity(pvm));
    gum_quick_vm_close(pvm);
    gum_quick_vm_unref(pvm);

    for (int i = 0; i < 50; i++) {
        GumQuickVm *hvm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(hvm,
            "setInterval(() => {}, 25); globalThis.doubleIt = x => x * 2;",
            "hot.js", &err));
        GVariant *r = NULL;
        g_assert_true(gum_quick_vm_call_va(hvm, "doubleIt", &r, &err, "(i)", i));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(r), ==, i * 2);
        g_variant_unref(r);
        gum_quick_vm_close(hvm);
        gum_quick_vm_unref(hvm);
    }
}

/* ── 10. Handled vs unhandled rejections, stack info & timer error recovery ─ */

static void test_errors_rejections_and_recovery(void) {
    GError *err = NULL;
    CaptureState cap = { 0 };

    GumQuickVm *vm1 = new_private_vm(&err);
    gum_quick_vm_set_error_handler(vm1, on_capture_error, &cap, NULL);
    g_assert_true(gum_quick_vm_exec(vm1,
        "Promise.reject(new Error('IGNORED')).catch(() => {});", "handled.js", &err));
    while (gum_quick_vm_pump(vm1, FALSE)) {}
    g_assert_cmpint(cap.error_count, ==, 0);
    gum_quick_vm_close(vm1);
    gum_quick_vm_unref(vm1);

    capture_reset(&cap);
    GumQuickVm *vm2 = new_private_vm(&err);
    gum_quick_vm_set_error_handler(vm2, on_capture_error, &cap, NULL);
    const char *rej_src =
        "async function asyncFail() {\n"
        "  await Promise.resolve();\n"
        "  throw new Error('UNHANDLED_REJ');\n"
        "}\n"
        "asyncFail();\n";
    g_assert_true(gum_quick_vm_exec(vm2, rej_src, "rej.js", &err));
    while (gum_quick_vm_pump(vm2, FALSE)) {}
    g_assert_cmpint(cap.error_count, ==, 1);
    g_assert_nonnull(strstr(cap.last_msg, "UNHANDLED_REJ"));
    g_assert_nonnull(strstr(cap.last_stack, "asyncFail"));
    g_assert_nonnull(strstr(cap.last_file, "rej"));
    g_assert_cmpint(cap.last_line, ==, 3);
    gum_quick_vm_close(vm2);
    gum_quick_vm_unref(vm2);

    capture_reset(&cap);
    gboolean recovered = FALSE;
    GumQuickVm *vm3 = new_private_vm(&err);
    gum_quick_vm_set_error_handler(vm3, on_capture_error, &cap, NULL);
    gum_quick_vm_register_func(vm3, "markRecovered", on_armed_fn, 0, &recovered, NULL);
    const char *recover_src =
        "setTimeout(() => { throw new Error('TIMER1_ERR'); }, 5);\n"
        "setTimeout(() => { throw 'TIMER2_RAW_STR'; }, 10);\n"
        "setTimeout(() => { markRecovered(); }, 20);\n";
    g_assert_true(gum_quick_vm_exec(vm3, recover_src, "recover.js", &err));
    while (!recovered)
        gum_quick_vm_pump(vm3, TRUE);
    g_assert_cmpint(cap.error_count, ==, 2);
    gum_quick_vm_close(vm3);
    gum_quick_vm_unref(vm3);

    capture_reset(&cap);
}

/* ── 11. Multi-thread parallel VMs (N threads x own VM + cross-thread calls) */

typedef struct {
    int index;
    GumQuickVm *vm;
    GThread *caller_thread;
    guint64 worker_tid;
    GMutex mutex;
    GCond cond;
    gboolean ready;
    GumQuickPromise *ext_promise;
    gboolean async_ok;
} WorkerVmSlot;

static JSValue worker_park_promise(GumQuickCall *call, gpointer ud) {
    WorkerVmSlot *slot = ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;
    g_mutex_lock(&slot->mutex);
    slot->ext_promise = p;
    g_cond_signal(&slot->cond);
    g_mutex_unlock(&slot->mutex);
    return ret;
}

static gpointer worker_vm_thread_main(gpointer ud) {
    WorkerVmSlot *slot = ud;
    GError *err = NULL;

    /* Each worker thread creates its own private-context VM concurrently */
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_is_owner_thread(vm));
    g_assert_true(gum_quick_vm_get_main_context(vm) != g_main_context_default());

    gum_quick_vm_register_func(vm, "parkExternal", worker_park_promise, 0, slot, NULL);

    g_assert_true(gum_quick_vm_exec(vm,
        "globalThis.getInfo = x => ({ tid: String(Process.getTid()), val: x * 2 });\n"
        "globalThis.asyncEcho = async s => {\n"
        "  await new Promise(r => setTimeout(r, 5));\n"
        "  return s + ':' + String(Process.getTid());\n"
        "};\n"
        "globalThis.waitExt = async () => {\n"
        "  const v = await parkExternal();\n"
        "  globalThis.extRes = v + ':' + String(Process.getTid());\n"
        "};\n",
        "worker.js", &err));
    g_assert_no_error(err);

    g_mutex_lock(&slot->mutex);
    slot->worker_tid = test_current_tid();
    slot->vm = vm;
    slot->ready = TRUE;
    g_cond_signal(&slot->cond);
    g_mutex_unlock(&slot->mutex);

    /* Keep worker loop alive until main thread calls gum_quick_vm_quit(vm) */
    gum_quick_vm_run(vm, FALSE);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    return NULL;
}

static void on_worker_async_ready(GVariant *res, const GError *err, gpointer ud) {
    WorkerVmSlot *slot = ud;
    g_assert_true(g_thread_self() == slot->caller_thread);
    g_assert_no_error((GError *)err);
    g_assert_nonnull(res);
    char expected[64];
    snprintf(expected, sizeof(expected), "ping-%d:%" G_GUINT64_FORMAT,
             slot->index, slot->worker_tid);
    g_assert_cmpstr(g_variant_get_string(res, NULL), ==, expected);
    slot->async_ok = TRUE;
}

static gpointer two_vms_one_loop_worker(gpointer ud) {
    guint64 *out_tid = ud;
    GError *err = NULL;
    GMainContext *ctx = g_main_context_new();
    GMainLoop *loop = g_main_loop_new(ctx, FALSE);
    *out_tid = test_current_tid();

    GumQuickVm *vm_a = gum_quick_vm_new(g_main_loop_get_context(loop), &err);
    GumQuickVm *vm_b = gum_quick_vm_new(g_main_loop_get_context(loop), &err);
    g_assert_no_error(err);

    g_assert_true(gum_quick_vm_exec(vm_a,
        "globalThis.res = ''; setTimeout(() => { globalThis.res = 'A:' + Process.getTid(); }, 5);",
        "a.js", &err));
    g_assert_true(gum_quick_vm_exec(vm_b,
        "globalThis.res = ''; setTimeout(() => { globalThis.res = 'B:' + Process.getTid(); }, 10);",
        "b.js", &err));

    while (gum_quick_vm_has_pending_activity(vm_a) || gum_quick_vm_has_pending_activity(vm_b))
        g_main_context_iteration(ctx, TRUE);

    GVariant *ra = NULL, *rb = NULL;
    g_assert_true(gum_quick_vm_get_global(vm_a, "res", &ra, &err));
    g_assert_true(gum_quick_vm_get_global(vm_b, "res", &rb, &err));
    char exp_a[64], exp_b[64];
    snprintf(exp_a, sizeof(exp_a), "A:%" G_GUINT64_FORMAT, *out_tid);
    snprintf(exp_b, sizeof(exp_b), "B:%" G_GUINT64_FORMAT, *out_tid);
    g_assert_cmpstr(g_variant_get_string(ra, NULL), ==, exp_a);
    g_assert_cmpstr(g_variant_get_string(rb, NULL), ==, exp_b);
    g_variant_unref(ra);
    g_variant_unref(rb);

    gum_quick_vm_close(vm_a);
    gum_quick_vm_unref(vm_a);
    gum_quick_vm_close(vm_b);
    gum_quick_vm_unref(vm_b);
    g_main_loop_unref(loop);
    g_main_context_unref(ctx);
    return NULL;
}

static void test_multithread_parallel_vms_and_cross_thread_dispatch(void) {
    enum { N_WORKERS = 4 };
    WorkerVmSlot slots[N_WORKERS];
    GThread *threads[N_WORKERS];
    guint64 main_tid = test_current_tid();
    GError *err = NULL;

    for (int i = 0; i < N_WORKERS; i++) {
        memset(&slots[i], 0, sizeof(slots[i]));
        slots[i].index = i;
        slots[i].caller_thread = g_thread_self();
        g_mutex_init(&slots[i].mutex);
        g_cond_init(&slots[i].cond);
        threads[i] = g_thread_new("vm-worker", worker_vm_thread_main, &slots[i]);
    }

    /* Wait for all 4 worker threads to start their VMs */
    for (int i = 0; i < N_WORKERS; i++) {
        g_mutex_lock(&slots[i].mutex);
        while (!slots[i].ready)
            g_cond_wait(&slots[i].cond, &slots[i].mutex);
        g_mutex_unlock(&slots[i].mutex);
        g_assert_cmpuint(slots[i].worker_tid, !=, main_tid);
        g_assert_false(gum_quick_vm_is_owner_thread(slots[i].vm));
    }

    /* Cross-thread sync calls, compile, async calls, and Promise settlement */
    for (int i = 0; i < N_WORKERS; i++) {
        GVariant *info = NULL;
        g_assert_true(gum_quick_vm_call_va(slots[i].vm, "getInfo", &info, &err, "(i)", 10 + i));
        g_assert_no_error(err);
        const gchar *tid_str = NULL;
        gint val = 0;
        g_assert_true(g_variant_lookup(info, "tid", "&s", &tid_str));
        g_assert_true(g_variant_lookup(info, "val", "i", &val));
        char exp_tid[64];
        snprintf(exp_tid, sizeof(exp_tid), "%" G_GUINT64_FORMAT, slots[i].worker_tid);
        g_assert_cmpstr(tid_str, ==, exp_tid);
        g_assert_cmpint(val, ==, (10 + i) * 2);
        g_variant_unref(info);

        /* Cross-thread compile on non-threaded worker VM */
        GBytes *bc = gum_quick_compile_bytecode("1 + 2", "ct.js", &err);
        g_assert_no_error(err);
        g_assert_nonnull(bc);
        g_bytes_unref(bc);

        /* Cross-thread async C -> JS call */
        char msg[32];
        snprintf(msg, sizeof(msg), "ping-%d", i);
        gum_quick_vm_call_async(slots[i].vm, "asyncEcho", g_variant_new("(s)", msg),
                              on_worker_async_ready, &slots[i], NULL);

        /* Trigger JS awaiting a Promise, then settle that Promise from main thread */
        gum_quick_vm_call_async(slots[i].vm, "waitExt", NULL, NULL, NULL, NULL);

        g_mutex_lock(&slots[i].mutex);
        while (slots[i].ext_promise == NULL)
            g_cond_wait(&slots[i].cond, &slots[i].mutex);
        GumQuickPromise *p = slots[i].ext_promise;
        slots[i].ext_promise = NULL;
        g_mutex_unlock(&slots[i].mutex);

        gum_quick_promise_resolve(p, g_variant_new_string("SETTLED_FROM_MAIN"));
        gum_quick_promise_unref(p);
    }

    for (int i = 0; i < N_WORKERS; i++) {
        while (!slots[i].async_ok)
            g_main_context_iteration(NULL, TRUE);

        /* Verify cross-thread Promise continuation ran on the worker's own thread */
        GVariant *ext = NULL;
        for (int tries = 0; tries < 100 && ext == NULL; tries++) {
            g_assert_true(gum_quick_vm_get_global(slots[i].vm, "extRes", &ext, &err));
            g_assert_no_error(err);
            if (ext == NULL)
                g_usleep(1000);
        }
        g_assert_nonnull(ext);
        char exp_ext[96];
        snprintf(exp_ext, sizeof(exp_ext), "SETTLED_FROM_MAIN:%" G_GUINT64_FORMAT,
                 slots[i].worker_tid);
        g_assert_cmpstr(g_variant_get_string(ext, NULL), ==, exp_ext);
        g_variant_unref(ext);

        gum_quick_vm_quit(slots[i].vm);
        g_thread_join(threads[i]);
        g_cond_clear(&slots[i].cond);
        g_mutex_clear(&slots[i].mutex);
    }

    /* Two VMs sharing one worker thread's GMainLoop */
    guint64 shared_worker_tid = 0;
    GThread *shared_t = g_thread_new("two-vms-loop", two_vms_one_loop_worker,
                                     &shared_worker_tid);
    g_thread_join(shared_t);
    g_assert_cmpuint(shared_worker_tid, !=, 0);
    g_assert_cmpuint(shared_worker_tid, !=, main_tid);
}

/* ── 12. Main-thread setup -> worker-thread handoff (bind_current_thread) ── */

typedef struct {
    GumQuickVm *vm;
    guint64 worker_tid;
    GMutex mutex;
    GCond cond;
    gboolean bound;
} HandoffState;

static gpointer handoff_worker_main(gpointer ud) {
    HandoffState *st = ud;

    gum_quick_vm_bind_current_thread(st->vm);
    g_assert_true(gum_quick_vm_is_owner_thread(st->vm));

    g_mutex_lock(&st->mutex);
    st->worker_tid = test_current_tid();
    st->bound = TRUE;
    g_cond_signal(&st->cond);
    g_mutex_unlock(&st->mutex);

    gum_quick_vm_run(st->vm, FALSE);
    gum_quick_vm_close(st->vm);
    gum_quick_vm_unref(st->vm);
    return NULL;
}

static void test_thread_handoff_bind_current_thread(void) {
    GError *err = NULL;
    HandoffState st = { 0 };
    g_mutex_init(&st.mutex);
    g_cond_init(&st.cond);

    /* Create and configure VM on main thread before handing off */
    st.vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_is_owner_thread(st.vm));
    g_assert_true(gum_quick_vm_exec(st.vm,
        "globalThis.whoRunsMe = () => String(Process.getTid());",
        "handoff.js", &err));

    GThread *worker = g_thread_new("handoff-worker", handoff_worker_main, &st);

    g_mutex_lock(&st.mutex);
    while (!st.bound)
        g_cond_wait(&st.cond, &st.mutex);
    g_mutex_unlock(&st.mutex);

    g_assert_false(gum_quick_vm_is_owner_thread(st.vm));
    GVariant *tid = NULL;
    g_assert_true(gum_quick_vm_call(st.vm, "whoRunsMe", NULL, &tid, &err));
    g_assert_no_error(err);
    char exp[64];
    snprintf(exp, sizeof(exp), "%" G_GUINT64_FORMAT, st.worker_tid);
    g_assert_cmpstr(g_variant_get_string(tid, NULL), ==, exp);
    g_variant_unref(tid);

    gum_quick_vm_quit(st.vm);
    g_thread_join(worker);
    g_cond_clear(&st.cond);
    g_mutex_clear(&st.mutex);
}

/* ── 13. Full 4-phase GumQuickBindingDef native class binding ──────────────── */

typedef struct {
    gchar *name;
    gint value;
    gint *freed_counter;
} SensorInstance;

typedef struct {
    gboolean pending;
    int phase_seq;
    int init_order;
    int flush_order;
    int dispose_order;
    int finalize_order;
    int instances_freed;
} SensorBinding;

static const GumQuickClassDef k_sensor_class;

static void sensor_instance_free(gpointer ptr) {
    SensorInstance *inst = ptr;
    if (inst != NULL) {
        if (inst->freed_counter != NULL)
            (*inst->freed_counter)++;
        g_free(inst->name);
        g_free(inst);
    }
}

static JSValue sensor_ctor(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    const gchar *name = NULL;
    gint initial = 0;
    if (!gum_quick_call_parse_args(call, "s|i", &name, &initial))
        return JS_EXCEPTION;

    SensorInstance *inst = g_new0(SensorInstance, 1);
    inst->name = g_strdup(name);
    inst->value = initial;
    inst->freed_counter = &b->instances_freed;
    return gum_quick_call_new_object(call, &k_sensor_class, inst);
}

static JSValue sensor_read(GumQuickCall *call, gpointer ud) {
    (void)ud;
    SensorInstance *inst = NULL;
    if (!gum_quick_call_unwrap_object(call, &k_sensor_class, (gpointer *)&inst))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, inst->value);
}

static JSValue sensor_name(GumQuickCall *call, gpointer ud) {
    (void)ud;
    SensorInstance *inst = NULL;
    if (!gum_quick_call_unwrap_object(call, &k_sensor_class, (gpointer *)&inst))
        return JS_EXCEPTION;
    return JS_NewString(call->ctx, inst->name);
}

static JSValue sensor_add(GumQuickCall *call, gpointer ud) {
    (void)ud;
    SensorInstance *inst = NULL;
    gint delta = 0;
    if (!gum_quick_call_unwrap_object(call, &k_sensor_class, (gpointer *)&inst))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "i", &delta))
        return JS_EXCEPTION;
    inst->value += delta;
    return JS_NewInt32(call->ctx, inst->value);
}

static JSValue sensor_set_pending(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    gboolean flag = FALSE;
    if (!gum_quick_call_parse_args(call, "t", &flag))
        return JS_EXCEPTION;
    b->pending = flag;
    return JS_UNDEFINED;
}

static const GumQuickFuncDef k_sensor_methods[] = {
    GUM_QUICK_FUNC("read",       sensor_read,        0),
    GUM_QUICK_FUNC("name",       sensor_name,        0),
    GUM_QUICK_FUNC("add",        sensor_add,         1),
    GUM_QUICK_FUNC("setPending", sensor_set_pending, 1),
    GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef k_sensor_class = {
    .name = "Sensor",
    .ctor = sensor_ctor,
    .ctor_length = 2,
    .opaque_destroy = sensor_instance_free,
    .methods = k_sensor_methods,
};

static gboolean sensor_binding_init(GumQuickVm *vm, JSContext *ctx,
                                    JSValueConst global_obj, gpointer ud,
                                    GError **error) {
    (void)ctx;
    (void)error;
    SensorBinding *b = ud;

    b->init_order = ++b->phase_seq;
    return gum_quick_vm_register_class(vm, &k_sensor_class, global_obj, b, NULL);
}

static void sensor_binding_flush(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    SensorBinding *b = ud;
    b->flush_order = ++b->phase_seq;
    b->pending = FALSE;
}

static void sensor_binding_dispose(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    SensorBinding *b = ud;
    b->dispose_order = ++b->phase_seq;
}

static void sensor_binding_finalize(gpointer ud) {
    SensorBinding *b = ud;
    b->finalize_order = ++b->phase_seq;
}

static gboolean sensor_binding_has_pending(gpointer ud) {
    SensorBinding *b = ud;
    return b->pending;
}

static const GumQuickBindingDef k_sensor_binding_def = {
    .name = "Sensor",
    .init = sensor_binding_init,
    .flush = sensor_binding_flush,
    .dispose = sensor_binding_dispose,
    .finalize = sensor_binding_finalize,
    .has_pending_activity = sensor_binding_has_pending,
};

static void test_custom_four_phase_binding_and_native_class(void) {
    GError *err = NULL;
    SensorBinding b = { 0 };

    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    g_assert_true(gum_quick_vm_register_binding(vm, &k_sensor_binding_def, &b, &err));
    g_assert_no_error(err);
    g_assert_cmpint(b.init_order, ==, 1);
    g_assert_false(gum_quick_vm_has_pending_activity(vm));

    g_assert_true(gum_quick_vm_exec(vm,
        "const s1 = new Sensor('temp', 20);\n"
        "const s2 = new Sensor('volt');\n"
        "if (!(s1 instanceof Sensor)) throw new Error('instanceof failed');\n"
        "if (s1.name() !== 'temp' || s1.read() !== 20) throw new Error('init read');\n"
        "if (s1.add(5) !== 25 || s1.read() !== 25) throw new Error('add failed');\n"
        "if (s2.read() !== 0) throw new Error('default initial failed');\n"
        "let badUnwrap = false;\n"
        "try { Sensor.prototype.read.call({}); } catch (_) { badUnwrap = true; }\n"
        "if (!badUnwrap) throw new Error('expected unwrap throw');\n"
        "s1.setPending(true);\n",
        "sensor_test.js", &err));
    g_assert_no_error(err);

    /* Custom binding keepalive must propagate to gum_quick_vm_has_pending_activity() */
    g_assert_true(gum_quick_vm_has_pending_activity(vm));

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);

    /* Verify exact 4-phase GumJS lifecycle order + native instance GC cleanup */
    g_assert_cmpint(b.init_order, ==, 1);
    g_assert_cmpint(b.flush_order, ==, 2);
    g_assert_cmpint(b.dispose_order, ==, 3);
    g_assert_cmpint(b.finalize_order, ==, 4);
    g_assert_cmpint(b.instances_freed, ==, 2);
}

/* ── 14. Host-safe Process.exit, args & scriptPath (never kills C host) ──── */

static void test_host_safe_exit_and_script_args(void) {
    GError *err = NULL;
    CaptureState ec = { 0 };
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_set_error_handler(vm, on_capture_error, &ec, NULL);

    const gchar *args[] = { "--mode", "prod", "file.bin", NULL };
    gum_quick_vm_set_args(vm, 3, args);
    gum_quick_vm_set_script_path(vm, "/opt/app/agent.js");

    gboolean has_exited = TRUE;
    g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &has_exited), ==, 0);
    g_assert_false(has_exited);

    GVariant *check = NULL;
    g_assert_true(gum_quick_vm_eval(vm,
        "JSON.stringify({ args: Process.getArgs(), path: Process.getScriptPath() })",
        "args.js", &check, &err));
    g_assert_no_error(err);
    g_assert_nonnull(strstr(g_variant_get_string(check, NULL), "\"--mode\",\"prod\",\"file.bin\""));
    g_assert_nonnull(strstr(g_variant_get_string(check, NULL), "/opt/app/agent.js"));
    g_variant_unref(check);

    /* Process.setExitCode without Process.exit leaves has_exited == FALSE */
    g_assert_true(gum_quick_vm_exec(vm, "Process.setExitCode(13);", "code.js", &err));
    g_assert_no_error(err);
    g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &has_exited), ==, 13);
    g_assert_false(has_exited);

    /* Process.exit(42) inside try/catch must be uncatchable, silent, and stop timers */
    g_assert_true(gum_quick_vm_exec(vm,
        "globalThis.lateRan = false;\n"
        "setTimeout(() => { globalThis.lateRan = true; }, 20);\n"
        "try { Process.exit(42); } catch (e) { globalThis.caught = true; }\n"
        "globalThis.afterExit = true;\n",
        "exit.js", &err));
    g_assert_no_error(err);

    gum_quick_vm_run(vm, TRUE);
    g_assert_cmpint(ec.error_count, ==, 0);
    g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &has_exited), ==, 42);
    g_assert_true(has_exited);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    capture_reset(&ec);
}

/* ── 15. P0/P1/P2 hardening regressions (new/subclass, BigInt, DataView, mt) ── */

typedef struct {
    GumQuickVm *vm;
    gint compile_ok;
} ConcurrentCompileCtx;

static gpointer concurrent_compile_worker(gpointer ud) {
    ConcurrentCompileCtx *c = ud;
    for (int i = 0; i < 10; i++) {
        GError *err = NULL;
        GBytes *bc = gum_quick_compile_bytecode("1 + 2 + 3;", "mt.js", &err);
        if (bc != NULL) {
            g_atomic_int_inc(&c->compile_ok);
            g_bytes_unref(bc);
        }
        g_clear_error(&err);
    }
    return NULL;
}

static gpointer concurrent_close_worker(gpointer ud) {
    GumQuickVm *vm = ud;
    g_usleep(10 * 1000);
    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    return NULL;
}

static JSValue dyn_version_fn(GumQuickCall *call, gpointer user_data) {
    return JS_NewInt32(call->ctx, GPOINTER_TO_INT(user_data));
}

typedef struct {
    gboolean called;
    gboolean got_error;
    gboolean destroyed;
} AbandonedCallState;

static void on_abandoned_call_ready(GVariant *res, const GError *err, gpointer ud) {
    AbandonedCallState *st = ud;
    st->called = TRUE;
    st->got_error = (res == NULL && err != NULL);
}

static void on_abandoned_call_destroy(gpointer ud) {
    AbandonedCallState *st = ud;
    st->destroyed = TRUE;
}

static gboolean on_custom_loop_watchdog(gpointer ud) {
    g_main_loop_quit(ud);
    return G_SOURCE_REMOVE;
}

static JSValue quit_custom_loop_fn(GumQuickCall *call, gpointer ud) {
    (void)call;
    g_main_loop_quit(ud);
    return JS_UNDEFINED;
}

static void test_hardening_regressions(void) {
    GError *err = NULL;
    SensorBinding b = { 0 };

    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_register_binding(vm, &k_sensor_binding_def, &b, &err));

    /* P1-9: Constructor enforces `new` AND supports ES6 subclassing via new_instance */
    g_assert_true(gum_quick_vm_exec(vm,
        "let threwNoNew = false;\n"
        "try { Sensor('bad'); } catch (e) { threwNoNew = (e instanceof TypeError); }\n"
        "if (!threwNoNew) throw new Error('expected TypeError calling Sensor without new');\n"
        "class ThermalSensor extends Sensor {\n"
        "  constructor(name, v) { super(name, v); this.unit = 'C'; }\n"
        "  describe() { return `${this.name()}=${this.read()}${this.unit}`; }\n"
        "}\n"
        "const ts = new ThermalSensor('cpu', 48);\n"
        "if (!(ts instanceof ThermalSensor) || !(ts instanceof Sensor))\n"
        "  throw new Error('ES6 subclass prototype chain broken');\n"
        "if (ts.describe() !== 'cpu=48C') throw new Error('subclass method failed');\n",
        "subclass.js", &err));
    g_assert_no_error(err);

    /* P1-4: BigInt exact 64-bit signed/unsigned + overflow rejection */
    GVariant *u64v = NULL;
    g_assert_true(gum_quick_vm_eval(vm, "(1n << 63n) + 7n", "u64.js", &u64v, &err));
    g_assert_no_error(err);
    g_assert_nonnull(u64v);
    g_assert_cmpstr(g_variant_get_type_string(u64v), ==, "t");
    g_assert_cmpuint(g_variant_get_uint64(u64v), ==, ((guint64)1 << 63) + 7);
    g_variant_unref(u64v);

    GVariant *ovf = NULL;
    g_assert_false(gum_quick_vm_eval(vm, "1n << 64n", "ovf.js", &ovf, &err));
    g_assert_null(ovf);
    g_assert_nonnull(err);
    g_clear_error(&err);

    /* P1-5: DataView slice -> GVariant 'ay' respects byteOffset & byteLength */
    GVariant *dv = NULL;
    g_assert_true(gum_quick_vm_eval(vm,
        "new DataView(new Uint8Array([9, 10, 20, 30, 99]).buffer, 1, 3)",
        "dv.js", &dv, &err));
    g_assert_no_error(err);
    g_assert_nonnull(dv);
    g_assert_cmpstr(g_variant_get_type_string(dv), ==, "ay");
    gsize dv_len = 0;
    const guint8 *dv_raw = g_variant_get_fixed_array(dv, &dv_len, 1);
    g_assert_cmpuint(dv_len, ==, 3);
    g_assert_cmpuint(dv_raw[0], ==, 10);
    g_assert_cmpuint(dv_raw[2], ==, 30);
    g_variant_unref(dv);

    /* P1-7: Direct isolated compile from background thread while main VM is live */
    ConcurrentCompileCtx cctx = { .vm = vm, .compile_ok = 0 };
    GThread *ct = g_thread_new("mt-compile", concurrent_compile_worker, &cctx);
    g_thread_join(ct);
    g_assert_cmpint(g_atomic_int_get(&cctx.compile_ok), ==, 10);

    /* Final review regressions: embedded NUL dict key & detached ArrayBuffer reject cleanly */
    GVariant *nul_key = NULL;
    g_assert_false(gum_quick_vm_eval(vm, "({ ['a\\0b']: 1 })", "nulkey.js", &nul_key, &err));
    g_assert_null(nul_key);
    g_assert_nonnull(err);
    g_clear_error(&err);

    GVariant *detached = NULL;
    g_assert_false(gum_quick_vm_eval(vm,
        "(() => { const ab = new ArrayBuffer(4); ab.transfer(); return ab; })()",
        "detached.js", &detached, &err));
    g_assert_null(detached);
    g_assert_nonnull(err);
    g_clear_error(&err);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    g_assert_cmpint(b.instances_freed, ==, 1);

    /* Final review regression: TLA module Process.exit(11) before first await exits cleanly */
    CaptureState tla_cap = { 0 };
    GumQuickVm *tla_vm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_set_error_handler(tla_vm, on_capture_error, &tla_cap, NULL);
    g_assert_true(gum_quick_vm_exec(tla_vm,
        "export {}; Process.exit(11); await Promise.resolve();",
        "tla_exit.mjs", &err));
    g_assert_no_error(err);
    gboolean tla_exited = FALSE;
    g_assert_cmpint(gum_quick_vm_get_exit_code(tla_vm, &tla_exited), ==, 11);
    g_assert_true(tla_exited);
    g_assert_cmpint(tla_cap.error_count, ==, 0);
    gum_quick_vm_close(tla_vm);
    gum_quick_vm_unref(tla_vm);
    capture_reset(&tla_cap);

    /* Final review regression: concurrent worker close() unblocks owner-thread vm_run() */
    GumQuickVm *close_vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_exec(close_vm, "setInterval(() => {}, 50);", "close_race.js", &err));
    GThread *closer = g_thread_new("vm-closer", concurrent_close_worker, gum_quick_vm_ref(close_vm));
    gum_quick_vm_run(close_vm, FALSE);
    g_thread_join(closer);
    gum_quick_vm_unref(close_vm);

    /* P0-1/P0-2/P0-5: Host-worker VM rapid terminate + quit + close race */
    for (int i = 0; i < 8; i++) {
        HostWorkerVm tw;
        host_worker_vm_start(&tw, "race-worker");
        g_assert_true(gum_quick_vm_exec(tw.vm, "setInterval(() => {}, 5);", "t.js", &err));
        gum_quick_vm_terminate(tw.vm);
        host_worker_vm_stop(&tw);
    }

    /* Review regressions: GC-owned host entries, ESM regex/template scanner,
     * import.meta.url normalization, and bounded ES-module microtask drain. */
    GumQuickVm *rev_vm = new_private_vm(&err);
    g_assert_no_error(err);

    for (int i = 1; i <= 300; i++) {
        gum_quick_vm_register_func(rev_vm, "dynFn", dyn_version_fn, 0,
            GINT_TO_POINTER(i), NULL);
    }
    GVariant *dyn_res = NULL;
    g_assert_true(gum_quick_vm_eval(rev_vm, "gc(); dynFn();", "dyn.js", &dyn_res, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(dyn_res), ==, 300);
    g_variant_unref(dyn_res);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const re = /['\"]/; const tpl = `a ${\"b\"} c`;\n"
        "export const ok = re.test(\"'\") && tpl === 'a b c';\n"
        "globalThis.esmScanOk = ok;\n",
        "scan.js", &err));
    g_assert_no_error(err);
    GVariant *scan_ok = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "esmScanOk", &scan_ok, &err));
    g_assert_no_error(err);
    g_assert_true(g_variant_get_boolean(scan_ok));
    g_variant_unref(scan_ok);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const obj = { import: { meta: 7 } }; globalThis.nonEsmVal = obj.import.meta;",
        "plain.js", &err));
    g_assert_no_error(err);
    GVariant *non_esm = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "nonEsmVal", &non_esm, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(non_esm), ==, 7);
    g_variant_unref(non_esm);

    /* QuickJS compile-probe ESM detection regressions:
     * 1) Top-level await inside template interpolation (missed by naive lexers)
     * 2) Single-expression async arrow & `let await` stay global scripts
     * 3) UTF-8 BOM + export compiles as module; `.mjs` stays module-scoped
     * 4) Cross-exec `const` redeclaration stays global and fails cleanly
     * 5) When both global and module fail, the more specific error wins */
    g_assert_true(gum_quick_vm_exec(rev_vm,
        "globalThis.tplTla = `val=${await Promise.resolve(42)}`;",
        "tpl_tla.js", &err));
    g_assert_no_error(err);
    gum_quick_vm_run(rev_vm, TRUE);
    GVariant *tpl_tla = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "tplTla", &tpl_tla, &err));
    g_assert_no_error(err);
    g_assert_cmpstr(g_variant_get_string(tpl_tla, NULL), ==, "val=42");
    g_variant_unref(tpl_tla);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const asyncArrow = async () => await Promise.resolve(7);\n"
        "var arrowStaysGlobal = 123;",
        "arrow_global.js", &err));
    g_assert_no_error(err);
    GVariant *arrow_g = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "arrowStaysGlobal", &arrow_g, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(arrow_g), ==, 123);
    g_variant_unref(arrow_g);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "let await = 9; var letAwaitGlobal = await;",
        "let_await.js", &err));
    g_assert_no_error(err);
    GVariant *await_g = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "letAwaitGlobal", &await_g, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(await_g), ==, 9);
    g_variant_unref(await_g);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "\xEF\xBB\xBF" "export const bomVal = 55; globalThis.bomOut = bomVal;",
        "bom_mod.js", &err));
    g_assert_no_error(err);
    GVariant *bom_v = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "bomOut", &bom_v, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(bom_v), ==, 55);
    g_variant_unref(bom_v);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "var mjsPrivate = 1;",
        "scoped.mjs", &err));
    g_assert_no_error(err);
    GVariant *has_mjs = NULL;
    g_assert_true(gum_quick_vm_eval(rev_vm, "'mjsPrivate' in globalThis", "chk.js", &has_mjs, &err));
    g_assert_no_error(err);
    g_assert_false(g_variant_get_boolean(has_mjs));
    g_variant_unref(has_mjs);

    g_assert_true(gum_quick_vm_exec(rev_vm, "const dupConst = 1;", "dup1.js", &err));
    g_assert_no_error(err);
    g_assert_false(gum_quick_vm_exec(rev_vm, "const dupConst = 2;", "dup2.js", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "redeclaration"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "let await = 1;\nconst broken = (",
        "err_global.js", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "err_global.js:2:"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "let await = 1; const broken = (",
        "err_global_1line.js", &err));
    g_assert_nonnull(err);
    g_assert_null(strstr(err->message, "reserved identifier"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "export const broken = (",
        "err_mod.js", &err));
    g_assert_nonnull(err);
    g_assert_null(strstr(err->message, "unsupported keyword: export"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "import { a } from ;",
        "err_imp_1line.js", &err));
    g_assert_nonnull(err);
    g_assert_null(strstr(err->message, "Unexpected token '{'"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "await foo(",
        "err_await_1line.js", &err));
    g_assert_nonnull(err);
    g_assert_null(strstr(err->message, "expecting ';'"));
    g_clear_error(&err);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "import.meta.foo(",
        "err_meta_1line.js", &err));
    g_assert_nonnull(err);
    g_assert_null(strstr(err->message, "import.meta only valid in module code"));
    g_clear_error(&err);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "globalThis.emptyFnameUrl = import.meta.url;",
        "", &err));
    g_assert_no_error(err);
    GVariant *empty_url = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "emptyFnameUrl", &empty_url, &err));
    g_assert_cmpstr(g_variant_get_string(empty_url, NULL), ==, "<eval>");
    g_variant_unref(empty_url);

    g_assert_false(gum_quick_vm_exec(rev_vm,
        "import { x } from './definitely_missing_mod_xyz.js';",
        "err_missing.js", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "definitely_missing_mod_xyz.js"));
    g_clear_error(&err);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "globalThis.evalMetaUrl = import.meta.url; globalThis.evalMetaDir = import.meta.dirname;",
        NULL, &err));
    g_assert_no_error(err);
    GVariant *eval_url = NULL, *eval_dir = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "evalMetaUrl", &eval_url, &err));
    g_assert_true(gum_quick_vm_get_global(rev_vm, "evalMetaDir", &eval_dir, &err));
    g_assert_cmpstr(g_variant_get_string(eval_url, NULL), ==, "<eval>");
    g_assert_cmpstr(g_variant_get_string(eval_dir, NULL), ==, ".");
    g_variant_unref(eval_url);
    g_variant_unref(eval_dir);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "globalThis.spaceMetaUrl = import.meta.url;",
        "/tmp/my dir/a#1.mjs", &err));
    g_assert_no_error(err);
    GVariant *space_url = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "spaceMetaUrl", &space_url, &err));
    g_assert_cmpstr(g_variant_get_string(space_url, NULL), ==, "file:///tmp/my%20dir/a%231.mjs");
    g_variant_unref(space_url);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "export {};\n"
        "let stop = false, n = 0;\n"
        "setTimeout(() => { stop = true; }, 10);\n"
        "function spin() {\n"
        "  n++;\n"
        "  if (stop) globalThis.modMicroCount = n;\n"
        "  else queueMicrotask(spin);\n"
        "}\n"
        "spin();\n",
        "micro_mod.mjs", &err));
    g_assert_no_error(err);
    gum_quick_vm_run(rev_vm, TRUE);
    GVariant *mod_cnt = NULL;
    g_assert_true(gum_quick_vm_get_global(rev_vm, "modMicroCount", &mod_cnt, &err));
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(mod_cnt), >=, 10000);
    g_variant_unref(mod_cnt);

    /* Script.pin() must NOT deadlock close() and Process.exit(0) must still exit cleanly */
    g_assert_true(gum_quick_vm_exec(rev_vm,
        "Script.pin(); setTimeout(() => Process.exit(17), 10);",
        "pinned_exit.js", &err));
    g_assert_no_error(err);
    gum_quick_vm_run(rev_vm, TRUE);
    {
        gboolean exited = FALSE;
        gint code = gum_quick_vm_get_exit_code(rev_vm, &exited);
        g_assert_true(exited);
        g_assert_cmpint(code, ==, 17);
    }

    /* gum_quick_vm_has_signal_handler tracks Os.Unix.onSignal registration and cancellation */
    {
        GumQuickVm *sig_vm = gum_quick_vm_new(NULL, &err);
        g_assert_no_error(err);
        guint dispatches = 99;
        g_assert_false(gum_quick_vm_has_signal_handler(sig_vm, SIGUSR1, &dispatches));
        g_assert_cmpuint(dispatches, ==, 0);
        g_assert_true(gum_quick_vm_exec(sig_vm,
            "globalThis.__sw = Os.Unix.onSignal('SIGUSR1', () => {});",
            "sig.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_signal_handler(sig_vm, SIGUSR1, &dispatches));
        g_assert_true(gum_quick_vm_exec(sig_vm, "globalThis.__sw.cancel();", "sig2.js", &err));
        g_assert_no_error(err);
        g_assert_false(gum_quick_vm_has_signal_handler(sig_vm, SIGUSR1, NULL));
        /* Also verify Script.pin() still closes cleanly without deadlock */
        g_assert_true(gum_quick_vm_exec(sig_vm, "Script.pin();", "pin.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(sig_vm));
        gum_quick_vm_close(sig_vm);
        gum_quick_vm_unref(sig_vm);
    }

    /* gum_quick_vm_set_external_signal / deliver_signal: single-source queuing & destroy */
    {
        ExternalSignalTestState st = { 0 };
        GumQuickVm *ext_vm = new_private_vm(&err);
        g_assert_no_error(err);

        /* Unsupported signal returns FALSE and still runs destroy(ud) */
        g_assert_false(gum_quick_vm_set_external_signal(ext_vm, 99999,
            on_ext_sig_unhandled, &st, on_ext_sig_destroy));
        g_assert_cmpint(st.destroys, ==, 1);
        g_assert_false(gum_quick_vm_deliver_signal(ext_vm, 99999));

        /* Enable external delivery: with no active watcher, deliver_signal returns FALSE */
        g_assert_true(gum_quick_vm_set_external_signal(ext_vm, SIGTERM,
            on_ext_sig_unhandled, &st, on_ext_sig_destroy));
        g_assert_false(gum_quick_vm_deliver_signal(ext_vm, SIGTERM));

        /* Register one-shot JS watcher; queue 2 back-to-back deliveries before pumping */
        g_assert_true(gum_quick_vm_exec(ext_vm,
            "globalThis.sigHits = 0;\n"
            "Os.Unix.onSignal('SIGTERM', () => { globalThis.sigHits++; }, { once: true });\n",
            "ext_sig.js", &err));
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_deliver_signal(ext_vm, SIGTERM));
        g_assert_true(gum_quick_vm_deliver_signal(ext_vm, SIGTERM));
        gum_quick_vm_run(ext_vm, TRUE);

        /* 1st delivery ran JS callback & auto-cancelled; 2nd triggered unhandled_handler */
        GVariant *hits = NULL;
        g_assert_true(gum_quick_vm_get_global(ext_vm, "sigHits", &hits, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(hits), ==, 1);
        g_variant_unref(hits);
        g_assert_cmpint(st.unhandled_hits, ==, 1);
        g_assert_cmpint(st.last_signum, ==, SIGTERM);
        g_assert_false(gum_quick_vm_has_signal_handler(ext_vm, SIGTERM, NULL));

        /* Clearing external signal runs destroy once; re-registering & closing runs destroy again */
        g_assert_true(gum_quick_vm_set_external_signal(ext_vm, SIGTERM, NULL, NULL, NULL));
        g_assert_cmpint(st.destroys, ==, 2);
        g_assert_true(gum_quick_vm_set_external_signal(ext_vm, SIGTERM,
            on_ext_sig_unhandled, &st, on_ext_sig_destroy));
        gum_quick_vm_close(ext_vm);
        gum_quick_vm_unref(ext_vm);
        g_assert_cmpint(st.destroys, ==, 3);
    }

    /* Abandoned Promise in gum_quick_vm_call_async must notify callback with error on GC/close */
    {
        GMainContext *ab_ctx = g_main_context_new();
        GumQuickVm *ab_vm = gum_quick_vm_new(ab_ctx, &err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(ab_vm,
            "globalThis.neverSettle = () => new Promise(() => {});",
            "abandoned.js", &err));
        g_assert_no_error(err);

        AbandonedCallState st_gc = { 0 };
        g_main_context_push_thread_default(ab_ctx);
        gum_quick_vm_call_async(ab_vm, "neverSettle", NULL,
            on_abandoned_call_ready, &st_gc, on_abandoned_call_destroy);
        /* Trigger GC while VM is still live: abandoned Promise finalizes and notifies error. */
        g_assert_true(gum_quick_vm_exec(ab_vm, "gc();", "gc_ab.js", &err));
        g_assert_no_error(err);
        while (g_main_context_iteration(ab_ctx, FALSE)) {}
        g_assert_true(st_gc.called);
        g_assert_true(st_gc.got_error);
        g_assert_true(st_gc.destroyed);

        /* Also test Promise held alive until VM close(). */
        g_assert_true(gum_quick_vm_exec(ab_vm,
            "globalThis.pinnedNever = new Promise(() => {});"
            "globalThis.getPinnedNever = () => globalThis.pinnedNever;",
            "abandoned2.js", &err));
        g_assert_no_error(err);
        AbandonedCallState st_close = { 0 };
        gum_quick_vm_call_async(ab_vm, "getPinnedNever", NULL,
            on_abandoned_call_ready, &st_close, on_abandoned_call_destroy);
        gum_quick_vm_close(ab_vm);
        gum_quick_vm_unref(ab_vm);
        while (g_main_context_iteration(ab_ctx, FALSE)) {}
        g_main_context_pop_thread_default(ab_ctx);
        g_assert_true(st_close.called);
        g_assert_true(st_close.got_error);
        g_assert_true(st_close.destroyed);

        g_main_context_unref(ab_ctx);
    }

    /* Abrupt VM shutdown mid-I/O with multiple concurrent accept()s + catch-retry loop:
     * flush must gate listener CLOSING before cancelling so retries cannot spin/hang shutdown. */
    {
        HostWorkerVm srv_vm;
        CaptureState cap = { 0 };
        gboolean ready = FALSE;
        host_worker_vm_start(&srv_vm, "shutdown-accept");
        gum_quick_vm_set_error_handler(srv_vm.vm, on_capture_error, &cap, NULL);
        g_assert_true(gum_quick_vm_exec(srv_vm.vm,
            "globalThis.acceptLoopReady = false;\n"
            "(async () => {\n"
            "  const l = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });\n"
            "  globalThis.acceptLoopReady = true;\n"
            "  const spin = async () => {\n"
            "    for (let i = 0; i < 10; i++) {\n"
            "      try { await l.accept(); } catch {\n"
            "        try { await l.accept(); } catch { break; }\n"
            "      }\n"
            "    }\n"
            "  };\n"
            "  await Promise.all([spin(), spin(), spin()]);\n"
            "})();\n",
            "shutdown_accept.js", &err));
        g_assert_no_error(err);

        for (int tries = 0; tries < 200; tries++) {
            GVariant *r = NULL;
            g_assert_true(gum_quick_vm_get_global(srv_vm.vm, "acceptLoopReady", &r, &err));
            g_assert_no_error(err);
            ready = r != NULL && g_variant_get_boolean(r);
            g_clear_pointer(&r, g_variant_unref);
            if (ready)
                break;
            g_usleep(5 * 1000);
        }
        g_assert_true(ready);

        host_worker_vm_stop(&srv_vm);
        g_assert_cmpint(cap.error_count, ==, 0);
        capture_reset(&cap);
    }

    /* Custom GMainContext driven via plain g_main_loop_run() (without manual
     * g_main_context_push_thread_default): GIO async calls initiated from JS
     * callbacks must still bind completions to core->js_context and never hang. */
    {
        GMainContext *custom_ctx = g_main_context_new();
        GMainLoop *custom_loop = g_main_loop_new(custom_ctx, FALSE);
        GumQuickVm *custom_vm = gum_quick_vm_new(custom_ctx, &err);
        g_assert_no_error(err);

        CaptureState cap = { 0 };
        gum_quick_vm_set_error_handler(custom_vm, on_capture_error, &cap, NULL);
        gum_quick_vm_register_func(custom_vm, "quitCustomLoop",
            quit_custom_loop_fn, 0, custom_loop, NULL);

        GSource *watchdog = g_timeout_source_new(3000);
        g_source_set_callback(watchdog, on_custom_loop_watchdog,
            custom_loop, NULL);
        g_source_attach(watchdog, custom_ctx);

        g_assert_true(gum_quick_vm_exec(custom_vm,
            "globalThis.customLoopOk = false;\n"
            "setTimeout(async () => {\n"
            "  const txt = await File.readContents('/proc/self/stat', { encoding: 'utf8' });\n"
            "  const srv = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });\n"
            "  const [peer, cli] = await Promise.all([\n"
            "    srv.accept({ timeout: 2000 }),\n"
            "    Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port, timeout: 2000 }),\n"
            "  ]);\n"
            "  await cli.output.writeAll(new Uint8Array([7, 8]));\n"
            "  const got = new Uint8Array(await peer.input.readAll(2));\n"
            "  await cli.close();\n"
            "  await peer.close();\n"
            "  await srv.close();\n"
            "  globalThis.customLoopOk = (txt.length > 0 && got[0] === 7 && got[1] === 8);\n"
            "  quitCustomLoop();\n"
            "}, 5);\n",
            "custom_loop_gio.js", &err));
        g_assert_no_error(err);

        /* Intentionally do NOT push custom_ctx as thread-default before running. */
        g_main_loop_run(custom_loop);
        g_source_destroy(watchdog);
        g_source_unref(watchdog);

        GVariant *ok = NULL;
        g_assert_true(gum_quick_vm_get_global(custom_vm, "customLoopOk", &ok, &err));
        g_assert_no_error(err);
        g_assert_nonnull(ok);
        g_assert_true(g_variant_get_boolean(ok));
        g_variant_unref(ok);
        g_assert_cmpint(cap.error_count, ==, 0);
        capture_reset(&cap);

        gum_quick_vm_close(custom_vm);
        gum_quick_vm_unref(custom_vm);
        g_main_loop_unref(custom_loop);
        g_main_context_unref(custom_ctx);
    }

    gum_quick_vm_close(rev_vm);
    gum_quick_vm_unref(rev_vm);
}

/* ── 16. Public GumQuickResource & unified GumQuickPromise foundation ─────── */

typedef struct {
    GMutex lock;
    GCond cond;
    GPtrArray *events;
    guint64 js_tid;
    gint on_cancel_count;
    gint destroy_count;
    gint user_data_freed_on_js;
    gint active_serial_workers;
    gint max_serial_workers;
    gboolean job2_entered_worker;
    gboolean vm_close_work_entered;
    gboolean vm_close_work_finished_before_destroy;
    gboolean vm_close_work_done;
    gboolean vm_close_finish_or_js_ran;
} FoundationLog;

static void fl_init(FoundationLog *log) {
    memset(log, 0, sizeof(*log));
    g_mutex_init(&log->lock);
    g_cond_init(&log->cond);
    log->events = g_ptr_array_new_with_free_func(g_free);
    log->js_tid = test_current_tid();
}

static void fl_clear(FoundationLog *log) {
    g_clear_pointer(&log->events, g_ptr_array_unref);
    g_cond_clear(&log->cond);
    g_mutex_clear(&log->lock);
}

static void fl_reset_events(FoundationLog *log) {
    g_mutex_lock(&log->lock);
    g_ptr_array_set_size(log->events, 0);
    g_mutex_unlock(&log->lock);
}

static void fl_push(FoundationLog *log, const gchar *ev) {
    g_mutex_lock(&log->lock);
    g_ptr_array_add(log->events, g_strdup(ev));
    g_mutex_unlock(&log->lock);
}

static gchar *fl_join(FoundationLog *log) {
    GString *s = g_string_new(NULL);
    g_mutex_lock(&log->lock);
    for (guint i = 0; i < log->events->len; i++) {
        if (i > 0)
            g_string_append_c(s, ',');
        g_string_append(s, g_ptr_array_index(log->events, i));
    }
    g_mutex_unlock(&log->lock);
    return g_string_free(s, FALSE);
}

typedef struct {
    FoundationLog *log;
    gchar *tag;
    gboolean closed;
} TestResHandle;

typedef struct {
    FoundationLog *log;
} FoundationModule;

static const GumQuickClassDef k_fm_sync_parent_cls;
static const GumQuickClassDef k_fm_sync_child_cls;
static const GumQuickClassDef k_fm_async_parent_cls;
static const GumQuickClassDef k_fm_async_child_cls;
static const GumQuickClassDef k_fm_keepalive_cls;
static const GumQuickClassDef k_fm_serial_cls;

static gboolean test_res_sync_close(gpointer handle, GError **error) {
    TestResHandle *h = handle;
    gchar *ev;
    (void)error;
    h->closed = TRUE;
    ev = g_strdup_printf("%s:close_sync", h->tag);
    fl_push(h->log, ev);
    g_free(ev);
    return TRUE;
}

static void test_res_destroy(gpointer handle) {
    TestResHandle *h = handle;
    gchar *ev = g_strdup_printf("%s:destroy", h->tag);
    fl_push(h->log, ev);
    g_free(ev);
    g_atomic_int_inc(&h->log->destroy_count);
    if (g_strcmp0(h->tag, "drain-res") == 0)
        h->log->vm_close_work_finished_before_destroy = h->log->vm_close_work_done;
    g_free(h->tag);
    g_free(h);
}

static const GumQuickResourceOps k_test_sync_ops = {
    .close_sync = test_res_sync_close,
    .destroy = test_res_destroy,
};

static gboolean test_async_close_complete(gpointer ud) {
    GumQuickResource *res = ud;
    TestResHandle *h = gum_quick_resource_get_handle(res);
    gchar *ev = g_strdup_printf("%s:close_async_done", h->tag);
    fl_push(h->log, ev);
    g_free(ev);
    /* Call twice to verify atomic CAS idempotency. */
    gum_quick_resource_finish_close(res, NULL);
    gum_quick_resource_finish_close(res, NULL);
    return G_SOURCE_REMOVE;
}

static void test_res_async_close(GumQuickResource *res, gpointer handle) {
    TestResHandle *h = handle;
    gchar *ev = g_strdup_printf("%s:close_async_start", h->tag);
    fl_push(h->log, ev);
    g_free(ev);

    GSource *src = g_timeout_source_new(10);
    g_source_set_callback(src, test_async_close_complete,
                          gum_quick_resource_ref(res),
                          (GDestroyNotify)gum_quick_resource_unref);
    g_source_attach(src, g_main_context_get_thread_default());
    g_source_unref(src);
}

static const GumQuickResourceOps k_test_async_ops = {
    .close_async = test_res_async_close,
    .destroy = test_res_destroy,
};

static void test_keepalive_on_cancel(gpointer handle) {
    TestResHandle *h = handle;
    g_atomic_int_inc(&h->log->on_cancel_count);
    fl_push(h->log, "keepalive:on_cancel");
}

static const GumQuickResourceOps k_test_keepalive_ops = {
    .on_cancel = test_keepalive_on_cancel,
    .destroy = test_res_destroy,
};

static JSValue fm_new_sync_parent(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    const gchar *tag = "parent";
    if (!gum_quick_call_parse_args(call, "|s", &tag))
        return JS_EXCEPTION;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup(tag);
    return gum_quick_resource_wrap(call->vm, &k_fm_sync_parent_cls, h, NULL, NULL);
}

static JSValue fm_sync_parent_make_child(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    GumQuickResource *parent_res = NULL;
    const gchar *tag = "child";
    if (!gum_quick_call_unwrap_resource(call, &k_fm_sync_parent_cls, FALSE,
                                        &parent_res, NULL))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "|s", &tag))
        return JS_EXCEPTION;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup(tag);
    return gum_quick_resource_wrap(call->vm, &k_fm_sync_child_cls, h, parent_res, NULL);
}

static JSValue fm_sync_parent_close(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    GError *err = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_sync_parent_cls, FALSE, &res, NULL))
        return JS_EXCEPTION;
    if (!gum_quick_resource_close_sync(res, &err)) {
        JSValue ex = gum_quick_call_throw(call, "%s", err->message);
        g_clear_error(&err);
        return ex;
    }
    return JS_UNDEFINED;
}

static JSValue fm_sync_child_ping(GumQuickCall *call, gpointer ud) {
    (void)ud;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_sync_child_cls, TRUE, NULL, NULL))
        return JS_EXCEPTION;
    return JS_NewString(call->ctx, "ok");
}

static JSValue fm_sync_child_is_open(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_sync_child_cls, FALSE, &res, NULL))
        return JS_EXCEPTION;
    return JS_NewBool(call->ctx, gum_quick_resource_is_open(res));
}

static JSValue fm_new_async_parent(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup("aparent");
    return gum_quick_resource_wrap(call->vm, &k_fm_async_parent_cls, h, NULL, NULL);
}

static JSValue fm_async_parent_make_child(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    GumQuickResource *parent_res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_async_parent_cls, TRUE,
                                        &parent_res, NULL))
        return JS_EXCEPTION;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup("achild");
    return gum_quick_resource_wrap(call->vm, &k_fm_async_child_cls, h, parent_res, NULL);
}

static JSValue fm_async_parent_close(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_async_parent_cls, FALSE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    return gum_quick_call_close_resource_async(call, res, JS_TRUE);
}

static JSValue fm_async_child_close(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_async_child_cls, FALSE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    return gum_quick_call_close_resource_async(call, res, JS_TRUE);
}

static gboolean fm_timer_resolve(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    (void)ctx;
    (void)ud;
    gum_quick_promise_resolve(p, g_variant_new_string("timer-done"));
    return G_SOURCE_REMOVE;
}

static void fm_ud_destroy_check_js(gpointer ud) {
    FoundationLog *log = ud;
    g_assert_cmpuint(test_current_tid(), ==, log->js_tid);
    g_atomic_int_inc(&log->user_data_freed_on_js);
}

static JSValue fm_async_child_wait(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    GumQuickResource *res = NULL;
    guint delay_ms = 500;
    JSValueConst opts = JS_UNDEFINED;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_async_child_cls, TRUE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    if (!gum_quick_call_parse_args(call, "|uv", &delay_ms, &opts))
        return gum_quick_call_reject_exception(call);

    const GumQuickPromiseOptions popts = { .resource = res, .js_options = &opts };
    return gum_quick_call_watch_source(call, &popts, g_timeout_source_new(delay_ms),
                                       fm_timer_resolve, m->log, fm_ud_destroy_check_js);
}

static JSValue fm_async_child_abandon(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_async_child_cls, TRUE, &res, NULL))
        return gum_quick_call_reject_exception(call);

    const GumQuickPromiseOptions popts = { .resource = res };
    GumQuickPromise *p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, &popts, &p);
    if (p == NULL)
        return js_p;
    gum_quick_promise_unref(p);
    return js_p;
}

static JSValue fm_new_keepalive(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup("keepalive");
    return gum_quick_resource_wrap(call->vm, &k_fm_keepalive_cls, h, NULL, NULL);
}

static JSValue fm_keepalive_close(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_keepalive_cls, FALSE, &res, NULL))
        return JS_EXCEPTION;
    gum_quick_resource_close_sync(res, NULL);
    return JS_UNDEFINED;
}

static JSValue fm_attach_timer(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    guint delay_ms = 10;
    JSValueConst opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "u|v", &delay_ms, &opts))
        return gum_quick_call_reject_exception(call);

    const GumQuickPromiseOptions popts = { .js_options = &opts };
    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, &popts, &p);
    if (p == NULL)
        return js_p;

    gum_quick_promise_watch_source(p, g_timeout_source_new(delay_ms),
                                   fm_timer_resolve, m->log, fm_ud_destroy_check_js);
    return js_p;
}

static gpointer fm_reject_gerror_worker(gpointer ud) {
    GumQuickPromise *p = ud;
    g_usleep(5000);
    GError *err = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                      "denied-from-thread");
    gum_quick_promise_reject(p, err);
    g_error_free(err);
    gum_quick_promise_unref(p);
    return NULL;
}

static JSValue fm_reject_gerror_from_thread(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return js_p;
    GThread *t = g_thread_new("gerr-worker", fm_reject_gerror_worker, p);
    g_thread_unref(t);
    return js_p;
}

typedef struct {
    FoundationLog *log;
    gint id;
    guint sleep_ms;
    gboolean ignore_cancel;
    gboolean serialized;
    guint64 worker_tid;
} ThreadTaskData;

static void fm_thread_task_destroy(gpointer ud) {
    ThreadTaskData *d = ud;
    g_assert_cmpuint(test_current_tid(), ==, d->log->js_tid);
    g_atomic_int_inc(&d->log->user_data_freed_on_js);
    g_free(d);
}

static gboolean fm_thread_work(gpointer handle, gpointer task_data,
                               GCancellable *cancellable, GError **error) {
    ThreadTaskData *d = task_data;
    (void)handle;

    d->worker_tid = test_current_tid();
    g_assert_cmpuint(d->worker_tid, !=, d->log->js_tid);

    if (d->serialized) {
        gint active = g_atomic_int_add(&d->log->active_serial_workers, 1) + 1;
        if (active > d->log->max_serial_workers)
            d->log->max_serial_workers = active;
        g_assert_cmpint(active, ==, 1);
    }

    if (d->id == 2 && d->serialized)
        d->log->job2_entered_worker = TRUE;

    if (d->ignore_cancel) {
        g_mutex_lock(&d->log->lock);
        d->log->vm_close_work_entered = TRUE;
        g_cond_broadcast(&d->log->cond);
        g_mutex_unlock(&d->log->lock);
    }

    guint elapsed = 0;
    while (elapsed < d->sleep_ms) {
        if (!d->ignore_cancel &&
            g_cancellable_set_error_if_cancelled(cancellable, error)) {
            if (d->serialized)
                g_atomic_int_dec_and_test(&d->log->active_serial_workers);
            return FALSE;
        }
        guint step = MIN(5u, d->sleep_ms - elapsed);
        g_usleep((gulong)step * 1000ul);
        elapsed += step;
    }

    gchar *ev = g_strdup_printf("job:%d", d->id);
    fl_push(d->log, ev);
    g_free(ev);

    if (d->ignore_cancel)
        d->log->vm_close_work_done = TRUE;

    if (d->serialized)
        g_atomic_int_dec_and_test(&d->log->active_serial_workers);
    return TRUE;
}

static JSValue fm_thread_finish(GumQuickPromise *promise, JSContext *ctx,
                                gpointer handle, gpointer task_data) {
    ThreadTaskData *d = task_data;
    (void)promise;
    (void)handle;
    g_assert_cmpuint(test_current_tid(), ==, d->log->js_tid);
    if (d->ignore_cancel)
        d->log->vm_close_finish_or_js_ran = TRUE;
    return JS_NewInt32(ctx, d->id * 10);
}

static JSValue fm_mark_flush_js(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    (void)call;
    m->log->vm_close_finish_or_js_ran = TRUE;
    return JS_UNDEFINED;
}

static JSValue fm_run_concurrent(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    gint id = 0;
    guint sleep_ms = 10;
    JSValueConst opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "i|uv", &id, &sleep_ms, &opts))
        return gum_quick_call_reject_exception(call);
    ThreadTaskData *d = g_new0(ThreadTaskData, 1);
    d->log = m->log;
    d->id = id;
    d->sleep_ms = sleep_ms;
    const GumQuickPromiseOptions popts = { .js_options = &opts };
    return gum_quick_call_run_in_thread(call, &popts, d,
                                        fm_thread_task_destroy,
                                        fm_thread_work, fm_thread_finish);
}

static JSValue fm_new_serial(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    const gchar *tag = "serial";
    if (!gum_quick_call_parse_args(call, "|s", &tag))
        return JS_EXCEPTION;
    TestResHandle *h = g_new0(TestResHandle, 1);
    h->log = m->log;
    h->tag = g_strdup(tag);
    return gum_quick_resource_wrap(call->vm, &k_fm_serial_cls, h, NULL, NULL);
}

static JSValue fm_serial_work(GumQuickCall *call, gpointer ud) {
    FoundationModule *m = ud;
    GumQuickResource *res = NULL;
    gint id = 0;
    guint sleep_ms = 15;
    JSValueConst opts = JS_UNDEFINED;
    gboolean ignore_cancel = FALSE;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_serial_cls, TRUE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    if (!gum_quick_call_parse_args(call, "i|uvt", &id, &sleep_ms, &opts,
                                   &ignore_cancel))
        return gum_quick_call_reject_exception(call);
    ThreadTaskData *d = g_new0(ThreadTaskData, 1);
    d->log = m->log;
    d->id = id;
    d->sleep_ms = sleep_ms;
    d->ignore_cancel = ignore_cancel;
    d->serialized = TRUE;
    const GumQuickPromiseOptions popts = { .resource = res, .js_options = &opts };
    return gum_quick_call_run_in_thread(call, &popts, d,
                                        fm_thread_task_destroy,
                                        fm_thread_work, fm_thread_finish);
}

static JSValue fm_serial_close(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_fm_serial_cls, FALSE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    return gum_quick_call_close_resource_async(call, res, JS_TRUE);
}

static const GumQuickFuncDef k_fm_sp_methods[] = {
    GUM_QUICK_FUNC("makeChild", fm_sync_parent_make_child, 0),
    GUM_QUICK_FUNC("close",     fm_sync_parent_close,      0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_sync_parent_cls = {
    .name = "TestSyncParent",
    .resource_ops = &k_test_sync_ops,
    .methods = k_fm_sp_methods,
};

static const GumQuickFuncDef k_fm_sc_methods[] = {
    GUM_QUICK_FUNC("ping",   fm_sync_child_ping,    0),
    GUM_QUICK_FUNC("isOpen", fm_sync_child_is_open, 0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_sync_child_cls = {
    .name = "TestSyncChild",
    .resource_ops = &k_test_sync_ops,
    .methods = k_fm_sc_methods,
};

static const GumQuickFuncDef k_fm_ap_methods[] = {
    GUM_QUICK_FUNC("makeChild", fm_async_parent_make_child, 0),
    GUM_QUICK_FUNC("close",     fm_async_parent_close,      0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_async_parent_cls = {
    .name = "TestAsyncParent",
    .resource_ops = &k_test_async_ops,
    .methods = k_fm_ap_methods,
};

static const GumQuickFuncDef k_fm_ac_methods[] = {
    GUM_QUICK_FUNC("wait",    fm_async_child_wait,    0),
    GUM_QUICK_FUNC("abandon", fm_async_child_abandon, 0),
    GUM_QUICK_FUNC("close",   fm_async_child_close,   0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_async_child_cls = {
    .name = "TestAsyncChild",
    .resource_ops = &k_test_async_ops,
    .methods = k_fm_ac_methods,
};

static const GumQuickFuncDef k_fm_ka_methods[] = {
    GUM_QUICK_FUNC("close", fm_keepalive_close, 0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_keepalive_cls = {
    .name = "TestKeepAlive",
    .resource_ops = &k_test_keepalive_ops,
    .resource_flags = GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE,
    .methods = k_fm_ka_methods,
};

static const GumQuickFuncDef k_fm_sr_methods[] = {
    GUM_QUICK_FUNC("work",  fm_serial_work,  1),
    GUM_QUICK_FUNC("close", fm_serial_close, 0),
    GUM_QUICK_FUNC_END,
};
static const GumQuickClassDef k_fm_serial_cls = {
    .name = "TestSerial",
    .resource_ops = &k_test_sync_ops,
    .resource_flags = GUM_QUICK_RESOURCE_FLAG_SERIALIZED,
    .methods = k_fm_sr_methods,
};

static void fm_register_in_scope(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    FoundationModule *m = ud;
    (void)ctx;

    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_sync_parent_cls, JS_UNDEFINED, m, NULL));
    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_sync_child_cls, JS_UNDEFINED, m, NULL));
    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_async_parent_cls, JS_UNDEFINED, m, NULL));
    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_async_child_cls, JS_UNDEFINED, m, NULL));
    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_keepalive_cls, JS_UNDEFINED, m, NULL));
    g_assert_true(gum_quick_vm_register_class(vm, &k_fm_serial_cls, JS_UNDEFINED, m, NULL));
}

static void fm_register(GumQuickVm *vm, FoundationModule *m) {
    {
        g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
        JSContext *ctx = gum_quick_scope_get_js_context(scope);
        g_assert_nonnull(ctx);
        fm_register_in_scope(vm, ctx, m);
    }

    const GumQuickFuncDef mod_fns[] = {
        GUM_QUICK_FUNC("newSyncParent",          fm_new_sync_parent,            0),
        GUM_QUICK_FUNC("newAsyncParent",         fm_new_async_parent,           0),
        GUM_QUICK_FUNC("newKeepAlive",           fm_new_keepalive,              0),
        GUM_QUICK_FUNC("newSerial",              fm_new_serial,                 0),
        GUM_QUICK_FUNC("attachTimer",            fm_attach_timer,               1),
        GUM_QUICK_FUNC("rejectGErrorFromThread", fm_reject_gerror_from_thread,  0),
        GUM_QUICK_FUNC("runConcurrent",          fm_run_concurrent,             1),
        GUM_QUICK_FUNC("markFlushJs",            fm_mark_flush_js,              0),
        GUM_QUICK_FUNC_END,
    };
    gum_quick_vm_register_module(vm, "Fdn", mod_fns, m, NULL);
}

static void test_resource_lifecycle_and_async_foundation(void) {
    GError *err = NULL;
    FoundationLog log;
    fl_init(&log);

    /* 1. Sync parent-child cascade, out-of-order GC & VM teardown */
    {
        FoundationModule mod = { .log = &log };
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        fm_register(vm, &mod);

        /* 1a. Explicit parent.close() cascades child:close_sync -> parent:close_sync */
        g_assert_true(gum_quick_vm_exec(vm,
            "const p = Fdn.newSyncParent('p1');\n"
            "const c = p.makeChild('c1');\n"
            "if (c.ping() !== 'ok') throw new Error('ping failed');\n"
            "p.close();\n"
            "let threw = false;\n"
            "try { c.ping(); } catch (e) { threw = /closed/i.test(e.message); }\n"
            "if (!threw) throw new Error('expected closed child');\n"
            "const c2 = p.makeChild('c2');\n"
            "if (c2.isOpen()) throw new Error('child of closed parent must be closed');\n",
            "sync_1a.js", &err));
        g_assert_no_error(err);
        gchar *ev = fl_join(&log);
        g_assert_cmpstr(ev, ==, "c1:close_sync,p1:close_sync,c2:close_sync");
        g_free(ev);

        /* 1b. Parent GC'd first while child lives -> strict child-before-parent destroy */
        fl_reset_events(&log);
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.heldChild = null;\n"
            "{\n"
            "  const p = Fdn.newSyncParent('p2');\n"
            "  globalThis.heldChild = p.makeChild('c2');\n"
            "}\n"
            "gc();\n"
            "if (globalThis.heldChild.ping() !== 'ok') throw new Error('child broken');\n",
            "sync_1b_hold.js", &err));
        g_assert_no_error(err);
        ev = fl_join(&log);
        g_assert_cmpstr(ev, ==, "");
        g_free(ev);

        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.heldChild = null;\n"
            "gc();\n",
            "sync_1b_drop.js", &err));
        g_assert_no_error(err);
        ev = fl_join(&log);
        g_assert_cmpstr(ev, ==, "c2:close_sync,c2:destroy,p2:close_sync,p2:destroy");
        g_free(ev);

        /* 1c. Unclosed parent+child alive at VM teardown -> flush keeps OPEN so GC auto-closes */
        fl_reset_events(&log);
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.leakP = Fdn.newSyncParent('p3');\n"
            "globalThis.leakC = globalThis.leakP.makeChild('c3');\n",
            "sync_1c.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        ev = fl_join(&log);
        g_assert_true(strstr(ev, "c3:close_sync,c3:destroy,p3:close_sync,p3:destroy") != NULL);
        g_free(ev);
    }

    /* 2. Independent async parent-child close (without PARENT_CLOSES_CHILDREN) */
    {
        FoundationModule mod = { .log = &log };
        fl_reset_events(&log);
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        fm_register(vm, &mod);

        g_assert_true(gum_quick_vm_exec(vm,
            "(async () => {\n"
            "  const p = Fdn.newAsyncParent();\n"
            "  const c = p.makeChild();\n"
            "  const op = c.wait(500);\n"
            "  const pc = p.close();\n"
            "  const cc = c.close();\n"
            "  let opCancelled = false;\n"
            "  try { await op; } catch (e) { opCancelled = /cancelled/i.test(e.message); }\n"
            "  const [pr, cr] = await Promise.all([pc, cc]);\n"
            "  globalThis.asyncRes = `${opCancelled}:${pr}:${cr}`;\n"
            "})();\n",
            "async_tree.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        GVariant *rv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "asyncRes", &rv, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(rv, NULL), ==, "true:true:true");
        g_variant_unref(rv);

        gchar *ev = fl_join(&log);
        g_assert_cmpstr(ev, ==,
            "achild:close_async_start,achild:close_async_done,"
            "aparent:close_async_start,aparent:close_async_done,"
            "achild:destroy,aparent:destroy");
        g_free(ev);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 3. FLAG_KEEP_ALIVE + on_cancel on explicit close and VM flush */
    {
        FoundationModule mod = { .log = &log };
        fl_reset_events(&log);
        log.on_cancel_count = 0;
        log.destroy_count = 0;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        fm_register(vm, &mod);

        g_assert_false(gum_quick_vm_has_pending_activity(vm));
        g_assert_true(gum_quick_vm_exec(vm, "globalThis.ka1 = Fdn.newKeepAlive();", "ka1.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(vm));

        g_assert_true(gum_quick_vm_exec(vm, "globalThis.ka1.close();", "ka1_close.js", &err));
        g_assert_no_error(err);
        g_assert_cmpint(log.on_cancel_count, ==, 1);
        g_assert_false(gum_quick_vm_has_pending_activity(vm));

        g_assert_true(gum_quick_vm_exec(vm, "globalThis.ka2 = Fdn.newKeepAlive();", "ka2.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(log.on_cancel_count, ==, 2);
        g_assert_cmpint(log.destroy_count, ==, 2);
    }

    /* 4. attach_source, structured cross-thread GError, abandoned resource promise & flush */
    {
        FoundationModule mod = { .log = &log };
        log.user_data_freed_on_js = 0;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        fm_register(vm, &mod);

        g_assert_true(gum_quick_vm_exec(vm,
            "(async () => {\n"
            "  const ok = await Fdn.attachTimer(5);\n"
            "  let instantReason = '';\n"
            "  try {\n"
            "    await Fdn.attachTimer(0, { signal: AbortSignal.abort('instant-stop') });\n"
            "  } catch (e) { instantReason = String(e); }\n"
            "  let liveAbortReason = '';\n"
            "  try {\n"
            "    const ac = new AbortController();\n"
            "    const tp = Fdn.attachTimer(0, { signal: ac.signal });\n"
            "    ac.abort('live-stop');\n"
            "    await tp;\n"
            "  } catch (e) { liveAbortReason = String(e); }\n"
            "  let timeoutName = '';\n"
            "  try {\n"
            "    await Fdn.attachTimer(500, { timeout: 15 });\n"
            "  } catch (e) { timeoutName = e.name; }\n"
            "  let gerrSummary = '';\n"
            "  try {\n"
            "    await Fdn.rejectGErrorFromThread();\n"
            "  } catch (e) { gerrSummary = `${e.code}|${e.domain}|${e.message}`; }\n"
            "  const ap = Fdn.newAsyncParent();\n"
            "  const ac = ap.makeChild();\n"
            "  let abandonedOk = false;\n"
            "  try { await ac.abandon(); } catch (e) { abandonedOk = /abandoned/i.test(e.message); }\n"
            "  await ap.close();\n"
            "  globalThis.p4 = `${ok}|${instantReason}|${liveAbortReason}|${timeoutName}|${gerrSummary}|${abandonedOk}`;\n"
            "})();\n",
            "promise_cases.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        GVariant *rv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "p4", &rv, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(rv, NULL), ==,
            "timer-done|instant-stop|live-stop|TimeoutError|EACCES|g-io-error-quark|denied-from-thread|true");
        g_variant_unref(rv);
        g_assert_cmpint(log.user_data_freed_on_js, ==, 3);

        /* VM flush while attach_source timer is pending must cancel cleanly without hanging */
        g_assert_true(gum_quick_vm_exec(vm, "Fdn.attachTimer(5000).catch(() => {});", "p4_flush.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(log.user_data_freed_on_js, ==, 4);
    }

    /* 5. GTask run_in_thread: concurrent, FLAG_SERIALIZED FIFO + queued cancel + close + VM drain */
    {
        FoundationModule mod = { .log = &log };
        fl_reset_events(&log);
        log.user_data_freed_on_js = 0;
        log.active_serial_workers = 0;
        log.max_serial_workers = 0;
        log.job2_entered_worker = FALSE;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        fm_register(vm, &mod);

        g_assert_true(gum_quick_vm_exec(vm,
            "(async () => {\n"
            "  const conc = await Promise.all([Fdn.runConcurrent(10, 5), Fdn.runConcurrent(11, 5)]);\n"
            "  if (conc[0] !== 100 || conc[1] !== 110) throw new Error('concurrent mismatch');\n"
            "  const sr = Fdn.newSerial('s1');\n"
            "  const ac2 = new AbortController();\n"
            "  const p1 = sr.work(1, 25);\n"
            "  const p2 = sr.work(2, 10, { signal: ac2.signal });\n"
            "  const p3 = sr.work(3, 10);\n"
            "  const p4 = sr.work(4, 10);\n"
            "  ac2.abort('skip-2');\n"
            "  let r2 = '';\n"
            "  try { await p2; } catch (e) { r2 = String(e); }\n"
            "  const [r1, r3, r4] = await Promise.all([p1, p3, p4]);\n"
            "  await sr.close();\n"
            "  globalThis.srRes = `${r1}:${r2}:${r3}:${r4}`;\n"
            "})();\n",
            "gtask_serial.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        GVariant *rv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "srRes", &rv, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(rv, NULL), ==, "10:skip-2:30:40");
        g_variant_unref(rv);
        g_assert_false(log.job2_entered_worker);
        g_assert_cmpint(log.max_serial_workers, ==, 1);
        g_assert_cmpint(log.user_data_freed_on_js, ==, 6);

        gchar *ev = fl_join(&log);
        g_assert_true(strstr(ev, "job:1,job:3,job:4,s1:close_sync") != NULL);
        g_free(ev);

        /* 5c. close() mid-work: queued job rejected immediately, in-flight job drains before close_sync */
        fl_reset_events(&log);
        log.job2_entered_worker = FALSE;
        g_assert_true(gum_quick_vm_exec(vm,
            "(async () => {\n"
            "  const sr = Fdn.newSerial('s2');\n"
            "  const w1 = sr.work(1, 200);\n"
            "  const w2 = sr.work(2, 200);\n"
            "  const cp = sr.close();\n"
            "  let c1 = false, c2 = false;\n"
            "  try { await w1; } catch (e) { c1 = /cancelled/i.test(e.message); }\n"
            "  try { await w2; } catch (e) { c2 = /cancelled/i.test(e.message); }\n"
            "  const cr = await cp;\n"
            "  globalThis.srClose = `${c1}:${c2}:${cr}`;\n"
            "})();\n",
            "gtask_close_mid.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        g_assert_true(gum_quick_vm_get_global(vm, "srClose", &rv, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(rv, NULL), ==, "true:true:true");
        g_variant_unref(rv);
        g_assert_false(log.job2_entered_worker);

        /* 5d. VM close mid-work: DRAIN_ON_FLUSH waits for in-flight work_fn before destroy()
         *     and skips both finish_fn and JS .then/.catch callbacks during flush/unload. */
        log.vm_close_work_entered = FALSE;
        log.vm_close_work_done = FALSE;
        log.vm_close_work_finished_before_destroy = FALSE;
        log.vm_close_finish_or_js_ran = FALSE;
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.drainRes = Fdn.newSerial('drain-res');\n"
            "globalThis.drainRes.work(99, 30, null, true).then(Fdn.markFlushJs, Fdn.markFlushJs);\n"
            "globalThis.drainRes.work(100, 30).then(Fdn.markFlushJs, Fdn.markFlushJs);\n",
            "gtask_vm_drain.js", &err));
        g_assert_no_error(err);
        g_mutex_lock(&log.lock);
        while (!log.vm_close_work_entered)
            g_cond_wait(&log.cond, &log.lock);
        g_mutex_unlock(&log.lock);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_true(log.vm_close_work_done);
        g_assert_true(log.vm_close_work_finished_before_destroy);
        g_assert_false(log.vm_close_finish_or_js_ran);
    }

    fl_clear(&log);
}

static JSValue
on_p0_abandon_promise(GumQuickCall *call, gpointer ud)
{
    GumQuickPromise *p = NULL;
    JSValue promise = gum_quick_call_new_promise(call, NULL, &p);
    (void)ud;
    if (p == NULL)
        return promise;
    /* Abandon without settling: must NOT poison core->cancellable for other ops. */
    gum_quick_promise_unref(p);
    return promise;
}

static JSValue
on_p0_check_cancellable(GumQuickCall *call, gpointer ud)
{
    GumQuickPromise *p = NULL;
    JSValue promise = gum_quick_call_new_promise(call, NULL, &p);
    gboolean cancelled;
    (void)ud;
    if (p == NULL)
        return promise;
    cancelled = g_cancellable_is_cancelled(gum_quick_promise_get_cancellable(p));
    gum_quick_promise_resolve(p, g_variant_new_boolean(!cancelled));
    gum_quick_promise_unref(p);
    return promise;
}

static void
test_audit_p0_regressions(void)
{
    GError *err = NULL;

    /* P0-1: Abandoning a Promise without user AbortSignal must not poison VM cancellable */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_register_func(vm, "abandonOp", on_p0_abandon_promise, 0, NULL, NULL);
        gum_quick_vm_register_func(vm, "checkLiveOp", on_p0_check_cancellable, 0, NULL, NULL);

        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.p0Result = null;\n"
            "(async () => {\n"
            "  let abandoned = false;\n"
            "  try { await abandonOp(); } catch (_) { abandoned = true; }\n"
            "  const ok = await checkLiveOp();\n"
            "  await sleep(5);\n"
            "  globalThis.p0Result = `${abandoned}:${ok}`;\n"
            "})();\n",
            "p0_1.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        GVariant *rv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "p0Result", &rv, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(rv, NULL), ==, "true:true");
        g_variant_unref(rv);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* P0-6: Process.setenv/unsetenv are isolated per-VM and never mutate process environ */
    {
        GumQuickVm *vm_a = new_private_vm(&err);
        g_assert_no_error(err);
        GumQuickVm *vm_b = new_private_vm(&err);
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_exec(vm_a,
            "Process.env.GQJS_P0_ISO = 'alpha';\n"
            "globalThis.aOwn = Process.getenv('GQJS_P0_ISO');\n"
            "globalThis.aSub = null;\n"
            "(async () => {\n"
            "  const r = await Subprocess.exec(['sh', '-c', 'printf %s \"$GQJS_P0_ISO\"']);\n"
            "  globalThis.aSub = r.stdout;\n"
            "})();\n",
            "p0_6_a.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm_a, TRUE);

        GVariant *va = NULL;
        g_assert_true(gum_quick_vm_get_global(vm_a, "aOwn", &va, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(va, NULL), ==, "alpha");
        g_variant_unref(va);

        GVariant *vsub = NULL;
        g_assert_true(gum_quick_vm_get_global(vm_a, "aSub", &vsub, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(vsub, NULL), ==, "alpha");
        g_variant_unref(vsub);

        g_assert_null(g_getenv("GQJS_P0_ISO"));

        GVariant *vb = NULL;
        g_assert_true(gum_quick_vm_eval(vm_b,
            "Process.getenv('GQJS_P0_ISO') === null", "p0_6_b.js", &vb, &err));
        g_assert_no_error(err);
        g_assert_true(g_variant_get_boolean(vb));
        g_variant_unref(vb);

        gum_quick_vm_close(vm_a);
        gum_quick_vm_unref(vm_a);
        gum_quick_vm_close(vm_b);
        gum_quick_vm_unref(vm_b);
    }

    /* Non-plain built-in JS objects must not silently collapse to empty @a{sv} {} */
    {
        const char *exprs[] = {
            "Promise.resolve(1)",
            "new Map([['a', 1]])",
            "new Set([1, 2])",
            "new Date()",
            "/abc/",
            "new Error('boom')",
        };
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        for (gsize i = 0; i < G_N_ELEMENTS(exprs); i++) {
            GVariant *res = NULL;
            g_assert_false(gum_quick_vm_eval(vm, exprs[i], "variant_reject.js", &res, &err));
            g_assert_null(res);
            g_assert_nonnull(err);
            g_clear_error(&err);
        }

        /* Regression for Carbon Core #6b: set_global on frozen/read-only leaf fails cleanly */
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.frozenBox = Object.freeze({ x: 1 });\n",
            "freeze.js", &err));
        g_assert_no_error(err);
        g_assert_false(gum_quick_vm_set_global(vm, "frozenBox.x",
            g_variant_new_int32(2), &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        /* Regression for Carbon Core #1: unscheduled Script.load cancelled during VM close (no op->source UAF) */
        g_assert_true(gum_quick_vm_exec(vm,
            "Script.load('/pending_unload.js', 'export const v = 1;').catch(() => {});\n",
            "pending_load.js", &err));
        g_assert_no_error(err);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }
}

static void
test_vm_options_ab_accounting_and_runtime_cache(void)
{
    GError *err = NULL;

    /* 1. Standalone gum_quick_compile_bytecode() without creating a VM */
    {
        GBytes *bad = gum_quick_compile_bytecode("const = ;", "bad.js", &err);
        g_assert_null(bad);
        g_assert_nonnull(err);
        g_clear_error(&err);

        GBytes *bc = gum_quick_compile_bytecode(
            "globalThis.compiledValue = 40 + 2;", "ok.js", &err);
        g_assert_no_error(err);
        g_assert_nonnull(bc);

        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_load_bytes(vm, bc, &err));
        g_assert_no_error(err);
        g_bytes_unref(bc);

        GVariant *v = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "compiledValue", &v, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(v), ==, 42);
        g_variant_unref(v);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 2. Built-in runtime bytecode cache preserves full source for fn.toString() */
    for (int i = 0; i < 2; i++) {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(vm,
            "if (setTimeout.toString().includes('[native code]')) throw new Error('setTimeout');\n"
            "if (AbortController.prototype.abort.toString().includes('[native code]')) throw new Error('abort');\n"
            "if (console.log.toString().includes('[native code]')) throw new Error('console.log');\n"
            "if (console.constructor.name !== 'Console') throw new Error('console proto');\n",
            "runtime_src.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 3. GumQuickVmOptions, external ArrayBuffer accounting, transfer() UAF, mmap & stack cap */
    {
        gchar *tmpdir = g_dir_make_tmp("gqjs-opts-XXXXXX", &err);
        g_assert_no_error(err);
        gchar *f512 = g_build_filename(tmpdir, "buf512k.bin", NULL);
        gchar *f3m = g_build_filename(tmpdir, "map3m.bin", NULL);

        gsize sz512 = 512 * 1024;
        gchar *buf = g_malloc(sz512);
        memset(buf, 0x41, sz512);
        g_assert_true(g_file_set_contents(f512, buf, (gssize)sz512, &err));
        g_assert_no_error(err);
        g_free(buf);

        FILE *fp = fopen(f3m, "wb");
        g_assert_nonnull(fp);
        g_assert_cmpint(fseek(fp, 3 * 1024 * 1024 - 1, SEEK_SET), ==, 0);
        g_assert_cmpint(fputc(0x5a, fp), ==, 0x5a);
        g_assert_cmpint(fclose(fp), ==, 0);

        GumQuickVmOptions opts = {
            .memory_limit_bytes = 2 * 1024 * 1024,
            .max_stack_size_bytes = 64 * 1024,
            .gc_threshold_bytes = 256 * 1024,
        };
        GMainContext *ctx = g_main_context_new();
        GumQuickVm *vm = gum_quick_vm_new_with_options(ctx, &opts, &err);
        g_main_context_unref(ctx);
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_set_global(vm, "__f512", g_variant_new_string(f512), &err));
        g_assert_true(gum_quick_vm_set_global(vm, "__f3m", g_variant_new_string(f3m), &err));
        g_assert_no_error(err);

        /* Unretained reads trigger external GC and stay under the 2 MiB limit */
        g_assert_true(gum_quick_vm_exec(vm,
            "for (let i = 0; i < 10; i++) {\n"
            "  const ab = File.readAllBytes(globalThis.__f512);\n"
            "  if (ab.byteLength !== 524288) throw new Error('bad len');\n"
            "}\n",
            "ab_reclaim.js", &err));
        g_assert_no_error(err);

        /* Regression: transfer() / transferToFixedLength() + GC must not double-free meta */
        for (int i = 0; i < 8; i++) {
            g_assert_true(gum_quick_vm_exec(vm,
                "{\n"
                "  const a = File.readAllBytes(globalThis.__f512);\n"
                "  const b = a.transfer(1024);\n"
                "  if (a.byteLength !== 0 || b.byteLength !== 1024) throw new Error('xfer');\n"
                "  const c = File.readAllBytes(globalThis.__f512);\n"
                "  const d = c.transferToFixedLength(512);\n"
                "  if (c.byteLength !== 0 || d.byteLength !== 512) throw new Error('xfer2');\n"
                "}\n",
                "ab_transfer_uaf.js", &err));
            g_assert_no_error(err);
            gum_quick_vm_gc(vm);
        }

        /* Os.Unix.mmap is excluded from the heap memory limit */
        g_assert_true(gum_quick_vm_exec(vm,
            "const m = Os.Unix.mmap(globalThis.__f3m);\n"
            "if (m.byteLength !== 3145728) throw new Error('mmap len');\n",
            "mmap_excl.js", &err));
        g_assert_no_error(err);

        /* Retaining external ArrayBuffers past 2 MiB throws InternalError with stack */
        g_assert_false(gum_quick_vm_exec(vm,
            "const keep = [];\n"
            "for (let i = 0; i < 10; i++) keep.push(File.readAllBytes(globalThis.__f512));\n",
            "ab_oom.js", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "out of memory"));
        g_assert_nonnull(strstr(err->message, "ab_oom.js"));
        g_clear_error(&err);

        /* max_stack_size_bytes = 64 KiB throws RangeError */
        g_assert_false(gum_quick_vm_exec(vm,
            "function rec() { return rec() + 1; } rec();\n",
            "stack_cap.js", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "Maximum call stack size exceeded"));
        g_clear_error(&err);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_unlink(f512);
        g_unlink(f3m);
        g_rmdir(tmpdir);
        g_free(f512);
        g_free(f3m);
        g_free(tmpdir);
    }

    /* 4. Closing VM cancels concurrent resource-less Promises cleanly */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(vm,
            "for (let i = 0; i < 32; i++) sleep(5000).catch(() => {});\n",
            "cancel_many.js", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 5. disallow_code_generation blocks eval()/Function() strings while C eval keeps working */
    {
        GumQuickVmOptions opts = { .disallow_code_generation = TRUE };
        GMainContext *ctx = g_main_context_new();
        GumQuickVm *vm = gum_quick_vm_new_with_options(ctx, &opts, &err);
        g_main_context_unref(ctx);
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_exec(vm,
            "let ok = eval(42) === 42;\n"
            "for (const fn of [() => eval('1'), () => (0, eval)('1'), () => new Function('return 1')]) {\n"
            "  try { fn(); ok = false; } catch (e) { if (!(e instanceof EvalError)) ok = false; }\n"
            "}\n"
            "if (!ok) throw new Error('disallow_code_generation check failed');\n",
            "no_eval.js", &err));
        g_assert_no_error(err);

        GVariant *v = NULL;
        g_assert_true(gum_quick_vm_eval(vm, "20 + 22", "c_eval.js", &v, &err));
        g_assert_no_error(err);
        g_assert_nonnull(v);
        g_assert_cmpint(g_variant_get_int32(v), ==, 42);
        g_variant_unref(v);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }
}

typedef struct {
    int count;
    int last_code;
    int destroys;
    gboolean was_executing_in_cb;
    gboolean saw_exited_flag;
    gint seen_exit_code;
} ExitHandlerTestState;

static void on_exit_handler_test(GumQuickVm *vm, gint code, gpointer ud) {
    ExitHandlerTestState *st = ud;
    gboolean exited = FALSE;
    st->count++;
    st->last_code = code;
    st->was_executing_in_cb = gum_quick_vm_is_executing(vm, NULL, NULL);
    st->seen_exit_code = gum_quick_vm_get_exit_code(vm, &exited);
    st->saw_exited_flag = exited;
}

static void on_exit_handler_destroy(gpointer ud) {
    ((ExitHandlerTestState *)ud)->destroys++;
}

typedef struct {
    GumQuickVm *vm;
    gint ready;
    gint release_c;
    gboolean saw_executing;
    gboolean wrong_seq_rejected;
    gboolean right_seq_armed;
    gboolean second_arm_rejected;
    gint64 enter_us;
    guint64 seq;
} ExecProbeCtx;

static JSValue host_signal_ready_and_wait(GumQuickCall *call, gpointer ud) {
    ExecProbeCtx *ctx = ud;
    (void)call;
    g_atomic_int_set(&ctx->ready, 1);
    for (int i = 0; i < 1000 && !g_atomic_int_get(&ctx->release_c); i++)
        g_usleep(1000);
    return JS_UNDEFINED;
}

static gpointer exec_probe_watchdog_thread(gpointer ud) {
    ExecProbeCtx *ctx = ud;
    for (int i = 0; i < 1000; i++) {
        if (g_atomic_int_get(&ctx->ready)) {
            gint64 ts = 0;
            guint64 seq = 0;
            if (gum_quick_vm_is_executing(ctx->vm, &ts, &seq) && ts > 0 && seq > 0) {
                ctx->saw_executing = TRUE;
                ctx->enter_us = ts;
                ctx->seq = seq;
                ctx->wrong_seq_rejected = !gum_quick_vm_interrupt_if_seq(
                    ctx->vm, seq + 999);
                /* Deterministic double-arm check while JS is paused in host C func */
                ctx->right_seq_armed = gum_quick_vm_interrupt_if_seq(
                    ctx->vm, seq);
                ctx->second_arm_rejected = !gum_quick_vm_interrupt_if_seq(
                    ctx->vm, seq);
                g_atomic_int_set(&ctx->release_c, 1);
                return NULL;
            }
        }
        g_usleep(5000);
    }
    g_atomic_int_set(&ctx->release_c, 1);
    return NULL;
}

typedef struct {
    GumQuickVm *vm;
    gint tick;
    gboolean soft_armed;
    gboolean escalated_terminate;
    guint64 seq1;
    guint64 seq2;
} TwoStageWatchdogCtx;

static JSValue host_signal_two_stage_ready(GumQuickCall *call, gpointer ud) {
    TwoStageWatchdogCtx *ctx = ud;
    (void)call;
    g_atomic_int_inc(&ctx->tick);
    return JS_UNDEFINED;
}

static gpointer two_stage_watchdog_thread(gpointer ud) {
    TwoStageWatchdogCtx *ctx = ud;
    /* Stage 1: soft-interrupt the first runaway interval slice by exact seq */
    for (int i = 0; i < 1000 && !ctx->soft_armed; i++) {
        if (g_atomic_int_get(&ctx->tick) >= 1) {
            gint64 ts = 0;
            guint64 seq = 0;
            if (gum_quick_vm_is_executing(ctx->vm, &ts, &seq) && ts > 0 && seq > 0) {
                ctx->seq1 = seq;
                ctx->soft_armed = gum_quick_vm_interrupt_if_seq(ctx->vm, seq);
            }
        }
        if (!ctx->soft_armed)
            g_usleep(2000);
    }
    /* Stage 2: when the next interval slice hangs again (seq2 > seq1), escalate to terminate() */
    for (int i = 0; i < 1000 && !ctx->escalated_terminate; i++) {
        if (g_atomic_int_get(&ctx->tick) >= 2) {
            guint64 seq = 0;
            if (gum_quick_vm_is_executing(ctx->vm, NULL, &seq) && seq > ctx->seq1) {
                ctx->seq2 = seq;
                gum_quick_vm_terminate(ctx->vm);
                ctx->escalated_terminate = TRUE;
                return NULL;
            }
        }
        g_usleep(2000);
    }
    return NULL;
}

typedef struct {
    gint dispose_calls;
    gint saw_executing_in_dispose;
    gint check_flushing_subproc;
    gchar *flush_subproc_err;
} DisposeCheckState;

static gboolean on_dispose_check_init(GumQuickVm *vm, JSContext *ctx,
                                      JSValueConst global_obj, gpointer ud,
                                      GError **error) {
    (void)vm;
    (void)ctx;
    (void)global_obj;
    (void)ud;
    (void)error;
    return TRUE;
}

static void on_dispose_check_dispose(GumQuickVm *vm, JSContext *ctx,
                                     gpointer ud) {
    DisposeCheckState *st = ud;
    gint64 ts = 777;
    guint64 seq = 888;
    g_atomic_int_inc(&st->dispose_calls);
    if (gum_quick_vm_is_executing(vm, &ts, &seq) || ts != 0 || seq != 0)
        g_atomic_int_set(&st->saw_executing_in_dispose, 1);

    if (st->check_flushing_subproc && ctx != NULL) {
        const char *js =
            "(() => { try { Subprocess.spawn(['/bin/true']); return 'spawned'; } "
            "catch (e) { return e.message || String(e); } })()";
        JSValue r = JS_Eval(ctx, js, strlen(js), "dispose_subproc.js",
            JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsException(r)) {
            const char *s = JS_ToCString(ctx, r);
            if (s != NULL) {
                g_free(st->flush_subproc_err);
                st->flush_subproc_err = g_strdup(s);
                JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, r);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
}

typedef struct {
    GumQuickVm *vm;
    gint started;
    gint stop;
    gint log_hits;
    gint log_destroys;
    gint swaps_installed;
    gboolean saw_bad_snapshot;
    guint samples;
    guint64 max_seq;
} RapidExecPollCtx;

static void on_concurrent_swap_log(GumQuickVm *vm, GumQuickLogLevel level, const gchar *text,
                                   gpointer ud) {
    RapidExecPollCtx *ctx = ud;
    (void)vm;
    (void)level;
    (void)text;
    g_atomic_int_inc(&ctx->log_hits);
}

static void on_concurrent_swap_log_destroy(gpointer ud) {
    RapidExecPollCtx *ctx = ud;
    g_atomic_int_inc(&ctx->log_destroys);
}

static gpointer rapid_exec_poll_thread(gpointer ud) {
    RapidExecPollCtx *ctx = ud;
    guint64 last_seq = 0;
    guint iter = 0;
    g_atomic_int_set(&ctx->started, 1);
    while (!g_atomic_int_get(&ctx->stop)) {
        gint64 ts = 0;
        guint64 seq = 0;
        if (gum_quick_vm_is_executing(ctx->vm, &ts, &seq)) {
            gint64 now = g_get_monotonic_time();
            ctx->samples++;
            if (ts <= 0 || seq == 0 || seq < last_seq || ts > now + 1000000 ||
                (now - ts) > 5 * G_USEC_PER_SEC) {
                ctx->saw_bad_snapshot = TRUE;
            }
            last_seq = seq;
        }
        if ((++iter % 32) == 0) {
            g_atomic_int_inc(&ctx->swaps_installed);
            gum_quick_vm_set_log_handler(ctx->vm, on_concurrent_swap_log, ctx,
                on_concurrent_swap_log_destroy);
        }
    }
    ctx->max_seq = last_seq;
    return NULL;
}

typedef struct {
    ExitHandlerTestState *exit_state;
    gboolean fired_prematurely_in_outer_scope;
    gboolean inner_call_ok;
} NestedExitHostCtx;

static JSValue host_invoke_inner_exit(GumQuickCall *call, gpointer ud) {
    NestedExitHostCtx *ctx = ud;
    GError *inner_err = NULL;
    gboolean ok = gum_quick_vm_call(call->vm, "__innerExit", NULL, NULL, &inner_err);
    ctx->inner_call_ok = (ok && inner_err == NULL);
    g_clear_error(&inner_err);
    /* Still inside outer scope_depth == 1: exit_handler must NOT have fired yet */
    if (ctx->exit_state->count != 0)
        ctx->fired_prematurely_in_outer_scope = TRUE;
    return JS_UNDEFINED;
}

typedef struct {
    gint work_started;
    gint work_finished;
    gint reentrant_calls;
    gboolean also_terminate;
} AsyncReentrantCloseCtx;

static gboolean slow_drain_work_fn(gpointer handle, gpointer task_data,
                                   GCancellable *cancellable, GError **error) {
    AsyncReentrantCloseCtx *ctx = task_data;
    (void)handle;
    (void)cancellable;
    (void)error;
    g_atomic_int_set(&ctx->work_started, 1);
    g_usleep(35000);
    g_atomic_int_set(&ctx->work_finished, 1);
    return TRUE;
}

static JSValue slow_drain_finish_fn(GumQuickPromise *promise, JSContext *js_ctx,
                                    gpointer handle, gpointer task_data) {
    (void)promise;
    (void)js_ctx;
    (void)handle;
    (void)task_data;
    return JS_TRUE;
}

static JSValue host_start_slow_work(GumQuickCall *call, gpointer ud) {
    return gum_quick_call_run_in_thread(call, NULL, ud, NULL,
        slow_drain_work_fn, slow_drain_finish_fn);
}

static JSValue host_reentrant_close_vm(GumQuickCall *call, gpointer ud) {
    AsyncReentrantCloseCtx *ctx = ud;
    g_atomic_int_inc(&ctx->reentrant_calls);
    if (ctx->also_terminate)
        gum_quick_vm_terminate(call->vm);
    gum_quick_vm_close(call->vm);
    return JS_UNDEFINED;
}

static void silent_expected_warning_handler(const gchar *domain,
                                            GLogLevelFlags level,
                                            const gchar *message,
                                            gpointer ud) {
    gint *hits = ud;
    (void)domain;
    (void)level;
    if (message != NULL && strstr(message, "re-entrantly") != NULL)
        (*hits)++;
}

typedef struct {
    int calls;
    int denied;
    int destroys;
    int child_setup_attached;
} SubprocessHookTestState;

#ifdef G_OS_UNIX
static void test_subprocess_child_setup_umask(gpointer ud) {
    mode_t mask = (mode_t)GPOINTER_TO_UINT(ud);
    umask(mask);
}
#endif

static gboolean on_test_subprocess_hook(GumQuickVm *vm,
                                        GSubprocessLauncher *launcher,
                                        const gchar * const *argv,
                                        gpointer ud,
                                        GError **error) {
    SubprocessHookTestState *st = ud;
    (void)vm;
    st->calls++;
    if (argv != NULL && argv[0] != NULL) {
        if (strcmp(argv[0], "__denied_cmd__") == 0) {
            st->denied++;
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                "blocked by host hook");
            return FALSE;
        }
        if (strcmp(argv[0], "__denied_default__") == 0) {
            st->denied++;
            /* Deliberately leave *error NULL to test default EACCES fallback */
            return FALSE;
        }
    }
    g_subprocess_launcher_setenv(launcher, "GQJS_HOOK_TAG", "from-host", TRUE);
    g_subprocess_launcher_unsetenv(launcher, "GQJS_DANGEROUS");
#ifdef G_OS_UNIX
    g_subprocess_launcher_set_child_setup(launcher,
        test_subprocess_child_setup_umask, GUINT_TO_POINTER(0077), NULL);
    st->child_setup_attached++;
#endif
    return TRUE;
}

static void on_test_subprocess_hook_destroy(gpointer ud) {
    ((SubprocessHookTestState *)ud)->destroys++;
}

static void test_micro_container_host_primitives(void) {
    GError *err = NULL;

    /* 1. Module dir alias: lazy load, longest-prefix, dedup, symlink & .so confinement */
    {
        gchar *tmpdir = g_dir_make_tmp("gqjs-alias-XXXXXX", &err);
        g_assert_no_error(err);
        gchar *v2dir = g_dir_make_tmp("gqjs-alias-v2-XXXXXX", &err);
        g_assert_no_error(err);
        gchar *outsidedir = g_dir_make_tmp("gqjs-alias-out-XXXXXX", &err);
        g_assert_no_error(err);
        gchar *nativedir = g_dir_make_tmp("gqjs-alias-native-XXXXXX", &err);
        g_assert_no_error(err);

        gchar *shared_js = g_build_filename(tmpdir, "shared.js", NULL);
        gchar *used_js = g_build_filename(tmpdir, "used.js", NULL);
        gchar *unused_js = g_build_filename(tmpdir, "unused.js", NULL);
        gchar *marker = g_build_filename(tmpdir, "unused.loaded", NULL);
        gchar *pkg_dir = g_build_filename(tmpdir, "pkg", NULL);
        gchar *pkg_index = g_build_filename(pkg_dir, "index.js", NULL);
        gchar *v1_shadow_dir = g_build_filename(tmpdir, "v2", NULL);
        gchar *v1_shadow_mod = g_build_filename(v1_shadow_dir, "mod.js", NULL);
        gchar *v2_mod = g_build_filename(v2dir, "mod.js", NULL);
        gchar *outside_js = g_build_filename(outsidedir, "secret.js", NULL);
        gchar *fake_so = g_build_filename(tmpdir, "fake.so", NULL);
        gchar *native_app_dir = g_build_filename(nativedir, "app", NULL);
        gchar *native_conflict_so = g_build_filename(native_app_dir, "conflict.so", NULL);
#ifdef G_OS_UNIX
        gchar *alias_link_dir = g_build_filename(outsidedir, "app_link", NULL);
        gchar *escape_link = g_build_filename(tmpdir, "escape.js", NULL);
        gchar *so_link = g_build_filename(tmpdir, "sneaky.js", NULL);
#endif

        g_assert_cmpint(g_mkdir_with_parents(pkg_dir, 0700), ==, 0);
        g_assert_cmpint(g_mkdir_with_parents(v1_shadow_dir, 0700), ==, 0);
        g_assert_cmpint(g_mkdir_with_parents(native_app_dir, 0700), ==, 0);
        g_assert_true(g_file_set_contents(shared_js,
            "export const counter = { n: 0 };\n", -1, &err));
        g_assert_true(g_file_set_contents(used_js,
            "import { counter } from './shared.js';\n"
            "counter.n += 1;\n"
            "export const value = 42;\n"
            "export default function() { return value; }\n", -1, &err));
        g_assert_true(g_file_set_contents(pkg_index,
            "export const pkgName = 'pkg-idx';\n", -1, &err));
        g_assert_true(g_file_set_contents(unused_js,
            "File.writeAllText(globalThis.__markerPath, 'loaded'); export const x = 1;\n",
            -1, &err));
        g_assert_true(g_file_set_contents(v1_shadow_mod,
            "export const tag = 'v1-shadow';\n", -1, &err));
        g_assert_true(g_file_set_contents(v2_mod,
            "export const tag = 'v2-longest';\n", -1, &err));
        g_assert_true(g_file_set_contents(outside_js,
            "export const secret = 999;\n", -1, &err));
        g_assert_true(g_file_set_contents(fake_so, "not-an-elf", -1, &err));
        g_assert_true(g_file_set_contents(native_conflict_so, "not-an-elf", -1, &err));
#ifdef G_OS_UNIX
        g_assert_cmpint(symlink(tmpdir, alias_link_dir), ==, 0);
        g_assert_cmpint(symlink(outside_js, escape_link), ==, 0);
        g_assert_cmpint(symlink(fake_so, so_link), ==, 0);
#endif

        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        /* Prefix validation */
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, ".", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "./foo", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "../bad", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "/abs", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "///", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "gumqjs", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "gumqjs/", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "gumqjs/ext", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "file:", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "a//b", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "a/../b", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "a\\b", tmpdir));
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "app ", tmpdir));

        /* Register short prefix BEFORE longer prefix (via symlinked dir on Unix) */
#ifdef G_OS_UNIX
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "app///", alias_link_dir));
#else
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "app///", tmpdir));
#endif
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "app/v2", v2dir));
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "@app/core/", tmpdir));
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "hot/", v1_shadow_dir));
        g_assert_true(gum_quick_vm_set_global(vm, "__markerPath",
            g_variant_new_string(marker), &err));

        g_assert_true(gum_quick_vm_exec(vm,
            "import fn, { value } from 'app/used';\n"
            "import { counter } from 'app/shared.js';\n"
            "import { pkgName } from 'app/pkg';\n"
            "import { tag } from 'app/v2/mod.js';\n"
            "import { value as scopedVal } from '@app/core/used.js';\n"
            "import { tag as hotV1 } from 'hot/mod.js';\n"
            "globalThis.__res = fn() + value;\n"
            "globalThis.__counter = counter.n;\n"
            "globalThis.__pkg = pkgName;\n"
            "globalThis.__tag = tag;\n"
            "globalThis.__scoped = scopedVal;\n"
            "globalThis.__hotV1 = hotV1;\n",
            "alias_ok.js", &err));
        g_assert_no_error(err);

        GVariant *res = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__res", &res, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(res), ==, 84);
        g_variant_unref(res);

        GVariant *cnt = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__counter", &cnt, &err));
        g_assert_no_error(err);
        /* Relative './shared.js' and bare 'app/shared.js' must share singleton module */
        g_assert_cmpint(g_variant_get_int32(cnt), ==, 1);
        g_variant_unref(cnt);

        GVariant *pkg = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__pkg", &pkg, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(pkg, NULL), ==, "pkg-idx");
        g_variant_unref(pkg);

        GVariant *tag = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__tag", &tag, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(tag, NULL), ==, "v2-longest");
        g_variant_unref(tag);

        GVariant *scoped = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__scoped", &scoped, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(scoped), ==, 42);
        g_variant_unref(scoped);

        GVariant *hot1 = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__hotV1", &hot1, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(hot1, NULL), ==, "v1-shadow");
        g_variant_unref(hot1);

        /* Same-prefix hot overwrite updates target directory cleanly */
        g_assert_true(gum_quick_vm_add_module_dir_alias(vm, "hot", v2dir));
        g_assert_true(gum_quick_vm_exec(vm,
            "import { tag as hotV2 } from 'hot/mod.js';\n"
            "globalThis.__hotV2 = hotV2;\n",
            "alias_hot_update.js", &err));
        g_assert_no_error(err);
        GVariant *hot2 = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__hotV2", &hot2, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(hot2, NULL), ==, "v2-longest");
        g_variant_unref(hot2);

        /* unused.js must never have been eagerly evaluated */
        g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

        /* Traversal, empty subpath, and missing file must fail closed */
        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/../etc/passwd';\n",
            "alias_escape.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/';\n",
            "alias_empty.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        /* Real Fail-Closed proof: conflicting app/conflict.so in native_module_dirs
         * under ALLOW_ALL must NOT be reached via fallthrough */
        gum_quick_vm_add_native_module_dir(vm, nativedir);
        gum_quick_vm_set_native_module_policy(vm,
            GUM_QUICK_NATIVE_MODULES_ALLOW_ALL);
        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/conflict';\n",
            "alias_no_fallthrough.js", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "could not resolve module"));
        g_clear_error(&err);

        /* Native .so files must be rejected through JS alias even under ALLOW_ALL */
        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/fake.so';\n",
            "alias_so.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

#ifdef G_OS_UNIX
        /* Symlink escaping alias dir must be rejected */
        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/escape.js';\n",
            "alias_symlink_escape.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        /* Symlink to .so inside alias dir must be rejected */
        g_assert_false(gum_quick_vm_exec(vm,
            "import x from 'app/sneaky.js';\n",
            "alias_symlink_so.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);
#endif

        /* Retain an extra ref briefly to verify closed-VM add_module_dir_alias returns FALSE */
        gum_quick_vm_close(vm);
        g_assert_false(gum_quick_vm_add_module_dir_alias(vm, "after/", tmpdir));
        gum_quick_vm_unref(vm);

#ifdef G_OS_UNIX
        g_unlink(alias_link_dir);
        g_unlink(escape_link);
        g_unlink(so_link);
        g_free(alias_link_dir);
        g_free(escape_link);
        g_free(so_link);
#endif
        g_unlink(shared_js);
        g_unlink(used_js);
        g_unlink(pkg_index);
        g_rmdir(pkg_dir);
        g_unlink(unused_js);
        g_unlink(marker);
        g_unlink(v1_shadow_mod);
        g_rmdir(v1_shadow_dir);
        g_unlink(v2_mod);
        g_unlink(outside_js);
        g_unlink(fake_so);
        g_unlink(native_conflict_so);
        g_rmdir(native_app_dir);
        g_rmdir(tmpdir);
        g_rmdir(v2dir);
        g_rmdir(outsidedir);
        g_rmdir(nativedir);
        g_free(shared_js);
        g_free(used_js);
        g_free(pkg_dir);
        g_free(pkg_index);
        g_free(unused_js);
        g_free(marker);
        g_free(v1_shadow_dir);
        g_free(v1_shadow_mod);
        g_free(v2_mod);
        g_free(outside_js);
        g_free(fake_so);
        g_free(native_app_dir);
        g_free(native_conflict_so);
        g_free(tmpdir);
        g_free(v2dir);
        g_free(outsidedir);
        g_free(nativedir);
    }

    /* 2. gum_quick_vm_is_executing() + interrupt_if_seq + two-stage terminate + ABA + HandlerBox race */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gint64 idle_ts = 123;
        guint64 idle_seq = 456;
        g_assert_false(gum_quick_vm_is_executing(vm, &idle_ts, &idle_seq));
        g_assert_cmpint(idle_ts, ==, 0);
        g_assert_cmpuint(idle_seq, ==, 0);
        g_assert_false(gum_quick_vm_interrupt_if_seq(vm, 0));

        /* 2a. Soft seq-interrupt + wrong-seq & double-arm rejection */
        ExecProbeCtx probe = { .vm = vm };
        gum_quick_vm_register_func(vm, "__signalReady", host_signal_ready_and_wait, 0,
            &probe, NULL);
        GThread *wd = g_thread_new("wd-probe", exec_probe_watchdog_thread, &probe);
        g_assert_false(gum_quick_vm_exec(vm,
            "__signalReady(); while (true) {}\n",
            "spin_once.js", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);
        g_thread_join(wd);
        g_assert_true(probe.saw_executing);
        g_assert_true(probe.wrong_seq_rejected);
        g_assert_true(probe.right_seq_armed);
        g_assert_true(probe.second_arm_rejected);
        g_assert_cmpint(probe.enter_us, >, 0);
        g_assert_cmpuint(probe.seq, >, 0);
        g_assert_false(gum_quick_vm_is_executing(vm, &idle_ts, &idle_seq));
        g_assert_cmpint(idle_ts, ==, 0);
        g_assert_cmpuint(idle_seq, ==, 0);

        /* Soft seq-interrupt keeps VM healthy for subsequent evaluations */
        GVariant *alive = NULL;
        g_assert_true(gum_quick_vm_eval(vm, "21 * 2", "alive.js", &alive, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(alive), ==, 42);
        g_variant_unref(alive);

        /* 2b. Real ABA stress + concurrent GumHandlerBox hot-swap with startup handshake */
        RapidExecPollCtx poll = { .vm = vm };
        GThread *poller = g_thread_new("wd-aba", rapid_exec_poll_thread, &poll);
        while (!g_atomic_int_get(&poll.started))
            g_usleep(500);
        for (int i = 0; i < 300; i++) {
            g_assert_true(gum_quick_vm_eval(vm,
                "(() => { let s = 0; for (let i = 0; i < 1500; i++) s += i; console.log(s); return s; })()",
                "short.js", NULL, &err));
            g_assert_no_error(err);
        }
        g_atomic_int_set(&poll.stop, 1);
        g_thread_join(poller);
        gum_quick_vm_set_log_handler(vm, NULL, NULL, NULL);
        g_assert_cmpuint(poll.samples, >, 0);
        g_assert_cmpuint(poll.max_seq, >, 1);
        g_assert_false(poll.saw_bad_snapshot);
        g_assert_cmpint(g_atomic_int_get(&poll.log_destroys), ==,
            g_atomic_int_get(&poll.swaps_installed));
        g_assert_false(gum_quick_vm_is_executing(vm, NULL, NULL));

        /* 2c. Two-stage watchdog: tick 1 soft-interrupt by seq -> tick 2 repeat hang escalates
         * to terminate(), and dispose scope under unloading==TRUE reports is_executing()==FALSE */
        DisposeCheckState disp = { 0 };
        const GumQuickBindingDef disp_binding = {
            .name = "dispose_exec_check",
            .init = on_dispose_check_init,
            .dispose = on_dispose_check_dispose,
        };
        g_assert_true(gum_quick_vm_register_binding(vm, &disp_binding, &disp, &err));
        g_assert_no_error(err);

        TwoStageWatchdogCtx two_stage = { .vm = vm };
        gum_quick_vm_register_func(vm, "__signalReady2", host_signal_two_stage_ready,
            0, &two_stage, NULL);
        g_assert_true(gum_quick_vm_exec(vm,
            "setInterval(() => { __signalReady2(); while (true) {} }, 2);\n",
            "spin_interval.js", &err));
        g_assert_no_error(err);

        GThread *wd2 = g_thread_new("wd-two-stage", two_stage_watchdog_thread,
            &two_stage);
        gum_quick_vm_run(vm, TRUE);
        g_thread_join(wd2);
        g_assert_true(two_stage.soft_armed);
        g_assert_true(two_stage.escalated_terminate);
        g_assert_cmpuint(two_stage.seq2, >, two_stage.seq1);

        /* Pump posted do_start_unload while closing==FALSE so dispose runs under unloading==TRUE */
        while (gum_quick_vm_pump(vm, FALSE)) {}
        g_assert_cmpint(g_atomic_int_get(&disp.dispose_calls), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&disp.saw_executing_in_dispose), ==, 0);
        g_assert_false(gum_quick_vm_is_executing(vm, NULL, NULL));
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 3. gum_quick_vm_set_exit_handler() post-unwind, microtask, nested scope, and deferred_close */
    {
        ExitHandlerTestState st = { 0 };
        gboolean exited = FALSE;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &st,
            on_exit_handler_destroy);
        g_assert_true(gum_quick_vm_exec(vm,
            "Process.setExitCode(9);\n"
            "try { Process.exit(42); } finally { Process.exit(99); }\n",
            "ex.js", &err));
        g_assert_no_error(err);
        g_assert_cmpint(st.count, ==, 1);
        g_assert_cmpint(st.last_code, ==, 42);
        g_assert_false(st.was_executing_in_cb);
        g_assert_true(st.saw_exited_flag);
        g_assert_cmpint(st.seen_exit_code, ==, 42);
        g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &exited), ==, 42);
        g_assert_true(exited);

        /* Verify closed-VM handler registration immediately destroys user_data */
        ExitHandlerTestState closed_st = { 0 };
        gum_quick_vm_close(vm);
        g_assert_cmpint(st.destroys, ==, 1);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &closed_st,
            on_exit_handler_destroy);
        g_assert_cmpint(closed_st.destroys, ==, 1);
        gum_quick_vm_unref(vm);
    }

    /* 3b. Microtask no-arg Process.exit() inherits setExitCode() & locks against post-exit setExitCode */
    {
        ExitHandlerTestState st = { 0 };
        gboolean exited = FALSE;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &st,
            on_exit_handler_destroy);
        g_assert_true(gum_quick_vm_exec(vm,
            "Process.setExitCode(11);\n"
            "Promise.resolve().then(() => { Process.exit(); });\n"
            "Promise.resolve().then(() => { Process.setExitCode(88); });\n",
            "ex_microtask.js", &err));
        g_assert_no_error(err);
        g_assert_cmpint(st.count, ==, 1);
        g_assert_cmpint(st.last_code, ==, 11);
        g_assert_false(st.was_executing_in_cb);
        g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &exited), ==, 11);
        g_assert_true(exited);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(st.destroys, ==, 1);
    }

    /* 3c. Nested JS scope (scope_depth >= 2): exit_handler waits for outermost unwind */
    {
        ExitHandlerTestState st = { 0 };
        NestedExitHostCtx nested = { .exit_state = &st };
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &st,
            on_exit_handler_destroy);
        gum_quick_vm_register_func(vm, "__invokeInnerExit",
            host_invoke_inner_exit, 0, &nested, NULL);
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.__innerExit = () => { Process.exit(55); };\n"
            "__invokeInnerExit();\n"
            "Process.setExitCode(99);\n",
            "ex_nested.js", &err));
        g_assert_no_error(err);
        g_assert_true(nested.inner_call_ok);
        g_assert_false(nested.fired_prematurely_in_outer_scope);
        g_assert_cmpint(st.count, ==, 1);
        g_assert_cmpint(st.last_code, ==, 55);
        g_assert_false(st.was_executing_in_cb);
        g_assert_cmpint(gum_quick_vm_get_exit_code(vm, NULL), ==, 55);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(st.destroys, ==, 1);
    }

    /* 3d. Async timer Process.exit() also invokes exit handler post-unwind once */
    {
        ExitHandlerTestState st = { 0 };
        gboolean exited = FALSE;
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &st,
            on_exit_handler_destroy);
        g_assert_true(gum_quick_vm_exec(vm,
            "setTimeout(() => Process.exit(7), 5);\n"
            "setTimeout(() => Process.exit(99), 5);\n",
            "ex_async.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(st.count, ==, 1);
        g_assert_cmpint(st.last_code, ==, 7);
        g_assert_false(st.was_executing_in_cb);
        g_assert_true(st.saw_exited_flag);
        g_assert_cmpint(st.seen_exit_code, ==, 7);
        g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &exited), ==, 7);
        g_assert_true(exited);
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(st.destroys, ==, 1);
    }

    /* 3e. Re-entrant gum_quick_vm_close() with in-flight run_in_thread (usage_count > 0)
     * and overlapping terminate(): verifies flush_data ref handoff & zero deadlock/leak */
    for (int mode = 0; mode < 2; mode++) {
        AsyncReentrantCloseCtx rc = { .also_terminate = (mode == 1) };
        gint warn_hits = 0;
        ExitHandlerTestState fin_st = { 0 };
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_register_func(vm, "__startSlowWork",
            host_start_slow_work, 0, &rc, NULL);
        gum_quick_vm_register_func(vm, "__reentrantClose",
            host_reentrant_close_vm, 0, &rc, NULL);
        gum_quick_vm_set_exit_handler(vm, on_exit_handler_test, &fin_st,
            on_exit_handler_destroy);
        g_assert_true(gum_quick_vm_exec(vm,
            "__startSlowWork();\n"
            "setTimeout(() => __reentrantClose(), 5);\n",
            "reentrant_close_inflight.js", &err));
        g_assert_no_error(err);

        guint hid = g_log_set_handler(NULL, G_LOG_LEVEL_WARNING,
            silent_expected_warning_handler, &warn_hits);
        gum_quick_vm_run(vm, TRUE);
        g_log_remove_handler(NULL, hid);

        g_assert_cmpint(g_atomic_int_get(&rc.reentrant_calls), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&rc.work_started), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&rc.work_finished), ==, 1);
        g_assert_cmpint(warn_hits, ==, 1);
        g_assert_cmpint(fin_st.destroys, ==, 1);
        gum_quick_vm_unref(vm);
    }

    /* 4. gum_quick_vm_set_subprocess_hook(): exec/spawn, no-opts, default deny, input fail, flushing gate */
#ifdef G_OS_UNIX
    {
        SubprocessHookTestState st = { 0 };
        DisposeCheckState flush_disp = { .check_flushing_subproc = 1 };
        const GumQuickBindingDef flush_binding = {
            .name = "flush_subproc_check",
            .init = on_dispose_check_init,
            .dispose = on_dispose_check_dispose,
        };
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_register_binding(vm, &flush_binding,
            &flush_disp, &err));
        g_assert_no_error(err);
        gum_quick_vm_set_subprocess_hook(vm, on_test_subprocess_hook, &st,
            on_test_subprocess_hook_destroy);

        g_assert_true(gum_quick_vm_exec(vm,
            "const r = await Subprocess.exec(\n"
            "  ['/bin/sh', '-c', 'printf \"%s|%s|%s\" \"$GQJS_HOOK_TAG\" \"${GQJS_DANGEROUS:-unset}\" \"$(umask)\"'],\n"
            "  { env: { GQJS_HOOK_TAG: 'from-js', GQJS_DANGEROUS: 'bad' } }\n"
            ");\n"
            "globalThis.__hookOut = r.stdout;\n"
            "const rNoOpts = await Subprocess.exec(\n"
            "  ['/bin/sh', '-c', 'printf \"%s\" \"$GQJS_HOOK_TAG\"']\n"
            ");\n"
            "globalThis.__noOptsOut = rNoOpts.stdout;\n"
            "const sp = Subprocess.spawn(\n"
            "  ['/bin/sh', '-c', 'printf \"%s|%s\" \"$GQJS_HOOK_TAG\" \"$(umask)\"'],\n"
            "  { stdout: 'pipe' }\n"
            ");\n"
            "const dec = new TextDecoder();\n"
            "let spText = '';\n"
            "while (true) { const c = await sp.stdout.read(256); if (c.byteLength === 0) break; spText += dec.decode(c, { stream: true }); }\n"
            "spText += dec.decode();\n"
            "await sp.wait();\n"
            "sp.close();\n"
            "globalThis.__spawnOut = spText;\n"
            "let execCode = '', execMsg = '';\n"
            "try { await Subprocess.exec(['__denied_cmd__']); } catch (e) { execCode = e.code || ''; execMsg = e.message || ''; }\n"
            "globalThis.__execDeny = execCode + '|' + execMsg;\n"
            "let defCode = '', defMsg = '';\n"
            "try { await Subprocess.exec(['__denied_default__'], { input: 'hello-stdin' }); } catch (e) { defCode = e.code || ''; defMsg = e.message || ''; }\n"
            "globalThis.__defDeny = defCode + '|' + defMsg;\n"
            "let spawnCode = '', spawnMsg = '';\n"
            "try { Subprocess.spawn(['__denied_cmd__']); } catch (e) { spawnCode = e.code || ''; spawnMsg = e.message || ''; }\n"
            "globalThis.__spawnDeny = spawnCode + '|' + spawnMsg;\n",
            "subproc_hook.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        GVariant *out = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__hookOut", &out, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(out, NULL), ==, "from-host|unset|0077");
        g_variant_unref(out);

        GVariant *no_opts = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__noOptsOut", &no_opts, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(no_opts, NULL), ==, "from-host");
        g_variant_unref(no_opts);

        GVariant *spawn_out = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__spawnOut", &spawn_out, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(spawn_out, NULL), ==, "from-host|0077");
        g_variant_unref(spawn_out);

        GVariant *exec_deny = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__execDeny", &exec_deny, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(exec_deny, NULL), ==,
            "EACCES|blocked by host hook");
        g_variant_unref(exec_deny);

        GVariant *def_deny = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__defDeny", &def_deny, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(def_deny, NULL), ==,
            "EACCES|subprocess spawn denied by host policy");
        g_variant_unref(def_deny);

        GVariant *spawn_deny = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__spawnDeny", &spawn_deny, &err));
        g_assert_no_error(err);
        g_assert_cmpstr(g_variant_get_string(spawn_deny, NULL), ==,
            "EACCES|blocked by host hook");
        g_variant_unref(spawn_deny);

        g_assert_cmpint(st.calls, ==, 6);
        g_assert_cmpint(st.denied, ==, 3);
        g_assert_cmpint(st.child_setup_attached, ==, 3);

        /* Close while hook is still registered: dispose runs with core->flushing==TRUE,
         * Subprocess.spawn must fail with "VM is unloading" and MUST NOT invoke hook */
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_assert_cmpint(st.calls, ==, 6);
        g_assert_cmpint(st.destroys, ==, 1);
        g_assert_cmpstr(flush_disp.flush_subproc_err, ==, "VM is unloading");
        g_free(flush_disp.flush_subproc_err);
    }
#endif
}

typedef struct {
    gint alloc_calls;
    gint free_calls;
    gint realloc_calls;
    gint calloc_calls;
} CustomAllocStats;

static void *test_custom_calloc(void *opaque, size_t count, size_t size) {
    CustomAllocStats *st = opaque;
    g_atomic_int_inc(&st->calloc_calls);
    return calloc(count, size);
}

static void *test_custom_malloc(void *opaque, size_t size) {
    CustomAllocStats *st = opaque;
    g_atomic_int_inc(&st->alloc_calls);
    return malloc(size);
}

static void test_custom_free(void *opaque, void *ptr) {
    CustomAllocStats *st = opaque;
    if (ptr != NULL)
        g_atomic_int_inc(&st->free_calls);
    free(ptr);
}

#include <malloc.h>
static size_t test_custom_usable_size(const void *ptr) {
    return ptr ? malloc_usable_size((void *)ptr) : 0;
}

static void *test_custom_realloc(void *opaque, void *ptr, size_t size) {
    CustomAllocStats *st = opaque;
    g_atomic_int_inc(&st->realloc_calls);
    return realloc(ptr, size);
}

typedef struct {
    gint *destroy_counter;
    gpointer buf;
} ExternalBufBox;

static void external_buf_box_free(gpointer data) {
    ExternalBufBox *box = data;
    if (box->destroy_counter != NULL)
        g_atomic_int_inc(box->destroy_counter);
    g_free(box->buf);
    g_free(box);
}

static JSValue host_make_external_ab(GumQuickCall *call, gpointer ud) {
    gint *destroy_counter = ud;
    gint size = 0;
    guint flags = 0;
    if (!gum_quick_call_parse_args(call, "iu", &size, &flags))
        return JS_EXCEPTION;

    ExternalBufBox *box = g_new0(ExternalBufBox, 1);
    box->destroy_counter = destroy_counter;
    box->buf = (size > 0) ? g_malloc0((gsize)size) : NULL;
    if (box->buf != NULL && size > 0)
        ((guint8 *)box->buf)[0] = 0x5A;

    return gum_quick_array_buffer_new_external(call->ctx,
        box->buf, (gsize)size, external_buf_box_free, box, (guint32)flags);
}

static JSValue host_throw_long_utf8_error(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GString *s = g_string_new("PREFIX-");
    for (int i = 0; i < 40; i++)
        g_string_append(s, "中文错误消息0123456789-");
    g_string_append(s, "END_MARKER");
    JSValue res = gum_quick_call_throw(call, "%s", s->str);
    g_string_free(s, TRUE);
    return res;
}

static void test_phase1_memory_service_and_errors(void) {
    GError *err = NULL;

    /* 1. gum_quick_vm_close is transfer-none & idempotent; g_autoptr works both ways */
    {
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_nonnull(vm);

        GumQuickMemoryUsage live = { 0 }, after = { 0 };
        gum_quick_vm_get_memory_usage(vm, &live);
        g_assert_cmpuint(live.js_malloc_bytes, >, 0);
        g_assert_cmpuint(live.js_malloc_count, >, 0);
        g_assert_cmpuint(live.js_peak_bytes, >=, live.js_malloc_bytes);
        g_assert_cmpuint(live.peak_total_bytes, >=, live.js_malloc_bytes);
        g_assert_cmpuint(live.memory_limit_bytes, ==, 0);

        /* Double close is idempotent and leaves vm safely inspectable until unref */
        gum_quick_vm_close(vm);
        gum_quick_vm_close(vm);
        gum_quick_vm_get_memory_usage(vm, &after);
        g_assert_cmpuint(after.js_malloc_bytes, ==, 0);
        g_assert_cmpuint(after.js_malloc_count, ==, 0);
        g_assert_cmpuint(after.external_bytes, ==, 0);
        g_assert_cmpuint(after.external_count, ==, 0);
        g_assert_cmpuint(after.peak_total_bytes, >=, live.peak_total_bytes);
    }

    /* 1b. g_autoptr without explicit close auto-closes cleanly in dispose */
    {
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(vm, "setTimeout(() => {}, 10000);", "auto_close.js", &err));
        g_assert_no_error(err);
    }

    /* 2. Custom allocator + invalid allocator rejection */
    {
        const JSMallocFunctions bad_alloc = { .js_malloc = test_custom_malloc };
        GumQuickVmOptions bad_opts = { .allocator = &bad_alloc };
        GMainContext *ctx = g_main_context_new();
        g_assert_null(gum_quick_vm_new_with_options(ctx, &bad_opts, &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        CustomAllocStats stats = { 0 };
        const JSMallocFunctions good_alloc = {
            .js_calloc = test_custom_calloc,
            .js_malloc = test_custom_malloc,
            .js_free = test_custom_free,
            .js_realloc = test_custom_realloc,
            .js_malloc_usable_size = test_custom_usable_size,
        };
        GumQuickVmOptions opts = {
            .allocator = &good_alloc,
            .allocator_opaque = &stats,
        };
        g_autoptr(GumQuickVm) vm = gum_quick_vm_new_with_options(ctx, &opts, &err);
        g_main_context_unref(ctx);
        g_assert_no_error(err);
        g_assert_cmpint(g_atomic_int_get(&stats.calloc_calls), >, 0);
        g_assert_cmpint(g_atomic_int_get(&stats.alloc_calls), >, 0);
        gum_quick_vm_close(vm);
        g_assert_cmpint(g_atomic_int_get(&stats.free_calls), >, 0);
    }

    /* 3. Public gum_quick_array_buffer_new_external flags, unified quota & long UTF-8 errors */
    {
        gint destroys = 0;
        GumQuickVmOptions opts = { .memory_limit_bytes = 2 * 1024 * 1024 };
        GMainContext *ctx = g_main_context_new();
        g_autoptr(GumQuickVm) vm = gum_quick_vm_new_with_options(ctx, &opts, &err);
        g_main_context_unref(ctx);
        g_assert_no_error(err);

        gum_quick_vm_register_func(vm, "makeExtAb", host_make_external_ab, 2, &destroys, NULL);
        gum_quick_vm_register_func(vm, "throwLongUtf8", host_throw_long_utf8_error, 0, NULL, NULL);

        /* len == 0 invokes destroy immediately; READONLY blocks writes & transfer; PINNED allows write & blocks all 3 transfers */
        g_assert_true(gum_quick_vm_exec(vm,
            "const z = makeExtAb(0, 1);\n"
            "if (z.byteLength !== 0) throw new Error('zero len');\n"
            "const ro = makeExtAb(64, 3); // ACCOUNTED | READONLY\n"
            "if (!ro.immutable || new Uint8Array(ro)[0] !== 0x5A) throw new Error('ro');\n"
            "const roView = new Uint8Array(ro);\n"
            "roView[0] = 1;\n"
            "if (roView[0] !== 0x5A) throw new Error('ro mutated');\n"
            "let roThrew = 0;\n"
            "try { roView.set([1]); } catch (e) { if (e instanceof TypeError) roThrew++; }\n"
            "try { new DataView(ro).setUint8(0, 1); } catch (e) { if (e instanceof TypeError) roThrew++; }\n"
            "try { ro.transfer(); } catch (e) { if (e instanceof TypeError) roThrew++; }\n"
            "try { ro.transferToImmutable(); } catch (e) { if (e instanceof TypeError) roThrew++; }\n"
            "if (roThrew !== 4) throw new Error('ro guards: ' + roThrew);\n"
            "const pin = makeExtAb(64, 5); // ACCOUNTED | PINNED\n"
            "const u8 = new Uint8Array(pin); u8[0] = 0x77;\n"
            "if (u8[0] !== 0x77) throw new Error('pin writable');\n"
            "let pinThrew = 0;\n"
            "try { pin.transfer(); } catch (e) { if (e instanceof TypeError) pinThrew++; }\n"
            "try { pin.transferToFixedLength(); } catch (e) { if (e instanceof TypeError) pinThrew++; }\n"
            "try { pin.transferToImmutable(); } catch (e) { if (e instanceof TypeError) pinThrew++; }\n"
            "if (pinThrew !== 3) throw new Error('pin guards: ' + pinThrew);\n"
            "globalThis.__hold = [ro, pin];\n",
            "ext_ab_flags.js", &err));
        g_assert_no_error(err);

        /* Zero-length buffer already destroyed; 2 live accounted buffers tracked in O(1) */
        g_assert_cmpint(g_atomic_int_get(&destroys), ==, 1);
        GumQuickMemoryUsage u = { 0 };
        gum_quick_vm_get_memory_usage(vm, &u);
        g_assert_cmpuint(u.external_count, ==, 2);
        g_assert_cmpuint(u.external_bytes, ==, 128);
        g_assert_cmpuint(u.memory_limit_bytes, ==, 2 * 1024 * 1024);

        /* Exceeding unified quota must throw OOM AND still invoke destroy() on rejected buffer */
        gint before_oom_destroys = g_atomic_int_get(&destroys);
        g_assert_false(gum_quick_vm_exec(vm,
            "makeExtAb(3 * 1024 * 1024, 1);\n",
            "ext_ab_oom.js", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "out of memory"));
        g_clear_error(&err);
        g_assert_cmpint(g_atomic_int_get(&destroys), ==, before_oom_destroys + 1);

        /* Long (>256B) UTF-8 error message is NOT truncated and remains valid UTF-8 even if globalThis.Error is tampered */
        g_assert_true(gum_quick_vm_exec(vm,
            "const origError = globalThis.Error;\n"
            "globalThis.Error = function() { return { hacked: true }; };\n"
            "try {\n"
            "  throwLongUtf8();\n"
            "  throw new origError('did not throw');\n"
            "} catch (e) {\n"
            "  if (!(e instanceof origError)) throw new origError('not native Error');\n"
            "  if (!e.message.startsWith('PREFIX-') || !e.message.endsWith('END_MARKER') || e.message.length < 500)\n"
            "    throw new origError('truncated: ' + e.message.length);\n"
            "} finally {\n"
            "  globalThis.Error = origError;\n"
            "}\n",
            "long_utf8_err.js", &err));
        g_assert_no_error(err);

        gum_quick_vm_close(vm);
        g_assert_cmpint(g_atomic_int_get(&destroys), ==, before_oom_destroys + 3);
    }
}

/* ── 21. Phase 3: Declarative Class/Prop ABI, BytesView, Options & GIO Bridge ── */

typedef struct {
    gint value;
    gint close_count;
    gint destroy_count;
    gint start_count;
    GString *order;
} Phase3Handle;

static gboolean p3_sync_close(gpointer handle, GError **error) {
    (void)error;
    Phase3Handle *h = handle;
    h->close_count++;
    return TRUE;
}

static void p3_async_close_done(GumQuickResource *res, gpointer ud) {
    (void)ud;
    gum_quick_resource_finish_close(res, NULL);
}

static gboolean p3_async_close_timer(gpointer ud) {
    GumQuickResource *res = ud;
    Phase3Handle *h = gum_quick_resource_get_handle(res);
    h->close_count++;
    p3_async_close_done(res, NULL);
    gum_quick_resource_unref(res);
    return G_SOURCE_REMOVE;
}

static void p3_async_close(GumQuickResource *res, gpointer handle) {
    (void)handle;
    GSource *src = g_timeout_source_new(5);
    g_source_set_callback(src, p3_async_close_timer,
                          gum_quick_resource_ref(res), NULL);
    g_source_attach(src, g_main_context_get_thread_default());
    g_source_unref(src);
}

static gint g_p3_destroyed = 0;

static void p3_handle_destroy(gpointer handle) {
    Phase3Handle *h = handle;
    g_atomic_int_inc(&g_p3_destroyed);
    if (h->order != NULL)
        g_string_free(h->order, TRUE);
    g_free(h);
}

static const GumQuickResourceOps k_p3_sync_ops = {
    .close_sync = p3_sync_close,
    .destroy = p3_handle_destroy,
};

static const GumQuickResourceOps k_p3_async_ops = {
    .close_async = p3_async_close,
    .destroy = p3_handle_destroy,
};

static const GumQuickClassDef k_p3_base_cls;
static const GumQuickClassDef k_p3_sub_cls;
static const GumQuickClassDef k_p3_async_cls;
static const GumQuickClassDef k_p3_protected_cls;

static JSValue p3_base_ctor(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint v = 0;
    if (!gum_quick_call_parse_args(call, "|i", &v))
        return JS_EXCEPTION;
    Phase3Handle *h = g_new0(Phase3Handle, 1);
    h->value = v;
    h->order = g_string_new("");
    return gum_quick_call_new_resource(call, &k_p3_base_cls, h, NULL, NULL);
}

static JSValue p3_base_get_val(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gpointer handle = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_p3_base_cls, FALSE, NULL, &handle))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, ((Phase3Handle *)handle)->value);
}

static JSValue p3_base_set_val(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gpointer handle = NULL;
    gint v = 0;
    if (!gum_quick_call_unwrap_resource(call, &k_p3_base_cls, TRUE, NULL, &handle))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "i", &v))
        return JS_EXCEPTION;
    ((Phase3Handle *)handle)->value = v;
    return JS_UNDEFINED;
}

static JSValue p3_base_get_closes(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gpointer handle = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_p3_base_cls, FALSE, NULL, &handle))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, ((Phase3Handle *)handle)->close_count);
}

static JSValue p3_base_static_tag(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return JS_NewString(call->ctx, "BASE_TAG");
}

static JSValue p3_base_static_ver(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return JS_NewInt32(call->ctx, 100);
}

static JSValue p3_base_async_validate(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint x = 0;
    if (!gum_quick_call_parse_args(call, "i", &x))
        return JS_EXCEPTION;
    if (x < 0)
        return gum_quick_call_throw_range(call, "must be >= 0, got %d", x);
    if (x == 0)
        return gum_quick_call_throw_type(call, "must be non-zero");
    return JS_NewSettledPromise(call->ctx, FALSE, JS_NewInt32(call->ctx, x * 2));
}

static const GumQuickFuncDef k_p3_base_methods[] = {
    GUM_QUICK_ASYNC_FUNC("validateAsync", p3_base_async_validate, 1),
    GUM_QUICK_FUNC_END,
};

static const GumQuickPropDef k_p3_base_props[] = {
    { "value",  p3_base_get_val,    p3_base_set_val },
    { "closes", p3_base_get_closes, NULL },
    GUM_QUICK_PROP_END,
};

static const GumQuickFuncDef k_p3_base_statics[] = {
    GUM_QUICK_FUNC("tag", p3_base_static_tag, 0),
    GUM_QUICK_FUNC_END,
};

static const GumQuickPropDef k_p3_base_static_props[] = {
    { "version", p3_base_static_ver, NULL },
    GUM_QUICK_PROP_END,
};

static const GumQuickClassDef k_p3_base_cls = {
    .name = "P3Base",
    .ctor = p3_base_ctor,
    .ctor_length = 1,
    .flags = GUM_QUICK_CLASS_FLAG_AUTO_SYNC_CLOSE,
    .resource_ops = &k_p3_sync_ops,
    .resource_flags = GUM_QUICK_RESOURCE_FLAG_SERIALIZED,
    .methods = k_p3_base_methods,
    .props = k_p3_base_props,
    .static_funcs = k_p3_base_statics,
    .static_props = k_p3_base_static_props,
};

static JSValue p3_sub_ctor(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint v = 0;
    if (!gum_quick_call_parse_args(call, "|i", &v))
        return JS_EXCEPTION;
    Phase3Handle *h = g_new0(Phase3Handle, 1);
    h->value = v + 10;
    return gum_quick_call_new_resource(call, &k_p3_sub_cls, h, NULL, NULL);
}

static JSValue p3_sub_double(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gpointer handle = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_p3_sub_cls, TRUE, NULL, &handle))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, ((Phase3Handle *)handle)->value * 2);
}

static const GumQuickFuncDef k_p3_sub_methods[] = {
    GUM_QUICK_FUNC("doubled", p3_sub_double, 0),
    GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef k_p3_sub_cls = {
    .name = "P3Sub",
    .parent = &k_p3_base_cls,
    .ctor = p3_sub_ctor,
    .ctor_length = 1,
    .flags = GUM_QUICK_CLASS_FLAG_AUTO_SYNC_CLOSE,
    .resource_ops = &k_p3_sync_ops,
    .methods = k_p3_sub_methods,
};

static JSValue p3_async_ctor(GumQuickCall *call, gpointer ud) {
    (void)ud;
    Phase3Handle *h = g_new0(Phase3Handle, 1);
    h->order = g_string_new("");
    return gum_quick_call_new_resource(call, &k_p3_async_cls, h, NULL, NULL);
}

static JSValue p3_async_get_closes(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gpointer handle = NULL;
    if (!gum_quick_call_unwrap_resource(call, &k_p3_async_cls, FALSE, NULL, &handle))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, ((Phase3Handle *)handle)->close_count);
}

static const GumQuickPropDef k_p3_async_props[] = {
    { "closes", p3_async_get_closes, NULL },
    GUM_QUICK_PROP_END,
};

static const GumQuickClassDef k_p3_async_cls = {
    .name = "P3Async",
    .ctor = p3_async_ctor,
    .ctor_length = 0,
    .flags = GUM_QUICK_CLASS_FLAG_AUTO_ASYNC_CLOSE,
    .resource_ops = &k_p3_async_ops,
    .props = k_p3_async_props,
};

static const GumQuickClassDef k_p3_protected_cls = {
    .name = "P3Protected",
    .ctor = NULL, /* non-constructible from JS */
};

/* Regression: custom [Symbol.dispose] + [Symbol.toStringTag] on a resource class
 * without AUTO_SYNC_CLOSE (exercises JS_GetOwnProperty non-NULL desc + [Symbol.*] keys). */
static gint g_p3_custom_disp_hits = 0;

static JSValue p3_custom_sym_ctor(GumQuickCall *call, gpointer ud) {
    (void)ud;
    Phase3Handle *h = g_new0(Phase3Handle, 1);
    return gum_quick_call_new_resource(call, ud, h, NULL, NULL);
}

static JSValue p3_custom_sym_dispose(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, ud, FALSE, &res, NULL))
        return JS_EXCEPTION;
    g_p3_custom_disp_hits++;
    gum_quick_resource_close_sync(res, NULL);
    return JS_UNDEFINED;
}

static JSValue p3_custom_sym_tag(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return JS_NewString(call->ctx, "P3CustomSym");
}

static const GumQuickFuncDef k_p3_custom_sym_methods[] = {
    GUM_QUICK_FUNC("[Symbol.dispose]", p3_custom_sym_dispose, 0),
    GUM_QUICK_FUNC_END,
};

static const GumQuickPropDef k_p3_custom_sym_props[] = {
    { "[Symbol.toStringTag]", p3_custom_sym_tag, NULL },
    GUM_QUICK_PROP_END,
};

static const GumQuickClassDef k_p3_custom_sym_cls = {
    .name = "P3CustomSym",
    .ctor = p3_custom_sym_ctor,
    .resource_ops = &k_p3_sync_ops,
    .methods = k_p3_custom_sym_methods,
    .props = k_p3_custom_sym_props,
};

/* Regression: watch_source callback returning G_SOURCE_REMOVE without settling
 * must break ref-cycle, destroy user_data, and trigger do_abandon rejection. */
static gint g_p3_abandon_watch_freed = 0;

static void p3_abandon_watch_free(gpointer ud) {
    (void)ud;
    g_atomic_int_inc(&g_p3_abandon_watch_freed);
}

static gboolean p3_abandon_watch_cb(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    (void)p; (void)ctx; (void)ud;
    return G_SOURCE_REMOVE; /* intentionally do NOT settle */
}

static JSValue p3_watch_abandon(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return gum_quick_call_watch_source(call, NULL, g_timeout_source_new(5),
                                       p3_abandon_watch_cb, GINT_TO_POINTER(1),
                                       p3_abandon_watch_free);
}

/* Regression: throw_error_with_prop on non-GIO submit_async path (gio_op == NULL). */
static gboolean p3_non_gio_prop_timer(gpointer ud) {
    GumQuickPromise *p = ud;
    GumQuickVm *vm = gum_quick_promise_get_vm(p);
    JSValue exc = JS_UNDEFINED;
    {
        g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
        JSContext *ctx = gum_quick_scope_get_js_context(scope);
        GError *gerr = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "non-gio cancel");
        JSValue thrown = gum_quick_promise_throw_error_with_prop(
            p, ctx, &gerr, "partialSize", JS_NewInt32(ctx, 77));
        (void)thrown;
        exc = JS_GetException(ctx);
    }
    gum_quick_promise_reject_js(p, exc);
    gum_quick_promise_unref(p);
    return G_SOURCE_REMOVE;
}

static void p3_non_gio_prop_start(GumQuickPromise *p, gpointer handle, gpointer op_data) {
    (void)handle; (void)op_data;
    GSource *src = g_timeout_source_new(20);
    g_source_set_callback(src, p3_non_gio_prop_timer, p, NULL);
    g_source_attach(src, gum_quick_vm_get_main_context(gum_quick_promise_get_vm(p)));
    g_source_unref(src);
}

static JSValue p3_non_gio_prop_cancel(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "|V", &opts))
        return JS_EXCEPTION;
    const GumQuickPromiseOptions popts = { .js_options = &opts };
    return gum_quick_call_submit_async(call, &popts, NULL, NULL,
                                       p3_non_gio_prop_start);
}

typedef struct {
    gint id;
    guint delay_ms;
    gboolean sync_settle;
    Phase3Handle *owner;
} P3SerialOpData;

static gboolean p3_serial_timer(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    P3SerialOpData *d = ud;
    (void)ctx;
    g_assert_nonnull(gum_quick_promise_get_vm(p));
    g_string_append_printf(d->owner->order, "E%d,", d->id);
    gum_quick_promise_resolve(p, g_variant_new_int32(d->id * 10));
    return G_SOURCE_REMOVE;
}

static void p3_serial_start(GumQuickPromise *p, gpointer handle, gpointer op_data) {
    g_autoptr(GumQuickPromise) owned = p;
    Phase3Handle *h = handle;
    P3SerialOpData *d = op_data;
    h->start_count++;
    g_string_append_printf(h->order, "S%d,", d->id);
    if (d->sync_settle) {
        g_string_append_printf(h->order, "E%d,", d->id);
        gum_quick_promise_resolve_va(owned, "i", d->id * 10);
        return;
    }
    gum_quick_promise_watch_source(owned, g_timeout_source_new(d->delay_ms),
                                   p3_serial_timer, d, NULL);
}

static JSValue p3_submit_serial(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue obj = JS_UNDEFINED;
    gint id = 0;
    guint delay_ms = 10;
    gboolean sync_settle = FALSE;
    JSValue opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "Oi|utV", &obj, &id, &delay_ms,
                                   &sync_settle, &opts))
        return JS_EXCEPTION;

    GumQuickResource *res = NULL;
    gpointer handle = NULL;
    if (!gum_quick_resource_unwrap(call->vm, obj, &k_p3_base_cls, TRUE, &res, &handle))
        return JS_EXCEPTION;

    P3SerialOpData *d = g_new0(P3SerialOpData, 1);
    d->id = id;
    d->delay_ms = delay_ms;
    d->sync_settle = sync_settle;
    d->owner = handle;

    const GumQuickPromiseOptions popts = { .resource = res, .js_options = &opts };
    return gum_quick_call_submit_async(call, &popts, d, g_free, p3_serial_start);
}

static JSValue p3_serial_order(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue obj = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "O", &obj))
        return JS_EXCEPTION;
    gpointer handle = NULL;
    if (!gum_quick_resource_unwrap(call->vm, obj, &k_p3_base_cls, FALSE, NULL, &handle))
        return JS_EXCEPTION;
    Phase3Handle *h = handle;
    return JS_NewString(call->ctx, h->order != NULL ? h->order->str : "");
}

static JSValue p3_bytes_and_int(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickBytesView view = { NULL, 0 };
    gint mult = 1;
    if (!gum_quick_call_parse_args(call, "y?|i", &view, &mult))
        return JS_EXCEPTION;
    if (view.data == NULL)
        return JS_NewInt32(call->ctx, -1);
    guint32 sum = 0;
    for (gsize i = 0; i < view.size; i++)
        sum += view.data[i];
    return JS_NewInt32(call->ctx, (gint32)(sum * (guint32)mult));
}

static JSValue p3_bytes_and_variant(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickBytesView view = { NULL, 0 };
    GVariant *v = NULL;
    if (!gum_quick_call_parse_args(call, "yG", &view, &v))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, (gint32)view.size);
}

static JSValue p3_six_strings(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *a, *b, *c, *d, *e, *f;
    if (!gum_quick_call_parse_args(call, "ssssss", &a, &b, &c, &d, &e, &f))
        return JS_EXCEPTION;
    gchar *joined = g_strdup_printf("%s-%s-%s-%s-%s-%s", a, b, c, d, e, f);
    return gum_quick_string_take_to_js(call->ctx, joined);
}

static gboolean p3_opt_timer(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    (void)ctx;
    (void)ud;
    gum_quick_promise_resolve(p, g_variant_new_string("ok"));
    return G_SOURCE_REMOVE;
}

static JSValue p3_parse_opts_and_wait(GumQuickCall *call, gpointer ud) {
    (void)ud;
    guint delay_ms = 500;
    JSValue opts = JS_UNDEFINED;
    JSValueConst plain = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "u|V", &delay_ms, &opts))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_options(call, opts, &plain))
        return JS_EXCEPTION;

    gboolean fail_early = FALSE;
    guint def_timeout = 0;
    gboolean has_def = FALSE;
    if (!gum_quick_call_opt_bool(call, plain, "failEarly", &fail_early) ||
        !gum_quick_call_opt_uint(call, plain, "defaultTimeout", &def_timeout, &has_def))
        return JS_EXCEPTION;

    if (fail_early)
        return gum_quick_call_throw_type(call, "early fail after parse_options");

    const GumQuickPromiseOptions popts = {
        .default_timeout_ms = has_def ? def_timeout : 0,
    };
    return gum_quick_call_watch_source(call, &popts, g_timeout_source_new(delay_ms),
                                       p3_opt_timer, NULL, NULL);
}

static JSValue p3_roundtrip_strv(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue arr = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "A", &arr))
        return JS_EXCEPTION;
    gchar **strv = NULL;
    guint len = 0;
    if (!gum_quick_js_to_strv(call->ctx, arr, TRUE, &strv, &len))
        return JS_EXCEPTION;
    JSValue out = gum_quick_strv_to_js(call->ctx, (const gchar * const *)strv, (gssize)len);
    g_strfreev(strv);
    return out;
}

/* GIO bridge test ops */
typedef struct {
    GInputStream *stream;
    guint8 buf[16];
    guint delay_ms;
    gboolean fail_not_found;
    gboolean attach_partial;
} P3GioOp;

static void p3_gio_op_free(gpointer p) {
    P3GioOp *op = p;
    g_clear_object(&op->stream);
    g_free(op);
}

static void p3_gio_read_start(GumQuickResource *res, gpointer handle,
                              gpointer op_data, GCancellable *cancellable,
                              GAsyncReadyCallback cb, gpointer cb_data) {
    (void)res; (void)handle;
    P3GioOp *op = op_data;
    g_input_stream_read_async(op->stream, op->buf, sizeof(op->buf),
                              G_PRIORITY_DEFAULT, cancellable, cb, cb_data);
}

static JSValue p3_gio_read_finish(GumQuickPromise *promise, JSContext *ctx,
                                  GObject *source_object, GAsyncResult *result,
                                  gpointer op_data) {
    P3GioOp *op = op_data;
    GError *err = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source_object), result, &err);
    if (n < 0)
        return gum_quick_throw_error(ctx, &err);
    return gum_quick_bytes_take_to_js(ctx, g_bytes_new(op->buf, (gsize)n));
}

static JSValue p3_gio_read_mem(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue obj = JS_UNDEFINED;
    const gchar *text = NULL;
    if (!gum_quick_call_parse_args(call, "Os", &obj, &text))
        return JS_EXCEPTION;
    GumQuickResource *res = NULL;
    if (!gum_quick_resource_unwrap(call->vm, obj, &k_p3_base_cls, TRUE, &res, NULL))
        return JS_EXCEPTION;

    P3GioOp *op = g_new0(P3GioOp, 1);
    op->stream = g_memory_input_stream_new_from_data(g_strdup(text),
                                                     (gssize)strlen(text), g_free);
    const GumQuickPromiseOptions popts = { .resource = res };
    return gum_quick_call_submit_gio(call, &popts, p3_gio_read_start,
                                     p3_gio_read_finish, NULL, op, p3_gio_op_free);
}

static void p3_fake_gio_worker(GTask *task, gpointer src, gpointer td,
                               GCancellable *cancellable) {
    (void)src;
    P3GioOp *op = td;
    guint elapsed = 0;
    while (elapsed < op->delay_ms) {
        if (!op->fail_not_found && g_cancellable_is_cancelled(cancellable)) {
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                    "simulated gio cancel");
            return;
        }
        g_usleep(2000);
        elapsed += 2;
    }
    if (op->fail_not_found) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                "simulated enoent");
        return;
    }
    if (g_cancellable_is_cancelled(cancellable)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "simulated gio cancel");
        return;
    }
    g_task_return_boolean(task, TRUE);
}

static JSValue p3_fake_gio_finish(GumQuickPromise *promise, JSContext *ctx,
                                  GObject *source_object, GAsyncResult *result,
                                  gpointer op_data) {
    (void)source_object;
    P3GioOp *op = op_data;
    GError *err = NULL;
    if (!g_task_propagate_boolean(G_TASK(result), &err)) {
        if (op->attach_partial) {
            static const guint8 partial[2] = { 0xca, 0xfe };
            JSValue ab = gum_quick_bytes_take_to_js(ctx, g_bytes_new(partial, 2));
            return gum_quick_promise_throw_error_with_prop(
                promise, ctx, &err, "partialData", ab);
        }
        return gum_quick_throw_error(ctx, &err);
    }
    return JS_NewString(ctx, "gio-ok");
}

static JSValue p3_gio_sim(GumQuickCall *call, gpointer ud) {
    (void)ud;
    guint delay_ms = 20;
    gboolean fail_nf = FALSE;
    gboolean attach_partial = FALSE;
    JSValue opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "u|ttV", &delay_ms, &fail_nf,
                                   &attach_partial, &opts))
        return JS_EXCEPTION;

    P3GioOp *op = g_new0(P3GioOp, 1);
    op->delay_ms = delay_ms;
    op->fail_not_found = fail_nf;
    op->attach_partial = attach_partial;

    const GumQuickPromiseOptions popts = { .js_options = &opts };
    GCancellable *cancellable = NULL;
    gpointer gio_data = NULL;
    JSValue js_p = gum_quick_call_new_gio_promise(call, &popts,
        p3_fake_gio_finish, NULL, op, p3_gio_op_free, &cancellable, &gio_data);
    if (gio_data == NULL)
        return js_p;

    GTask *task = g_task_new(NULL, cancellable,
                             gum_quick_promise_gio_callback, gio_data);
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, op, NULL);
    g_task_run_in_thread(task, p3_fake_gio_worker);
    g_object_unref(task);
    return js_p;
}

static void p3_on_js_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    gchar **out = ud;
    (void)vm;
    g_free(*out);
    *out = g_strdup(info->stack ? info->stack : info->message);
}

static void test_phase3_declarative_abi_and_gio_bridge(void) {
    GError *err = NULL;
    gchar *js_err = NULL;
    g_p3_destroyed = 0;

    g_autoptr(GumQuickVm) vm = new_private_vm(&err);
    g_assert_no_error(err);
    gum_quick_vm_set_error_handler(vm, p3_on_js_error, &js_err, NULL);

    {
        g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
        JSContext *ctx = gum_quick_scope_get_js_context(scope);
        g_assert_nonnull(ctx);
        JSValue g = JS_GetGlobalObject(ctx);
        /* Register subclass FIRST to verify automatic recursive parent registration! */
        g_assert_true(gum_quick_vm_register_class(vm, &k_p3_sub_cls, g, NULL, NULL));
        g_assert_true(gum_quick_vm_register_class(vm, &k_p3_base_cls, g, NULL, NULL));
        g_assert_true(gum_quick_vm_register_class(vm, &k_p3_async_cls, g, NULL, NULL));
        g_assert_true(gum_quick_vm_register_class(vm, &k_p3_protected_cls, g, NULL, NULL));
        g_assert_true(gum_quick_vm_register_class(vm, &k_p3_custom_sym_cls, g,
                                                  (gpointer)&k_p3_custom_sym_cls, NULL));
        JS_FreeValue(ctx, g);
    }

    const GumQuickFuncDef fns[] = {
        GUM_QUICK_ASYNC_FUNC("submitSerial",   p3_submit_serial,      2),
        GUM_QUICK_FUNC("serialOrder",          p3_serial_order,       1),
        GUM_QUICK_FUNC("bytesAndInt",          p3_bytes_and_int,      1),
        GUM_QUICK_FUNC("bytesAndVariant",      p3_bytes_and_variant,  2),
        GUM_QUICK_FUNC("sixStrings",           p3_six_strings,        6),
        GUM_QUICK_ASYNC_FUNC("parseOptsWait",  p3_parse_opts_and_wait, 1),
        GUM_QUICK_FUNC("roundtripStrv",        p3_roundtrip_strv,     1),
        GUM_QUICK_ASYNC_FUNC("gioReadMem",     p3_gio_read_mem,       2),
        GUM_QUICK_ASYNC_FUNC("gioSim",         p3_gio_sim,            1),
        GUM_QUICK_ASYNC_FUNC("watchAbandon",   p3_watch_abandon,      0),
        GUM_QUICK_ASYNC_FUNC("nonGioProp",     p3_non_gio_prop_cancel, 1),
        GUM_QUICK_FUNC_END,
    };
    gum_quick_vm_register_module(vm, "P3", fns, NULL, NULL);

    g_assert_true(gum_quick_vm_exec(vm,
        "(async () => {\n"
        "  const eq = (a, b, m) => { if (a !== b) throw new Error(`${m}: ${a} !== ${b}`); };\n"
        "\n"
        "  /* 1. Declarative class inheritance, props, statics, illegal ctor, AUTO_CLOSE + using */\n"
        "  eq(P3Base.tag(), 'BASE_TAG', 'static func');\n"
        "  eq(P3Base.version, 100, 'static prop');\n"
        "  let illegalThrew = false;\n"
        "  try { new P3Protected(); } catch (e) { illegalThrew = e instanceof TypeError; }\n"
        "  eq(illegalThrew, true, 'ctor==NULL throws TypeError');\n"
        "  {\n"
        "    using s = new P3Sub(5);\n"
        "    eq(s instanceof P3Sub, true, 'sub instanceof P3Sub');\n"
        "    eq(s instanceof P3Base, true, 'sub instanceof P3Base');\n"
        "    eq(s.value, 15, 'getter');\n"
        "    s.value = 21;\n"
        "    eq(s.doubled(), 42, 'setter + sub method');\n"
        "    eq(s.closes, 0, 'open closes');\n"
        "    s.close();\n"
        "    eq(s.closes, 1, 'sync close');\n"
        "  } /* Symbol.dispose is idempotent on already-closed resource */\n"
        "  {\n"
        "    let asyncRef;\n"
        "    {\n"
        "      await using a = new P3Async();\n"
        "      asyncRef = a;\n"
        "      eq(a.closes, 0, 'async open');\n"
        "    }\n"
        "    eq(asyncRef.closes, 1, 'await using ran close_async');\n"
        "    await asyncRef.close();\n"
        "    eq(asyncRef.closes, 1, 'async close idempotent');\n"
        "  }\n"
        "  /* GUM_QUICK_FUNC_FLAG_ASYNC converts thrown Type/RangeError to rejected Promise */\n"
        "  const b0 = new P3Base(1);\n"
        "  eq(await b0.validateAsync(7), 14, 'async func ok');\n"
        "  let rErr = null;\n"
        "  try { await b0.validateAsync(-3); } catch (e) { rErr = e; }\n"
        "  eq(rErr instanceof RangeError, true, 'async RangeError');\n"
        "  let tErr = null;\n"
        "  try { await b0.validateAsync(0); } catch (e) { tErr = e; }\n"
        "  eq(tErr instanceof TypeError, true, 'async TypeError');\n"
        "\n"
        "  /* 2. GumQuickBytesView ('y'/'y?') anti-reentrancy UAF + 0-len + overflow cleanups */\n"
        "  const u8 = new Uint8Array([10, 20, 30, 40]);\n"
        "  eq(P3.bytesAndInt(u8.subarray(1, 3), 2), 100, 'subarray byteOffset');\n"
        "  eq(P3.bytesAndInt(new ArrayBuffer(0), 5), 0, 'empty AB normalized');\n"
        "  eq(P3.bytesAndInt(null), -1, 'y? null');\n"
        "  const ab = new ArrayBuffer(4);\n"
        "  new Uint8Array(ab).set([1, 2, 3, 4]);\n"
        "  let detachThrew = false;\n"
        "  let getterRan = false;\n"
        "  try {\n"
        "    P3.bytesAndVariant(ab, { get trigger() { getterRan = true; ab.transfer(); return 3; } });\n"
        "  } catch (e) { detachThrew = e instanceof TypeError; }\n"
        "  eq(getterRan, true, 'JS getter ran during later arg parse');\n"
        "  eq(detachThrew, true, 'deferred BytesView detects transfer during coercion');\n"
        "  eq(P3.sixStrings('a', 'b', 'c', 'd', 'e', 'f'), 'a-b-c-d-e-f', 'overflow cleanups');\n"
        "  eq(JSON.stringify(P3.roundtripStrv(['x', 'y'])), '[\"x\",\"y\"]', 'strv roundtrip');\n"
        "\n"
        "  /* 3. parse_options early-error cleanup, single getter eval, default_timeout_ms */\n"
        "  const acEarly = new AbortController();\n"
        "  let earlyErr = null;\n"
        "  try { await P3.parseOptsWait(100, { signal: acEarly.signal, failEarly: true }); }\n"
        "  catch (e) { earlyErr = e; }\n"
        "  eq(earlyErr instanceof TypeError, true, 'parse_options early error');\n"
        "  let getterHits = 0;\n"
        "  let defTimeoutErr = null;\n"
        "  try {\n"
        "    await P3.parseOptsWait(500, {\n"
        "      get timeout() { getterHits++; return undefined; },\n"
        "      defaultTimeout: 20,\n"
        "    });\n"
        "  } catch (e) { defTimeoutErr = e; }\n"
        "  eq(getterHits, 1, 'options getter evaluated exactly once');\n"
        "  eq(defTimeoutErr.name, 'TimeoutError', 'default_timeout_ms fired');\n"
        "\n"
        "  /* 4. Layer 0 submit_async: FIFO, mid-queue cancel, sync settle iterative advance */\n"
        "  const ac2 = new AbortController();\n"
        "  const sp1 = P3.submitSerial(b0, 1, 25, false);\n"
        "  const sp2 = P3.submitSerial(b0, 2, 25, false, { signal: ac2.signal });\n"
        "  const sp3 = P3.submitSerial(b0, 3, 0, true);\n"
        "  const sp4 = P3.submitSerial(b0, 4, 0, true);\n"
        "  ac2.abort('mid-queue-cancel');\n"
        "  let sp2Err = null;\n"
        "  try { await sp2; } catch (e) { sp2Err = e; }\n"
        "  eq(sp2Err, 'mid-queue-cancel', 'mid-queue instant cancel');\n"
        "  eq(await sp1, 10, 'serial #1');\n"
        "  eq(await sp3, 30, 'serial #3 sync settle');\n"
        "  eq(await sp4, 40, 'serial #4 sync settle');\n"
        "  eq(P3.serialOrder(b0), 'S1,E1,S3,E3,S4,E4,', 'FIFO order without #2 starting');\n"
        "\n"
        "  /* 5. Layer 1 GIO bridge: submit_gio + new_gio_promise + throw_error_with_prop */\n"
        "  const [g1, g2] = await Promise.all([\n"
        "    P3.gioReadMem(b0, 'HELLO'),\n"
        "    P3.gioReadMem(b0, 'WORLD'),\n"
        "  ]);\n"
        "  eq(new TextDecoder().decode(g1), 'HELLO', 'submit_gio #1');\n"
        "  eq(new TextDecoder().decode(g2), 'WORLD', 'submit_gio #2');\n"
        "\n"
        "  /* Business error (ENOENT) must NOT be overwritten by late abort */\n"
        "  const acLate = new AbortController();\n"
        "  const pBiz = P3.gioSim(15, true, false, { signal: acLate.signal });\n"
        "  setTimeout(() => acLate.abort('late-abort'), 5);\n"
        "  let bizErr = null;\n"
        "  try { await pBiz; } catch (e) { bizErr = e; }\n"
        "  eq(bizErr.code, 'ENOENT', 'real business error preserved over late abort');\n"
        "\n"
        "  /* throw_error_with_prop with primitive AbortSignal reason preserves partialData + cause */\n"
        "  const acPrim = new AbortController();\n"
        "  const pPrim = P3.gioSim(200, false, true, { signal: acPrim.signal });\n"
        "  setTimeout(() => acPrim.abort('stop-prim'), 10);\n"
        "  let primErr = null;\n"
        "  try { await pPrim; } catch (e) { primErr = e; }\n"
        "  eq(primErr instanceof Error, true, 'prim AbortError instanceof Error');\n"
        "  eq(primErr.name, 'AbortError', 'prim AbortError name');\n"
        "  eq(primErr.code, 'ABORT_ERR', 'prim AbortError code');\n"
        "  eq(primErr.cause, 'stop-prim', 'prim cause preserved');\n"
        "  eq(new Uint8Array(primErr.partialData)[0], 0xca, 'prim partialData[0]');\n"
        "  eq(new Uint8Array(primErr.partialData)[1], 0xfe, 'prim partialData[1]');\n"
        "\n"
        "  /* throw_error_with_prop with shared object reason must NOT mutate signal.reason */\n"
        "  const sharedReason = new Error('shared-reason');\n"
        "  const acShared = new AbortController();\n"
        "  const pShared = P3.gioSim(200, false, true, { signal: acShared.signal });\n"
        "  setTimeout(() => acShared.abort(sharedReason), 10);\n"
        "  let shErr = null;\n"
        "  try { await pShared; } catch (e) { shErr = e; }\n"
        "  eq(shErr.name, 'AbortError', 'shared AbortError name');\n"
        "  eq(shErr.cause, sharedReason, 'shared cause identity');\n"
        "  eq(sharedReason.partialData, undefined, 'shared signal.reason NOT mutated');\n"
        "  eq(new Uint8Array(shErr.partialData)[0], 0xca, 'shared partialData[0]');\n"
        "\n"
        "  /* throw_error_with_prop with { timeout } */\n"
        "  let toErr = null;\n"
        "  try { await P3.gioSim(200, false, true, { timeout: 15 }); } catch (e) { toErr = e; }\n"
        "  eq(toErr.name, 'TimeoutError', 'timeout partial name');\n"
        "  eq(toErr.code, 'TIMEOUT_ERR', 'timeout partial code');\n"
        "  eq(new Uint8Array(toErr.partialData)[1], 0xfe, 'timeout partialData[1]');\n"
        "\n"
        "  /* 6. Round 5 regressions: [Symbol.*] in ClassDef, watch_source abandon, non-GIO throw_error_with_prop */\n"
        "  {\n"
        "    using cs = new P3CustomSym();\n"
        "    eq(Object.prototype.toString.call(cs), '[object P3CustomSym]', 'declarative [Symbol.toStringTag]');\n"
        "  }\n"
        "  let waErr = null;\n"
        "  try { await P3.watchAbandon(); } catch (e) { waErr = e; }\n"
        "  eq(waErr !== null && /abandoned/i.test(waErr.message), true, 'watch_source G_SOURCE_REMOVE triggers abandon');\n"
        "  const acNg = new AbortController();\n"
        "  const ngP = P3.nonGioProp({ signal: acNg.signal });\n"
        "  setTimeout(() => acNg.abort('non-gio-stop'), 5);\n"
        "  let ngErr = null;\n"
        "  try { await ngP; } catch (e) { ngErr = e; }\n"
        "  eq(ngErr !== null && ngErr.name === 'AbortError' && ngErr.cause === 'non-gio-stop' && ngErr.partialSize === 77, true, 'non-GIO throw_error_with_prop preserves prop across abort');\n"
        "\n"
        "  b0.close();\n"
        "  globalThis.p3Done = true;\n"
        "})();\n",
        "phase3_suite.js", &err));
    g_assert_no_error(err);
    gum_quick_vm_run(vm, TRUE);

    if (js_err != NULL) {
        g_printerr("[phase3_suite.js error]\n%s\n", js_err);
        g_free(js_err);
        g_assert_not_reached();
    }

    GVariant *done = NULL;
    g_assert_true(gum_quick_vm_get_global(vm, "p3Done", &done, &err));
    g_assert_no_error(err);
    g_assert_true(g_variant_get_boolean(done));
    g_variant_unref(done);

    gum_quick_vm_close(vm);
    g_assert_cmpint(g_p3_custom_disp_hits, ==, 1);
    g_assert_cmpint(g_atomic_int_get(&g_p3_abandon_watch_freed), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&g_p3_destroyed), ==, 4);
}

/* ── 22. Pure-Opaque Handles, GumQuickSource, gum_quick_vm_post & Symmetry ── */

typedef struct {
    gint ticks;
    gint destroys;
    gboolean self_destroy_on_tick;
    gint destroy_at_tick;
    GumQuickVm *expected_vm;
} SourceTestState;

static void source_test_destroy(gpointer ud) {
    SourceTestState *st = ud;
    g_atomic_int_inc(&st->destroys);
}

static gboolean source_test_cb(GumQuickSource *source, JSContext *ctx, gpointer ud) {
    SourceTestState *st = ud;
    g_assert_true(gum_quick_source_get_vm(source) == st->expected_vm);
    g_assert_nonnull(ctx);
    st->ticks++;
    /* Verify we are inside an active GumQuickScope by evaluating JS. */
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__srcTicks", JS_NewInt32(ctx, st->ticks));
    JS_FreeValue(ctx, g);
    if (st->self_destroy_on_tick && st->ticks >= st->destroy_at_tick) {
        gum_quick_source_destroy(source);
        return G_SOURCE_REMOVE;
    }
    if (st->ticks >= st->destroy_at_tick)
        return G_SOURCE_REMOVE;
    return G_SOURCE_CONTINUE;
}

typedef struct {
    gint ran;
    gint destroys;
    gint expected_val;
    GumQuickVm *expected_vm;
} PostTestState;

static void post_test_cb(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    PostTestState *st = ud;
    g_assert_true(vm == st->expected_vm);
    g_assert_nonnull(ctx);
    g_atomic_int_inc(&st->ran);
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__postVal", JS_NewInt32(ctx, st->expected_val));
    JS_FreeValue(ctx, g);
}

static void post_test_destroy(gpointer ud) {
    PostTestState *st = ud;
    g_atomic_int_inc(&st->destroys);
}

static gpointer post_from_bg_thread(gpointer ud) {
    PostTestState *st = ud;
    g_usleep(10000);
    g_assert_true(gum_quick_vm_post(st->expected_vm, post_test_cb, st, post_test_destroy));
    return NULL;
}

typedef struct {
    gint val;
    gint *destroyed_counter;
} OpaqueBox;

static void opaque_box_free(gpointer ptr) {
    OpaqueBox *box = ptr;
    if (box->destroyed_counter != NULL)
        g_atomic_int_inc(box->destroyed_counter);
    g_free(box);
}

static const GumQuickClassDef k_opaque_box_cls;

static JSValue opaque_box_ctor(GumQuickCall *call, gpointer ud) {
    gint *counter = ud;
    gint v = 0;
    if (!gum_quick_call_parse_args(call, "i", &v))
        return JS_EXCEPTION;
    OpaqueBox *box = g_new0(OpaqueBox, 1);
    box->val = v;
    box->destroyed_counter = counter;
    return gum_quick_call_new_object(call, &k_opaque_box_cls, box);
}

static JSValue opaque_box_get(GumQuickCall *call, gpointer ud) {
    (void)ud;
    OpaqueBox *box = NULL;
    if (!gum_quick_call_unwrap_object(call, &k_opaque_box_cls, (gpointer *)&box))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, box->val);
}

static JSValue opaque_box_make_wrapped(GumQuickCall *call, gpointer ud) {
    gint *counter = ud;
    gint v = 0;
    if (!gum_quick_call_parse_args(call, "i", &v))
        return JS_EXCEPTION;
    OpaqueBox *box = g_new0(OpaqueBox, 1);
    box->val = v;
    box->destroyed_counter = counter;
    return gum_quick_object_wrap(call->vm, &k_opaque_box_cls, box);
}

static JSValue opaque_box_sum_two(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue a_val = JS_UNDEFINED, b_val = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "OO", &a_val, &b_val))
        return JS_EXCEPTION;
    OpaqueBox *a = NULL, *b = NULL;
    if (!gum_quick_object_unwrap(call->vm, a_val, &k_opaque_box_cls, (gpointer *)&a))
        return JS_EXCEPTION;
    if (!gum_quick_object_unwrap(call->vm, b_val, &k_opaque_box_cls, (gpointer *)&b))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, a->val + b->val);
}

static JSValue host_check_opt_guard_and_throws(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *mode = NULL;
    JSValue arg = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "s|v", &mode, &arg))
        return JS_EXCEPTION;
    if (strcmp(mode, "opt_bool") == 0) {
        gboolean out = FALSE;
        if (!gum_quick_call_opt_bool(call, arg, "flag", &out))
            return JS_EXCEPTION;
        return JS_NewBool(call->ctx, out);
    }
    if (strcmp(mode, "throw_plain") == 0)
        return gum_quick_throw(call->ctx, "plain-%d", 1);
    if (strcmp(mode, "throw_type") == 0)
        return gum_quick_throw_type(call->ctx, "type-%d", 2);
    if (strcmp(mode, "throw_range") == 0)
        return gum_quick_throw_range(call->ctx, "range-%d", 3);
    return JS_UNDEFINED;
}

static const GumQuickFuncDef k_opaque_box_methods[] = {
    GUM_QUICK_FUNC("get", opaque_box_get, 0),
    GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef k_opaque_box_cls = {
    .name = "OpaqueBox",
    .ctor = opaque_box_ctor,
    .ctor_length = 1,
    .opaque_destroy = opaque_box_free,
    .methods = k_opaque_box_methods,
};

typedef struct {
    GumQuickVm *last_log_vm;
    GumQuickVm *last_err_vm;
    gint log_count;
    gint err_count;
} VmIdentityLogState;

static void on_identity_log(GumQuickVm *vm, GumQuickLogLevel level,
                            const gchar *text, gpointer ud) {
    VmIdentityLogState *st = ud;
    (void)level; (void)text;
    st->last_log_vm = vm;
    st->log_count++;
}

static void on_identity_err(GumQuickVm *vm, const GumQuickErrorInfo *info,
                            gpointer ud) {
    VmIdentityLogState *st = ud;
    (void)info;
    st->last_err_vm = vm;
    st->err_count++;
}

static void inc_destroy_counter(gpointer ud) {
    g_atomic_int_inc((gint *)ud);
}

typedef struct {
    gint started;
    gint work_done;
    gint destroyed;
} AutoptrDrainState;

static void autoptr_drain_destroy(gpointer data) {
    AutoptrDrainState *st = data;
    g_atomic_int_inc(&st->destroyed);
}

static gboolean autoptr_drain_work(gpointer handle, gpointer task_data,
                                   GCancellable *cancellable, GError **error) {
    AutoptrDrainState *st = task_data;
    (void)handle; (void)cancellable; (void)error;
    g_atomic_int_set(&st->started, 1);
    g_usleep(20000);
    g_atomic_int_set(&st->work_done, 1);
    return TRUE;
}

static JSValue autoptr_drain_finish(GumQuickPromise *promise, JSContext *ctx,
                                    gpointer handle, gpointer task_data) {
    (void)promise; (void)ctx; (void)handle; (void)task_data;
    return JS_TRUE;
}

static JSValue host_autoptr_drain_start(GumQuickCall *call, gpointer ud) {
    return gum_quick_call_run_in_thread(call, NULL, ud, autoptr_drain_destroy,
                                        autoptr_drain_work, autoptr_drain_finish);
}

static void test_pure_opaque_handles_loop_source_and_post(void) {
    GError *err = NULL;

    /* 1. g_autoptr(GumQuickVm) auto-close with in-flight DRAIN_ON_FLUSH GTask
     * (verifies zero-window GumQuickVmAnchor keeps anchor->vm alive during drain). */
    {
        AutoptrDrainState st = { 0 };
        {
            g_autoptr(GumQuickVm) vm = new_private_vm(&err);
            g_assert_no_error(err);
            gum_quick_vm_register_func(vm, "startDrainWork",
                                       host_autoptr_drain_start, 0, &st, NULL);
            g_assert_true(gum_quick_vm_exec(vm, "startDrainWork().catch(() => {});",
                                            "autoptr_drain.js", &err));
            g_assert_no_error(err);
            /* Ensure worker thread has entered work_fn before tearing down VM. */
            while (!g_atomic_int_get(&st.started))
                g_usleep(1000);
            /* Deliberately omit gum_quick_vm_close(vm): g_autoptr unref must drain cleanly! */
        }
        g_assert_cmpint(g_atomic_int_get(&st.work_done), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&st.destroyed), ==, 1);
    }

    /* 2. NULL-safe unref/leave for all opaque handles */
    gum_quick_vm_unref(NULL);
    gum_quick_scope_leave(NULL);
    gum_quick_source_unref(NULL);
    gum_quick_source_destroy(NULL);
    gum_quick_callback_unref(NULL);
    gum_quick_resource_unref(NULL);
    gum_quick_promise_unref(NULL);

    /* 3. GumQuickSource: recurring, fire-and-forget g_autoptr, set_keep_alive,
     * mid-callback self-destroy, GCancellable cancel, and VM flush cleanup. */
    {
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);

        /* 3a. Fire-and-forget g_autoptr recurring timer (keeps VM alive until 3rd tick) */
        SourceTestState st1 = { .destroy_at_tick = 3, .expected_vm = vm };
        {
            g_autoptr(GumQuickSource) src = gum_quick_source_attach(
                vm, g_timeout_source_new(5), NULL, source_test_cb, &st1,
                source_test_destroy);
            g_assert_nonnull(src);
            g_assert_true(gum_quick_source_get_vm(src) == vm);
            g_assert_true(gum_quick_vm_has_pending_activity(vm));
        }
        /* Still alive after caller dropped its ref (GClosure holds ref) */
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(st1.ticks, ==, 3);
        g_assert_cmpint(g_atomic_int_get(&st1.destroys), ==, 1);
        g_assert_false(gum_quick_vm_has_pending_activity(vm));

        GVariant *tv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__srcTicks", &tv, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(tv), ==, 3);
        g_variant_unref(tv);

        /* 3b. Mid-callback self-destroy (user_data must NOT UAF during callback) */
        SourceTestState st2 = {
            .self_destroy_on_tick = TRUE,
            .destroy_at_tick = 2,
            .expected_vm = vm,
        };
        {
            g_autoptr(GumQuickSource) src = gum_quick_source_attach(
                vm, g_timeout_source_new(5), NULL, source_test_cb, &st2,
                source_test_destroy);
            g_assert_nonnull(src);
        }
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(st2.ticks, ==, 2);
        g_assert_cmpint(g_atomic_int_get(&st2.destroys), ==, 1);

        /* 3c. GCancellable cancel + set_keep_alive(FALSE) */
        SourceTestState st3 = { .destroy_at_tick = 99, .expected_vm = vm };
        g_autoptr(GCancellable) c = g_cancellable_new();
        {
            g_autoptr(GumQuickSource) src = gum_quick_source_attach(
                vm, g_timeout_source_new(5000), c, source_test_cb, &st3,
                source_test_destroy);
            g_assert_nonnull(src);
            g_assert_true(gum_quick_vm_has_pending_activity(vm));
            gum_quick_source_set_keep_alive(src, FALSE);
            g_assert_false(gum_quick_vm_has_pending_activity(vm));
            g_cancellable_cancel(c);
            gum_quick_vm_run(vm, TRUE);
            g_assert_cmpint(st3.ticks, ==, 0);
            g_assert_cmpint(g_atomic_int_get(&st3.destroys), ==, 1);
            /* After GClosure finalized, get_vm() returns NULL (never dangling) */
            g_assert_null(gum_quick_source_get_vm(src));
        }

        /* 3d. Active GumQuickSource auto-destroyed on VM close/flush */
        SourceTestState st4 = { .destroy_at_tick = 99, .expected_vm = vm };
        {
            g_autoptr(GumQuickSource) src = gum_quick_source_attach(
                vm, g_timeout_source_new(60000), NULL, source_test_cb, &st4,
                source_test_destroy);
            g_assert_nonnull(src);
        }
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_close(vm);
        g_assert_cmpint(st4.ticks, ==, 0);
        g_assert_cmpint(g_atomic_int_get(&st4.destroys), ==, 1);
    }

    /* 4. gum_quick_vm_post(): cross-thread post, exit_when_idle wait, post-close destroy */
    {
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);

        /* 4a. Same-thread post keeps exit_when_idle alive until dispatched */
        PostTestState p1 = { .expected_val = 123, .expected_vm = vm };
        g_assert_true(gum_quick_vm_post(vm, post_test_cb, &p1, post_test_destroy));
        g_assert_true(gum_quick_vm_has_pending_activity(vm));
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(g_atomic_int_get(&p1.ran), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&p1.destroys), ==, 1);
        GVariant *pv = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "__postVal", &pv, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(pv), ==, 123);
        g_variant_unref(pv);

        /* 4b. Cross-thread post while VM runs */
        PostTestState p2 = { .expected_val = 456, .expected_vm = vm };
        g_assert_true(gum_quick_vm_exec(vm, "setTimeout(() => {}, 40);", "keep.js", &err));
        GThread *bg = g_thread_new("vm-post-bg", post_from_bg_thread, &p2);
        gum_quick_vm_run(vm, TRUE);
        g_thread_join(bg);
        g_assert_cmpint(g_atomic_int_get(&p2.ran), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&p2.destroys), ==, 1);
        g_assert_true(gum_quick_vm_get_global(vm, "__postVal", &pv, &err));
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(pv), ==, 456);
        g_variant_unref(pv);

        /* 4c. Pending unpumped post destroyed cleanly on close + post after close returns FALSE */
        PostTestState p3 = { .expected_val = 789, .expected_vm = vm };
        g_assert_true(gum_quick_vm_post(vm, post_test_cb, &p3, post_test_destroy));
        gum_quick_vm_close(vm);
        g_assert_cmpint(g_atomic_int_get(&p3.destroys), ==, 1);

        PostTestState p4 = { .expected_val = 999, .expected_vm = vm };
        g_assert_false(gum_quick_vm_post(vm, post_test_cb, &p4, post_test_destroy));
        g_assert_cmpint(g_atomic_int_get(&p4.ran), ==, 0);
        g_assert_cmpint(g_atomic_int_get(&p4.destroys), ==, 1);
    }

    /* 5. opaque_destroy, new/wrap/unwrap_object, register_class(destroy), opt guard, throw* */
    {
        gint box_destroys = 0;
        gint reg_destroys = 0;
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);

        {
            g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
            JSContext *ctx = gum_quick_scope_get_js_context(scope);
            g_assert_nonnull(ctx);
            JSValue g = JS_GetGlobalObject(ctx);
            g_assert_true(gum_quick_vm_register_class(vm, &k_opaque_box_cls, g,
                                                      &box_destroys, NULL));
            /* Duplicate registration still honors destroy(user_data) */
            g_assert_true(gum_quick_vm_register_class(vm, &k_opaque_box_cls, JS_UNDEFINED,
                                                      &reg_destroys, inc_destroy_counter));
            g_assert_cmpint(g_atomic_int_get(&reg_destroys), ==, 1);
            JS_FreeValue(ctx, g);
        }

        const GumQuickFuncDef helpers[] = {
            GUM_QUICK_FUNC("wrapBox",  opaque_box_make_wrapped,       1),
            GUM_QUICK_FUNC("sumBoxes", opaque_box_sum_two,            2),
            GUM_QUICK_FUNC("checkApi", host_check_opt_guard_and_throws, 1),
            GUM_QUICK_FUNC_END,
        };
        gum_quick_vm_register_module(vm, "Sym", helpers, &box_destroys, NULL);

        g_assert_true(gum_quick_vm_exec(vm,
            "const b1 = new OpaqueBox(17);\n"
            "const b2 = Sym.wrapBox(25);\n"
            "if (b1.get() !== 17 || b2.get() !== 25) throw new Error('box get');\n"
            "if (Sym.sumBoxes(b1, b2) !== 42) throw new Error('object_unwrap arg');\n"
            "let badObj = false;\n"
            "try { Sym.sumBoxes(b1, {}); } catch (e) { badObj = e instanceof TypeError; }\n"
            "if (!badObj) throw new Error('expected TypeError on wrong class');\n"
            "if (Sym.checkApi('opt_bool', undefined) !== false) throw new Error('opt undef');\n"
            "if (Sym.checkApi('opt_bool', null) !== false) throw new Error('opt null');\n"
            "if (Sym.checkApi('opt_bool', { flag: true }) !== true) throw new Error('opt true');\n"
            "let nonObjErr = null;\n"
            "try { Sym.checkApi('opt_bool', 123); } catch (e) { nonObjErr = e; }\n"
            "if (!(nonObjErr instanceof TypeError)) throw new Error('opt non-object must throw TypeError');\n"
            "let e1 = null, e2 = null, e3 = null;\n"
            "try { Sym.checkApi('throw_plain'); } catch (e) { e1 = e; }\n"
            "try { Sym.checkApi('throw_type'); } catch (e) { e2 = e; }\n"
            "try { Sym.checkApi('throw_range'); } catch (e) { e3 = e; }\n"
            "if (!(e1 instanceof Error) || e1.message !== 'plain-1') throw new Error('throw_plain');\n"
            "if (!(e2 instanceof TypeError) || e2.message !== 'type-2') throw new Error('throw_type');\n"
            "if (!(e3 instanceof RangeError) || e3.message !== 'range-3') throw new Error('throw_range');\n",
            "sym_opaque_test.js", &err));
        g_assert_no_error(err);

        gum_quick_vm_close(vm);
        /* Both b1 and b2 freed via shared O(1) opaque_destroy finalizer */
        g_assert_cmpint(g_atomic_int_get(&box_destroys), ==, 2);
    }

    /* 6. LogHandler & ErrorHandler receive exact originating GumQuickVm * */
    {
        VmIdentityLogState id_st = { 0 };
        g_autoptr(GumQuickVm) vm1 = new_private_vm(&err);
        g_autoptr(GumQuickVm) vm2 = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_log_handler(vm1, on_identity_log, &id_st, NULL);
        gum_quick_vm_set_log_handler(vm2, on_identity_log, &id_st, NULL);
        gum_quick_vm_set_error_handler(vm1, on_identity_err, &id_st, NULL);
        gum_quick_vm_set_error_handler(vm2, on_identity_err, &id_st, NULL);

        g_assert_true(gum_quick_vm_exec(vm1, "console.log('hi1');", "id1.js", &err));
        g_assert_true(id_st.last_log_vm == vm1);
        g_assert_true(gum_quick_vm_exec(vm2, "console.log('hi2');", "id2.js", &err));
        g_assert_true(id_st.last_log_vm == vm2);
        g_assert_cmpint(id_st.log_count, ==, 2);

        g_assert_true(gum_quick_vm_exec(vm1, "Promise.reject(new Error('err1'));", "e1.js", &err));
        g_assert_true(id_st.last_err_vm == vm1);
        g_assert_true(gum_quick_vm_exec(vm2, "Promise.reject(new Error('err2'));", "e2.js", &err));
        g_assert_true(id_st.last_err_vm == vm2);
        g_assert_cmpint(id_st.err_count, ==, 2);
    }
}

/* ── 23. Unified ABI Ownership Contract & Auto-Lifecycle Regressions ─────── */

typedef struct {
    gint ticks;
    gint destroys;
} VmWatchTestState;

static gboolean vm_watch_test_cb(GumQuickSource *src, JSContext *ctx, gpointer ud) {
    VmWatchTestState *st = ud;
    (void)src; (void)ctx;
    st->ticks++;
    return (st->ticks < 2) ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void vm_watch_test_destroy(gpointer ud) {
    VmWatchTestState *st = ud;
    g_atomic_int_inc(&st->destroys);
}

static JSValue host_discard_orphan_promise(GumQuickCall *call, gpointer ud) {
    (void)ud;
    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    g_assert_nonnull(p);
    /* Simulate local failure after new_promise before returning js_p to JS. */
    gum_quick_promise_discard(p, js_p);
    return gum_quick_call_throw(call, "discarded before return");
}

static JSValue host_test_js_val_raii(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gboolean fail_early = FALSE;
    if (!gum_quick_call_parse_args(call, "|t", &fail_early))
        return JS_EXCEPTION;

    g_auto(GumQuickJsVal) empty = GUM_QUICK_JS_VAL_INIT;
    (void)empty;

    g_auto(GumQuickJsVal) arr = gum_quick_js_val_new(call->ctx, JS_NewArray(call->ctx));
    g_auto(GumQuickJsVal) tmp = GUM_QUICK_JS_VAL_INIT;
    if (JS_IsException(arr.val))
        return JS_EXCEPTION;

    for (uint32_t i = 0; i < 4; i++) {
        g_autofree gchar *s = g_strdup_printf("item-%u", i);
        gum_quick_js_val_reset(&tmp, call->ctx, JS_NewString(call->ctx, s));
        if (JS_IsException(tmp.val))
            return JS_EXCEPTION;
        if (fail_early && i == 2)
            return gum_quick_call_throw(call, "raii early abort");
        if (JS_SetPropertyUint32(call->ctx, arr.val, i, gum_quick_js_val_steal(&tmp)) < 0)
            return JS_EXCEPTION;
    }

    return gum_quick_js_val_steal(&arr);
}

static JSValue host_test_call_opts(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValueConst opts = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "|v", &opts))
        return JS_EXCEPTION;

    gboolean flag = TRUE;
    gint i_val = -7;
    guint u_val = 9;
    gint64 i64_val = 1234567890123LL;
    gboolean has_i64 = FALSE;
    const gchar *label = "default-label";
    GBytes *payload = NULL;
    JSValueConst fn = JS_UNDEFINED;

    if (!gum_quick_call_opt_bool(call, opts, "flag", &flag) ||
        !gum_quick_call_opt_int(call, opts, "i", &i_val, NULL) ||
        !gum_quick_call_opt_uint(call, opts, "u", &u_val, NULL) ||
        !gum_quick_call_opt_int64(call, opts, "i64", &i64_val, &has_i64) ||
        !gum_quick_call_opt_string(call, opts, "label", &label) ||
        !gum_quick_call_opt_bytes(call, opts, "payload", &payload) ||
        !gum_quick_call_opt_func(call, opts, "fn", &fn))
        return JS_EXCEPTION;

    gint fn_out = 0;
    if (JS_IsFunction(call->ctx, fn)) {
        g_auto(GumQuickJsVal) r = gum_quick_js_val_new(
            call->ctx, JS_Call(call->ctx, fn, JS_UNDEFINED, 0, NULL));
        if (JS_IsException(r.val))
            return JS_EXCEPTION;
        JS_ToInt32(call->ctx, &fn_out, r.val);
    }

    gsize payload_len = (payload != NULL) ? g_bytes_get_size(payload) : 0;
    g_auto(GVariantDict) d = G_VARIANT_DICT_INIT(NULL);
    g_variant_dict_insert(&d, "flag", "b", flag);
    g_variant_dict_insert(&d, "i", "i", i_val);
    g_variant_dict_insert(&d, "u", "u", u_val);
    g_variant_dict_insert(&d, "i64", "x", i64_val);
    g_variant_dict_insert(&d, "hasI64", "b", has_i64);
    g_variant_dict_insert(&d, "label", "s", label);
    g_variant_dict_insert(&d, "payloadLen", "u", (guint32)payload_len);
    g_variant_dict_insert(&d, "fnOut", "i", fn_out);
    /* Direct floating ref into gum_quick_variant_to_js() (sinks & frees). */
    return gum_quick_variant_to_js(call->ctx, g_variant_dict_end(&d));
}

static gpointer resolve_va_and_take_bytes_worker(gpointer ud) {
    g_autoptr(GumQuickPromise) p = ud;
    g_usleep(5000);
    gchar *buf = g_strdup("TAKE_BYTES_OK");
    gum_quick_promise_resolve_take_bytes(p, g_bytes_new_take(buf, strlen(buf)));
    return NULL;
}

static gpointer reject_take_error_worker(gpointer ud) {
    g_autoptr(GumQuickPromise) p = ud;
    g_usleep(5000);
    GError *err = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "take-err-bg");
    gum_quick_promise_reject_take_error(p, &err);
    g_assert_null(err);
    return NULL;
}

static JSValue host_resolve_va_sync(GumQuickCall *call, gpointer ud) {
    (void)ud;
    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return js_p;
    gum_quick_promise_resolve_va(p, "(si)", "va-ok", 77);
    return js_p;
}

static JSValue host_resolve_take_bytes_bg(GumQuickCall *call, gpointer ud) {
    GPtrArray *threads = ud;
    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return js_p;
    g_ptr_array_add(threads,
        g_thread_new("take-bytes-bg", resolve_va_and_take_bytes_worker,
                     g_steal_pointer(&p)));
    return js_p;
}

static JSValue host_reject_take_error_bg(GumQuickCall *call, gpointer ud) {
    GPtrArray *threads = ud;
    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return js_p;
    g_ptr_array_add(threads,
        g_thread_new("reject-take-bg", reject_take_error_worker,
                     g_steal_pointer(&p)));
    return js_p;
}

static gboolean fail_tx_binding_init(GumQuickVm *vm, JSContext *ctx,
                                     JSValueConst global_obj, gpointer ud,
                                     GError **error) {
    (void)vm; (void)ctx; (void)global_obj; (void)ud;
    g_set_error_literal(error, GUM_ERROR, GUM_ERROR_FAILED, "tx init failed");
    return FALSE;
}

static void fail_tx_binding_finalize(gpointer ud) {
    g_atomic_int_inc((gint *)ud);
}

static const GumQuickBindingDef k_fail_tx_binding = {
    .name = "FailTx",
    .init = fail_tx_binding_init,
    .finalize = fail_tx_binding_finalize,
};

static JSValue host_set_cb_own(GumQuickCall *call, gpointer ud) {
    GumQuickCallback **slot = ud;
    JSValueConst fn = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "F", &fn))
        return JS_EXCEPTION;
    g_clear_pointer(slot, gum_quick_callback_unref);
    *slot = gum_quick_call_dup_callback(call, fn);
    return JS_UNDEFINED;
}

typedef struct {
    gboolean done;
    gboolean had_result;
    gchar *err_msg;
    GMainLoop *loop;
} GetterAsyncBox;

static void on_getter_async_ready(GVariant *result, const GError *error, gpointer ud) {
    GetterAsyncBox *box = ud;
    box->done = TRUE;
    box->had_result = (result != NULL);
    box->err_msg = (error != NULL) ? g_strdup(error->message) : NULL;
    g_main_loop_quit(box->loop);
}

static gboolean watch_precancel_cb(GumQuickPromise *p, JSContext *ctx, gpointer ud) {
    (void)p; (void)ctx; (void)ud;
    return G_SOURCE_REMOVE;
}

static void watch_precancel_destroy(gpointer ud) {
    g_atomic_int_inc((gint *)ud);
}

static JSValue host_watch_precancel_and_settled(GumQuickCall *call, gpointer ud) {
    gint *destroy_count = ud;
    gboolean pre_settle = FALSE;
    if (!gum_quick_call_parse_args(call, "t", &pre_settle))
        return JS_EXCEPTION;

    g_autoptr(GumQuickPromise) p = NULL;
    JSValue js_p = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return js_p;

    if (pre_settle)
        gum_quick_promise_resolve_va(p, "i", 99);
    else
        g_cancellable_cancel(gum_quick_promise_get_cancellable(p));

    gum_quick_promise_watch_source(p, g_timeout_source_new(60000),
                                   watch_precancel_cb, destroy_count,
                                   watch_precancel_destroy);
    return js_p;
}

static void test_unified_ownership_and_auto_lifecycle(void) {
    GError *err = NULL;

    /* 1. gum_quick_vm_watch_source() fire-and-forget + closed VM returns FALSE */
    {
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);

        VmWatchTestState st1 = { 0 };
        g_assert_true(gum_quick_vm_watch_source(vm, g_timeout_source_new(5),
            NULL, vm_watch_test_cb, &st1, vm_watch_test_destroy));
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(st1.ticks, ==, 2);
        g_assert_cmpint(g_atomic_int_get(&st1.destroys), ==, 1);

        /* Active watch_source destroyed on close; watch_source after close returns FALSE + destroys */
        VmWatchTestState st2 = { 0 };
        g_assert_true(gum_quick_vm_watch_source(vm, g_timeout_source_new(60000),
            NULL, vm_watch_test_cb, &st2, vm_watch_test_destroy));
        gum_quick_vm_close(vm);
        g_assert_cmpint(g_atomic_int_get(&st2.destroys), ==, 1);

        VmWatchTestState st3 = { 0 };
        g_assert_false(gum_quick_vm_watch_source(vm, g_timeout_source_new(5),
            NULL, vm_watch_test_cb, &st3, vm_watch_test_destroy));
        g_assert_cmpint(g_atomic_int_get(&st3.destroys), ==, 1);

        /* gum_quick_scope_get_js_context(NULL) & closed VM scope_enter -> NULL */
        g_assert_null(gum_quick_scope_get_js_context(NULL));
        g_autoptr(GumQuickScope) closed_scope = gum_quick_scope_enter(vm);
        g_assert_null(gum_quick_scope_get_js_context(closed_scope));
    }

    /* 2. Orphan Promise discard: NO unhandledRejection & clean shutdown (0 leaks) */
    {
        CaptureState cap = { 0 };
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_error_handler(vm, on_capture_error, &cap, NULL);
        gum_quick_vm_register_func(vm, "discardOrphan",
                                   host_discard_orphan_promise, 0, NULL, NULL);

        g_assert_true(gum_quick_vm_exec(vm,
            "let caught = '';\n"
            "try { discardOrphan(); } catch (e) { caught = e.message; }\n"
            "if (caught !== 'discarded before return') throw new Error('unexpected: ' + caught);\n",
            "discard_test.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);
        g_assert_cmpint(cap.error_count, ==, 0);
        capture_reset(&cap);
    }

    /* 3. Undefined / null / non-serializable arrow return + GumQuickJsVal + call_opt_* + settle */
    {
        gint tx_finalizes = 0;
        g_autoptr(GumQuickCallback) native_ret_cb = NULL;
        GPtrArray *threads = g_ptr_array_new();
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);

        /* Transactional register_binding: init() FALSE must NOT invoke finalize() */
        g_assert_false(gum_quick_vm_register_binding(vm, &k_fail_tx_binding,
                                                     &tx_finalizes, &err));
        g_assert_nonnull(err);
        g_clear_error(&err);
        g_assert_cmpint(g_atomic_int_get(&tx_finalizes), ==, 0);

        const GumQuickFuncDef fns[] = {
            GUM_QUICK_FUNC("jsValRaii",           host_test_js_val_raii,      0),
            GUM_QUICK_FUNC("testCallOpts",        host_test_call_opts,        0),
            GUM_QUICK_FUNC("resolveVaSync",       host_resolve_va_sync,       0),
            GUM_QUICK_FUNC("resolveTakeBytesBg",  host_resolve_take_bytes_bg, 0),
            GUM_QUICK_FUNC("rejectTakeErrorBg",   host_reject_take_error_bg,  0),
            GUM_QUICK_FUNC("setCb",               host_set_cb_own,            1),
            GUM_QUICK_FUNC_END,
        };
        gum_quick_vm_register_module(vm, "Own", fns, threads, NULL);
        gum_quick_vm_register_func(vm, "setNativeRetCb", host_set_cb_own, 1,
                                   &native_ret_cb, NULL);

        /* JS_UNDEFINED / JS_NULL across eval, get_global, vm_call, callback_call */
        {
            g_autoptr(GVariant) v = NULL;
            g_assert_true(gum_quick_vm_eval(vm, "undefined", "u1.js", &v, &err));
            g_assert_no_error(err);
            g_assert_null(v);

            g_assert_true(gum_quick_vm_eval(vm, "null", "n1.js", &v, &err));
            g_assert_no_error(err);
            g_assert_null(v);

            g_assert_true(gum_quick_vm_get_global(vm, "nonExistentGlobal", &v, &err));
            g_assert_no_error(err);
            g_assert_null(v);
        }

        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.retNull = () => null;\n"
            "globalThis.retPromise = () => Promise.resolve(1);\n"
            "globalThis.cbHits = 0;\n"
            "setNativeRetCb(() => { globalThis.cbHits++; return Promise.resolve(42); });\n",
            "undef_and_arrow.js", &err));
        g_assert_no_error(err);

        {
            g_autoptr(GVariant) v = NULL;
            g_assert_true(gum_quick_vm_call(vm, "retNull", NULL, &v, &err));
            g_assert_no_error(err);
            g_assert_null(v);

            /* Arrow returning non-serializable Promise: NULL out_result skips js_to_variant! */
            g_assert_true(gum_quick_vm_call(vm, "retPromise", NULL, NULL, &err));
            g_assert_no_error(err);

            g_assert_true(gum_quick_callback_call(native_ret_cb, NULL, NULL, &err));
            g_assert_no_error(err);

            /* Same callback WITH out_result != NULL must fail cleanly with GError */
            g_assert_false(gum_quick_callback_call(native_ret_cb, NULL, &v, &err));
            g_assert_null(v);
            g_assert_nonnull(err);
            g_clear_error(&err);

            g_assert_true(gum_quick_vm_get_global(vm, "cbHits", &v, &err));
            g_assert_no_error(err);
            g_assert_cmpint(g_variant_get_int32(v), ==, 2);
        }

        /* GumQuickJsVal RAII + call_opt_* defaults/getter closure + resolve_va / take_bytes / reject_take_error */
        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.ownOk = false;\n"
            "(async () => {\n"
            "  const items = Own.jsValRaii(false);\n"
            "  if (items.join(',') !== 'item-0,item-1,item-2,item-3') throw new Error('raii items');\n"
            "  let earlyMsg = '';\n"
            "  try { Own.jsValRaii(true); } catch (e) { earlyMsg = e.message; }\n"
            "  if (earlyMsg !== 'raii early abort') throw new Error('raii early');\n"
            "  const defOpts = Own.testCallOpts({ flag: undefined, label: null });\n"
            "  if (defOpts.flag !== true || defOpts.i !== -7 || defOpts.u !== 9 ||\n"
            "      defOpts.i64 !== 1234567890123 || defOpts.hasI64 !== false ||\n"
            "      defOpts.label !== 'default-label' || defOpts.payloadLen !== 0 || defOpts.fnOut !== 0)\n"
            "    throw new Error('default opts mismatch: ' + JSON.stringify(defOpts));\n"
            "  const customOpts = Own.testCallOpts({\n"
            "    flag: false, i: 42, u: 100, i64: 9007199254740993n, label: 'custom',\n"
            "    payload: new Uint8Array([1, 2, 3, 4, 5]),\n"
            "    get fn() { return () => 321; },\n"
            "  });\n"
            "  if (customOpts.flag !== false || customOpts.i !== 42 || customOpts.u !== 100 ||\n"
            "      customOpts.i64 !== 9007199254740993n || customOpts.hasI64 !== true ||\n"
            "      customOpts.label !== 'custom' || customOpts.payloadLen !== 5 || customOpts.fnOut !== 321)\n"
            "    throw new Error('custom opts mismatch');\n"
            "  const va = await Own.resolveVaSync();\n"
            "  if (va[0] !== 'va-ok' || va[1] !== 77) throw new Error('resolve_va');\n"
            "  const tb = new TextDecoder().decode(await Own.resolveTakeBytesBg());\n"
            "  if (tb !== 'TAKE_BYTES_OK') throw new Error('resolve_take_bytes: ' + tb);\n"
            "  let bgErr = '';\n"
            "  try { await Own.rejectTakeErrorBg(); } catch (e) { bgErr = `${e.code}|${e.message}`; }\n"
            "  if (bgErr !== 'ETIMEDOUT|take-err-bg') throw new Error('reject_take_error: ' + bgErr);\n"
            "  globalThis.ownOk = true;\n"
            "})();\n",
            "own_suite.js", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm, TRUE);

        for (guint i = 0; i < threads->len; i++)
            g_thread_join(g_ptr_array_index(threads, i));
        g_ptr_array_free(threads, TRUE);

        g_autoptr(GVariant) ok = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "ownOk", &ok, &err));
        g_assert_no_error(err);
        g_assert_true(g_variant_get_boolean(ok));

        /* Strong GVariant borrowed by gum_quick_variant_to_js() stays valid (not freed) */
        {
            g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm);
            JSContext *ctx = gum_quick_scope_get_js_context(scope);
            g_assert_nonnull(ctx);
            g_autoptr(GVariant) strong = g_variant_ref_sink(g_variant_new_string("strong-keep"));
            g_auto(GumQuickJsVal) jv = gum_quick_js_val_new(ctx, gum_quick_variant_to_js(ctx, strong));
            g_assert_true(JS_IsString(jv.val));
            g_assert_cmpstr(g_variant_get_string(strong, NULL), ==, "strong-keep");
            /* Direct gum_quick_js_to_variant() gboolean contract */
            g_autoptr(GVariant) round = NULL;
            g_assert_true(gum_quick_js_to_variant(ctx, jv.val, &round, &err));
            g_assert_no_error(err);
            g_assert_cmpstr(g_variant_get_string(round, NULL), ==, "strong-keep");
        }
    }

    /* 4. Carbon Round 3 regressions: throwing getter (sync/async), uncatchable exit in getter,
     *    and pre-cancelled / already-settled gum_quick_promise_watch_source */
    {
        CaptureState cap = { 0 };
        gint watch_destroys = 0;
        GMainContext *ctx = g_main_context_new();
        g_autoptr(GumQuickVm) vm = gum_quick_vm_new(ctx, &err);
        g_assert_no_error(err);
        gum_quick_vm_set_error_handler(vm, on_capture_error, &cap, NULL);
        gum_quick_vm_register_func(vm, "watchEdge", host_watch_precancel_and_settled,
                                   1, &watch_destroys, NULL);

        /* Sync throwing getter -> FALSE, v == NULL, err has message, 0 unhandled errors */
        {
            g_autoptr(GVariant) v = NULL;
            g_assert_false(gum_quick_vm_eval(vm,
                "({ get bad() { throw new TypeError('getter-boom'); } })",
                "g.js", &v, &err));
            g_assert_null(v);
            g_assert_nonnull(err);
            g_assert_nonnull(strstr(err->message, "getter-boom"));
            g_clear_error(&err);
            g_assert_cmpint(cap.error_count, ==, 0);
        }

        /* Async resolving object with throwing getter -> callback gets error, 0 unhandled errors */
        {
            g_assert_true(gum_quick_vm_exec(vm,
                "globalThis.asyncBadGetter = async () => ({ get bad() { throw new TypeError('async-getter-boom'); } });\n",
                "ag.js", &err));
            g_assert_no_error(err);

            GMainLoop *loop = g_main_loop_new(ctx, FALSE);
            GetterAsyncBox box = { .loop = loop };
            g_main_context_push_thread_default(ctx);
            gum_quick_vm_call_async(vm, "asyncBadGetter", NULL,
                                    on_getter_async_ready, &box, NULL);
            g_main_loop_run(loop);
            g_main_context_pop_thread_default(ctx);
            g_main_loop_unref(loop);

            g_assert_true(box.done);
            g_assert_false(box.had_result);
            g_assert_nonnull(box.err_msg);
            g_assert_nonnull(strstr(box.err_msg, "async-getter-boom"));
            g_free(box.err_msg);
            g_assert_cmpint(cap.error_count, ==, 0);
        }

        /* Pre-cancelled and already-settled promise passed to watch_source: 0 leaks, destroy runs */
        {
            g_assert_true(gum_quick_vm_exec(vm,
                "globalThis.watchEdgeOk = false;\n"
                "(async () => {\n"
                "  let cancelled = false;\n"
                "  try { await watchEdge(false); } catch (e) { cancelled = (e.code === 'ECANCELED'); }\n"
                "  const val = await watchEdge(true);\n"
                "  if (!cancelled || val !== 99) throw new Error(`edge fail: ${cancelled}/${val}`);\n"
                "  globalThis.watchEdgeOk = true;\n"
                "})();\n",
                "watch_edge.js", &err));
            g_assert_no_error(err);
            gum_quick_vm_run(vm, TRUE);
            g_assert_cmpint(g_atomic_int_get(&watch_destroys), ==, 2);

            g_autoptr(GVariant) ok = NULL;
            g_assert_true(gum_quick_vm_get_global(vm, "watchEdgeOk", &ok, &err));
            g_assert_no_error(err);
            g_assert_true(g_variant_get_boolean(ok));
            g_assert_cmpint(cap.error_count, ==, 0);
        }

        gum_quick_vm_close(vm);
        g_main_context_unref(ctx);
        capture_reset(&cap);
    }

    /* 5. Uncatchable Process.exit() inside nested getter in Variant.from() cannot be swallowed */
    {
        CaptureState cap = { 0 };
        g_autoptr(GumQuickVm) vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_error_handler(vm, on_capture_error, &cap, NULL);

        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.swallowed = false;\n"
            "try {\n"
            "  Variant.from({ a: { get boom() { Process.exit(9); } } });\n"
            "} catch (e) {\n"
            "  globalThis.swallowed = true;\n"
            "}\n",
            "exit_getter.js", &err));
        g_assert_no_error(err);

        gboolean exited = FALSE;
        g_assert_cmpint(gum_quick_vm_get_exit_code(vm, &exited), ==, 9);
        g_assert_true(exited);
        g_assert_cmpint(cap.error_count, ==, 0);
        capture_reset(&cap);
    }
}

int main(void) {
    test_explicit_constructors_and_dual_loops();
    test_eval_dofile_bytecode_and_globals();
    test_unified_host_modules_and_args_parse();
    test_async_host_promises();
    test_callbacks_and_c_to_js_calls();
    test_multi_vm_class_isolation();
    test_raw_quickjs_scope_and_logs();
    test_interrupt_and_terminate();
    test_hotplug_50x_and_midflight_cancel();
    test_errors_rejections_and_recovery();
    test_multithread_parallel_vms_and_cross_thread_dispatch();
    test_thread_handoff_bind_current_thread();
    test_custom_four_phase_binding_and_native_class();
    test_host_safe_exit_and_script_args();
    test_hardening_regressions();
    test_resource_lifecycle_and_async_foundation();
    test_audit_p0_regressions();
    test_vm_options_ab_accounting_and_runtime_cache();
    test_micro_container_host_primitives();
    test_phase1_memory_service_and_errors();
    test_phase3_declarative_abi_and_gio_bridge();
    test_pure_opaque_handles_loop_source_and_post();
    test_unified_ownership_and_auto_lifecycle();
    printf("PASS [test_host_lifecycle] 23/23 unified GumQuickVm embedding, ownership contract, pure-opaque handles, loop source, post, resource, memory & GIO bridge suites\n");
    return 0;
}
