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
    g_assert_true(gum_quick_vm_get_context(vm) == w->ctx);
    g_assert_true(gum_quick_vm_is_owner_thread(vm));

    g_mutex_lock(&w->mutex);
    w->vm = vm;
    w->ready = TRUE;
    g_cond_signal(&w->cond);
    g_mutex_unlock(&w->mutex);

    gum_quick_vm_run(vm, FALSE);
    gum_quick_vm_close(vm);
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

static void on_capture_error(const GumQuickErrorInfo *info, gpointer ud) {
    CaptureState *st = ud;
    st->error_count++;
    g_free(st->last_msg);
    g_free(st->last_stack);
    g_free(st->last_file);
    st->last_msg = g_strdup(info->message ? info->message : "");
    st->last_stack = g_strdup(info->stack ? info->stack : "");
    st->last_file = g_strdup(info->file_name ? info->file_name : "");
    st->last_line = info->line_number;
}

static void on_capture_log(GumQuickLogLevel level, const gchar *text, gpointer ud) {
    CaptureState *st = ud;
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

static void on_dual_error(const GumQuickErrorInfo *info, gpointer ud) {
    DualLoopState *st = ud;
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
    g_assert_true(gum_quick_vm_get_context(priv_vm) != g_main_context_default());
    g_assert_true(gum_quick_vm_is_owner_thread(priv_vm));
    gum_quick_vm_close(priv_vm);

    /* 1b. gum_quick_vm_new(NULL) on main thread (GTK/Qt main loop) +
     *     gum_quick_vm_new(NULL) on worker with pushed thread-default (Qt QThread) */
    DualLoopState st = { 0 };
    st.ui_thread = g_thread_self();
    st.loop = g_main_loop_new(NULL, FALSE);

    GumQuickVm *ui_vm = gum_quick_vm_new(NULL, &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_context(ui_vm) == g_main_context_default());
    g_assert_true(gum_quick_vm_is_owner_thread(ui_vm));

    HostWorkerVm worker;
    host_worker_vm_start(&worker, "qt-like-worker");
    g_assert_true(gum_quick_vm_get_context(worker.vm) != g_main_context_default());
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
    host_worker_vm_stop(&worker);
    g_main_loop_unref(st.loop);

    /* 1c. Explicit GMainLoop context binding via g_main_loop_get_context() */
    GMainContext *custom_ctx = g_main_context_new();
    GMainLoop *custom_loop = g_main_loop_new(custom_ctx, FALSE);
    GumQuickVm *loop_vm = gum_quick_vm_new(g_main_loop_get_context(custom_loop), &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_get_context(loop_vm) == custom_ctx);
    g_assert_true(gum_quick_vm_exec(loop_vm,
        "globalThis.done = false; setTimeout(() => { globalThis.done = true; }, 10);",
        "loop.js", &err));
    gum_quick_vm_run(loop_vm, TRUE);
    GVariant *done = gum_quick_vm_get_global(loop_vm, "done", &err);
    g_assert_no_error(err);
    g_assert_true(g_variant_get_boolean(done));
    g_variant_unref(done);

    gum_quick_vm_close(loop_vm);
    g_main_loop_unref(custom_loop);
    g_main_context_unref(custom_ctx);
}

/* ── 2. eval / exec / dofile / compile / load_bytes / ESM / globals ──────── */

static void test_eval_dofile_bytecode_and_globals(void) {
    GError *err = NULL;
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    GVariant *v1 = gum_quick_vm_eval(vm, "21 * 2", "calc.js", &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(v1), ==, 42);
    g_variant_unref(v1);

    GVariant *v_undef = gum_quick_vm_eval(vm, "void 0", "u.js", &err);
    g_assert_no_error(err);
    g_assert_null(v_undef);

    GVariant *v_obj = gum_quick_vm_eval(vm, "({ name: 'gqjs', nums: [1, 2], opt: null })", "obj.js", &err);
    g_assert_no_error(err);
    g_assert_nonnull(v_obj);
    const gchar *name = NULL;
    g_assert_true(g_variant_lookup(v_obj, "name", "&s", &name));
    g_assert_cmpstr(name, ==, "gqjs");
    g_variant_unref(v_obj);

    g_assert_true(gum_quick_vm_set_global(vm, "App.config.fps", g_variant_new_int32(60), &err));
    g_assert_no_error(err);
    GVariant *fps = gum_quick_vm_get_global(vm, "App.config.fps", &err);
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
    GBytes *bc = gum_quick_vm_compile(vm, "globalThis.fromBc = 99; new Promise(() => {});", "bc.js", &err);
    g_assert_no_error(err);
    g_assert_nonnull(bc);
    g_assert_true(gum_quick_vm_load_bytes(vm, bc, &err));
    g_assert_no_error(err);
    GVariant *from_bc = gum_quick_vm_get_global(vm, "fromBc", &err);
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
    GVariant *ff = gum_quick_vm_get_global(vm, "fromFile", &err);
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
    GVariant *esm = gum_quick_vm_get_global(vm, "esmRan", &err);
    g_assert_cmpint(g_variant_get_int32(esm), ==, 5);
    g_variant_unref(esm);

    g_assert_false(gum_quick_vm_exec(vm, "export const x = 1; throw new Error('ESM_BOOM');", "bad.mjs", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err->message, "ESM_BOOM"));
    g_clear_error(&err);

    gum_quick_vm_close(vm);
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
    { "echoVar",     mod_echo_variant, 1 },
    { "greet",       mod_opt_greet,    1 },
    { "sumVariadic", mod_sum_variadic, 0 },
    { "fastScale",   mod_fast_scale,   1 },
    { NULL, NULL, 0 }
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
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    gum_quick_promise_resolve(p, g_variant_new_int32(n * 10));
    gum_quick_promise_unref(p);
    return ret;
}

static gboolean on_async_bytes_timer(gpointer ud) {
    GumQuickPromise *p = ud;
    GBytes *b = g_bytes_new_static("PING", 4);
    gum_quick_promise_resolve_bytes(p, b);
    g_bytes_unref(b);
    return G_SOURCE_REMOVE;
}

static JSValue async_bytes_later(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    GSource *src = g_timeout_source_new(10);
    g_source_set_callback(src, on_async_bytes_timer, p,
                          (GDestroyNotify)gum_quick_promise_unref);
    g_source_attach(src, gum_quick_vm_get_context(call->vm));
    g_source_unref(src);
    return ret;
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
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    GThread *t = g_thread_new("p-worker", worker_resolve_thread, p);
    g_thread_unref(t);
    return ret;
}

static JSValue async_reject_now(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    gum_quick_promise_reject_literal(p, "ASYNC_HOST_DENIED");
    gum_quick_promise_unref(p);
    return ret;
}

static JSValue async_abandoned(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    /* Unref without resolving/rejecting -> must auto-reject safely */
    gum_quick_promise_unref(p);
    return ret;
}

static JSValue async_never_settle(GumQuickCall *call, gpointer ud) {
    GumQuickPromise **slot = ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
    *slot = p;
    return ret;
}

static void test_async_host_promises(void) {
    GError *err = NULL;
    GumQuickVm *vm = new_private_vm(&err);
    g_assert_no_error(err);

    GumQuickPromise *dangling = NULL;
    const GumQuickFuncDef regs[] = {
        { "syncTen",    async_resolve_sync, 1 },
        { "bytesLater", async_bytes_later,  0 },
        { "rejectNow",  async_reject_now,   0 },
        { "abandoned",  async_abandoned,    0 },
        { "fromWorker", async_from_worker,  0 },
        { NULL, NULL, 0 }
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

    GVariant *res = gum_quick_vm_get_global(vm, "res", &err);
    g_assert_nonnull(res);
    g_assert_cmpstr(g_variant_get_string(res, NULL), ==,
                    "40:80:FROM_WORKER:ASYNC_HOST_DENIED:true");
    g_variant_unref(res);

    /* Close VM while a host Promise is still pending -> must not hang or UAF */
    g_assert_true(gum_quick_vm_exec(vm, "neverSettle().catch(() => {});", "hang.js", &err));
    g_assert_nonnull(dangling);
    g_assert_true(gum_quick_vm_has_pending_activity(vm));
    gum_quick_vm_close(vm);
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
    GVariant *wv = gum_quick_vm_get_global(worker.vm, "w", &err);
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
    GVariant *r = gum_quick_callback_call_va(st->cb, &err, "(i)", n + 1);
    if (err != NULL)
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

    GVariant *sum = gum_quick_vm_call_va(vm, "counter.add", &err, "(ii)", 10, 5);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(sum), ==, 115);
    g_variant_unref(sum);

    g_assert_true(gum_quick_callback_is_valid(st.cb));
    GVariant *cb_res = gum_quick_callback_call_va(st.cb, &err, "(i)", 21);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(cb_res), ==, 42);
    g_variant_unref(cb_res);

    GVariant *re_res = gum_quick_vm_eval(vm, "reenter(9)", "re.js", &err);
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
    g_assert_true(unsettled.async_done);
    g_assert_nonnull(unsettled.async_err);
    g_assert_true(unsettled.async_destroyed);
    g_free(unsettled.async_res);
    g_free(unsettled.async_err);

    g_assert_false(gum_quick_callback_is_valid(st.cb));
    GVariant *after = gum_quick_callback_call_va(st.cb, &err, "(i)", 1);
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
        GVariant *res = gum_quick_vm_call_va(vms[i], "exercise", &err, "(i)", (i + 1) * 100);
        g_assert_no_error(err);
        char expect[32];
        snprintf(expect, sizeof(expect), "%d:", (i + 1) * 100 + 10);
        g_assert_true(g_str_has_prefix(g_variant_get_string(res, NULL), expect));
        g_variant_unref(res);
    }

    for (int i = 0; i < 3; i++)
        gum_quick_vm_close(vms[i]);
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

    gpointer scope = gum_quick_vm_enter_scope(vm);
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
    gum_quick_vm_leave_scope(vm, scope);

    capture_reset(&cap);
    gum_quick_vm_close(vm);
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

    GVariant *alive = gum_quick_vm_call(w1.vm, "ping", NULL, &err);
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

    for (int i = 0; i < 50; i++) {
        GumQuickVm *hvm = new_private_vm(&err);
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_exec(hvm,
            "setInterval(() => {}, 25); globalThis.doubleIt = x => x * 2;",
            "hot.js", &err));
        GVariant *r = gum_quick_vm_call_va(hvm, "doubleIt", &err, "(i)", i);
        g_assert_no_error(err);
        g_assert_cmpint(g_variant_get_int32(r), ==, i * 2);
        g_variant_unref(r);
        gum_quick_vm_close(hvm);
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
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;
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
    g_assert_true(gum_quick_vm_get_context(vm) != g_main_context_default());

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

    GVariant *ra = gum_quick_vm_get_global(vm_a, "res", &err);
    GVariant *rb = gum_quick_vm_get_global(vm_b, "res", &err);
    char exp_a[64], exp_b[64];
    snprintf(exp_a, sizeof(exp_a), "A:%" G_GUINT64_FORMAT, *out_tid);
    snprintf(exp_b, sizeof(exp_b), "B:%" G_GUINT64_FORMAT, *out_tid);
    g_assert_cmpstr(g_variant_get_string(ra, NULL), ==, exp_a);
    g_assert_cmpstr(g_variant_get_string(rb, NULL), ==, exp_b);
    g_variant_unref(ra);
    g_variant_unref(rb);

    gum_quick_vm_close(vm_a);
    gum_quick_vm_close(vm_b);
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
        GVariant *info = gum_quick_vm_call_va(slots[i].vm, "getInfo", &err, "(i)", 10 + i);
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
        GBytes *bc = gum_quick_vm_compile(slots[i].vm, "1 + 2", "ct.js", &err);
        g_assert_no_error(err);
        g_assert_nonnull(bc);
        g_bytes_unref(bc);

        /* Cross-thread async C -> JS call */
        char msg[32];
        snprintf(msg, sizeof(msg), "ping-%d", i);
        gum_quick_vm_call_async(slots[i].vm, "asyncEcho", g_variant_new("(s)", msg),
                              on_worker_async_ready, &slots[i], NULL);

        /* Trigger JS awaiting a Promise, then settle that Promise from main thread */
        GVariant *ignored = gum_quick_vm_call(slots[i].vm, "waitExt", NULL, &err);
        g_assert_no_error(err);
        g_clear_pointer(&ignored, g_variant_unref);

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
            ext = gum_quick_vm_get_global(slots[i].vm, "extRes", &err);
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
    GVariant *tid = gum_quick_vm_call(st.vm, "whoRunsMe", NULL, &err);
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
    JSClassID sensor_class;
    gboolean pending;
    int phase_seq;
    int init_order;
    int flush_order;
    int dispose_order;
    int finalize_order;
    int instances_freed;
} SensorBinding;

static void sensor_js_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    SensorInstance *inst = JS_GetOpaque(val, JS_GetClassID(val));
    if (inst != NULL) {
        if (inst->freed_counter != NULL)
            (*inst->freed_counter)++;
        g_free(inst->name);
        g_free(inst);
    }
}

static const JSClassDef k_sensor_class_def = {
    .class_name = "Sensor",
    .finalizer = sensor_js_finalizer,
};

static JSValue sensor_ctor(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    const gchar *name = NULL;
    gint initial = 0;
    if (!gum_quick_call_parse_args(call, "s|i", &name, &initial))
        return JS_EXCEPTION;

    JSValue obj = gum_quick_call_new_instance(call, b->sensor_class);
    if (JS_IsException(obj))
        return JS_EXCEPTION;

    SensorInstance *inst = g_new0(SensorInstance, 1);
    inst->name = g_strdup(name);
    inst->value = initial;
    inst->freed_counter = &b->instances_freed;
    JS_SetOpaque(obj, inst);
    return obj;
}

static JSValue sensor_read(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    SensorInstance *inst = NULL;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, b->sensor_class,
                           (gpointer *)&inst))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, inst->value);
}

static JSValue sensor_name(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    SensorInstance *inst = NULL;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, b->sensor_class,
                           (gpointer *)&inst))
        return JS_EXCEPTION;
    return JS_NewString(call->ctx, inst->name);
}

static JSValue sensor_add(GumQuickCall *call, gpointer ud) {
    SensorBinding *b = ud;
    SensorInstance *inst = NULL;
    gint delta = 0;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, b->sensor_class,
                           (gpointer *)&inst))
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
    { "read",       sensor_read,        0 },
    { "name",       sensor_name,        0 },
    { "add",        sensor_add,         1 },
    { "setPending", sensor_set_pending, 1 },
    { NULL, NULL, 0 }
};

static gboolean sensor_binding_init(GumQuickVm *vm, JSContext *ctx,
                                    JSValue global_obj, gpointer ud,
                                    GError **error) {
    (void)error;
    SensorBinding *b = ud;
    JSValue proto = JS_UNDEFINED;

    b->init_order = ++b->phase_seq;
    gum_quick_vm_create_class(vm, &k_sensor_class_def, &b->sensor_class, &proto);
    gum_quick_vm_define_funcs(vm, proto, k_sensor_methods, b, NULL);

    JSValue ctor = gum_quick_vm_new_constructor(vm, "Sensor", sensor_ctor, 2,
                                              proto, b);
    JS_DefinePropertyValueStr(ctx, global_obj, "Sensor", ctor, JS_PROP_C_W_E);
    return TRUE;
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

    GVariant *check = gum_quick_vm_eval(vm,
        "JSON.stringify({ args: Process.getArgs(), path: Process.getScriptPath() })",
        "args.js", &err);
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
        GBytes *bc = gum_quick_vm_compile(c->vm, "1 + 2 + 3;", "mt.js", &err);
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
    GVariant *u64v = gum_quick_vm_eval(vm, "(1n << 63n) + 7n", "u64.js", &err);
    g_assert_no_error(err);
    g_assert_nonnull(u64v);
    g_assert_cmpstr(g_variant_get_type_string(u64v), ==, "t");
    g_assert_cmpuint(g_variant_get_uint64(u64v), ==, ((guint64)1 << 63) + 7);
    g_variant_unref(u64v);

    GVariant *ovf = gum_quick_vm_eval(vm, "1n << 64n", "ovf.js", &err);
    g_assert_null(ovf);
    g_assert_nonnull(err);
    g_clear_error(&err);

    /* P1-5: DataView slice -> GVariant 'ay' respects byteOffset & byteLength */
    GVariant *dv = gum_quick_vm_eval(vm,
        "new DataView(new Uint8Array([9, 10, 20, 30, 99]).buffer, 1, 3)",
        "dv.js", &err);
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
    GVariant *nul_key = gum_quick_vm_eval(vm, "({ ['a\\0b']: 1 })", "nulkey.js", &err);
    g_assert_null(nul_key);
    g_assert_nonnull(err);
    g_clear_error(&err);

    GVariant *detached = gum_quick_vm_eval(vm,
        "(() => { const ab = new ArrayBuffer(4); ab.transfer(); return ab; })()",
        "detached.js", &err);
    g_assert_null(detached);
    g_assert_nonnull(err);
    g_clear_error(&err);

    gum_quick_vm_close(vm);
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
    capture_reset(&tla_cap);

    /* Final review regression: concurrent worker close() unblocks owner-thread vm_run() */
    GumQuickVm *close_vm = new_private_vm(&err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_exec(close_vm, "setInterval(() => {}, 50);", "close_race.js", &err));
    GThread *closer = g_thread_new("vm-closer", concurrent_close_worker, g_object_ref(close_vm));
    gum_quick_vm_run(close_vm, FALSE);
    g_thread_join(closer);
    g_object_unref(close_vm);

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
    GVariant *dyn_res = gum_quick_vm_eval(rev_vm, "gc(); dynFn();", "dyn.js", &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(dyn_res), ==, 300);
    g_variant_unref(dyn_res);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const re = /['\"]/; const tpl = `a ${\"b\"} c`;\n"
        "export const ok = re.test(\"'\") && tpl === 'a b c';\n"
        "globalThis.esmScanOk = ok;\n",
        "scan.js", &err));
    g_assert_no_error(err);
    GVariant *scan_ok = gum_quick_vm_get_global(rev_vm, "esmScanOk", &err);
    g_assert_no_error(err);
    g_assert_true(g_variant_get_boolean(scan_ok));
    g_variant_unref(scan_ok);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const obj = { import: { meta: 7 } }; globalThis.nonEsmVal = obj.import.meta;",
        "plain.js", &err));
    g_assert_no_error(err);
    GVariant *non_esm = gum_quick_vm_get_global(rev_vm, "nonEsmVal", &err);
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
    GVariant *tpl_tla = gum_quick_vm_get_global(rev_vm, "tplTla", &err);
    g_assert_no_error(err);
    g_assert_cmpstr(g_variant_get_string(tpl_tla, NULL), ==, "val=42");
    g_variant_unref(tpl_tla);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "const asyncArrow = async () => await Promise.resolve(7);\n"
        "var arrowStaysGlobal = 123;",
        "arrow_global.js", &err));
    g_assert_no_error(err);
    GVariant *arrow_g = gum_quick_vm_get_global(rev_vm, "arrowStaysGlobal", &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(arrow_g), ==, 123);
    g_variant_unref(arrow_g);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "let await = 9; var letAwaitGlobal = await;",
        "let_await.js", &err));
    g_assert_no_error(err);
    GVariant *await_g = gum_quick_vm_get_global(rev_vm, "letAwaitGlobal", &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(await_g), ==, 9);
    g_variant_unref(await_g);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "\xEF\xBB\xBF" "export const bomVal = 55; globalThis.bomOut = bomVal;",
        "bom_mod.js", &err));
    g_assert_no_error(err);
    GVariant *bom_v = gum_quick_vm_get_global(rev_vm, "bomOut", &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_variant_get_int32(bom_v), ==, 55);
    g_variant_unref(bom_v);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "var mjsPrivate = 1;",
        "scoped.mjs", &err));
    g_assert_no_error(err);
    GVariant *has_mjs = gum_quick_vm_eval(rev_vm, "'mjsPrivate' in globalThis", "chk.js", &err);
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
    GVariant *empty_url = gum_quick_vm_get_global(rev_vm, "emptyFnameUrl", &err);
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
    GVariant *eval_url = gum_quick_vm_get_global(rev_vm, "evalMetaUrl", &err);
    GVariant *eval_dir = gum_quick_vm_get_global(rev_vm, "evalMetaDir", &err);
    g_assert_cmpstr(g_variant_get_string(eval_url, NULL), ==, "<eval>");
    g_assert_cmpstr(g_variant_get_string(eval_dir, NULL), ==, ".");
    g_variant_unref(eval_url);
    g_variant_unref(eval_dir);

    g_assert_true(gum_quick_vm_exec(rev_vm,
        "globalThis.spaceMetaUrl = import.meta.url;",
        "/tmp/my dir/a#1.mjs", &err));
    g_assert_no_error(err);
    GVariant *space_url = gum_quick_vm_get_global(rev_vm, "spaceMetaUrl", &err);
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
    GVariant *mod_cnt = gum_quick_vm_get_global(rev_vm, "modMicroCount", &err);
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
            "Os.Unix.onSignal('SIGTERM', () => { globalThis.sigHits++; return false; });\n",
            "ext_sig.js", &err));
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_deliver_signal(ext_vm, SIGTERM));
        g_assert_true(gum_quick_vm_deliver_signal(ext_vm, SIGTERM));
        gum_quick_vm_run(ext_vm, TRUE);

        /* 1st delivery ran JS callback & auto-cancelled; 2nd triggered unhandled_handler */
        GVariant *hits = gum_quick_vm_get_global(ext_vm, "sigHits", &err);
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
            GVariant *r = gum_quick_vm_get_global(srv_vm.vm, "acceptLoopReady", &err);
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

        GVariant *ok = gum_quick_vm_get_global(custom_vm, "customLoopOk", &err);
        g_assert_no_error(err);
        g_assert_nonnull(ok);
        g_assert_true(g_variant_get_boolean(ok));
        g_variant_unref(ok);
        g_assert_cmpint(cap.error_count, ==, 0);
        capture_reset(&cap);

        gum_quick_vm_close(custom_vm);
        g_main_loop_unref(custom_loop);
        g_main_context_unref(custom_ctx);
    }

    gum_quick_vm_close(rev_vm);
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
    printf("PASS [test_host_lifecycle] 15/15 unified GumQuickVm embedding, multi-thread, exit & regression suites\n");
    return 0;
}
