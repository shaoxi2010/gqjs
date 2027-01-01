/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Library Test Suite 2: Unified GumQuickVm host module registration & arg parsing
 * (native BigInt, GBytes, GVariant, GError, arity checks), sandbox surface
 * verification, UnixStream (autoClose, empty options & EPIPE), Socket fd
 * introspection (TCP/Unix sun_path), and gumqjs/systemd.js sdNotify.
 */

#include <gumquick.h>
#include <glib/gstdio.h>

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static gboolean g_void_api_called = FALSE;

typedef struct {
    gboolean done;
    gchar *result;
    int error_count;
    gchar *last_error;
    GPtrArray *threads;
} InteropState;

static JSValue host_mark_void(GumQuickCall *call, gpointer ud) {
    (void)call; (void)ud;
    g_void_api_called = TRUE;
    return JS_UNDEFINED;
}

static JSValue host_bool_not(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gboolean b = FALSE;
    if (!gum_quick_call_parse_args(call, "t", &b))
        return JS_EXCEPTION;
    return JS_NewBool(call->ctx, !b);
}

static JSValue host_int_uint(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint i = 0;
    guint u = 0;
    if (!gum_quick_call_parse_args(call, "iu", &i, &u))
        return JS_EXCEPTION;
    return JS_NewUint32(call->ctx, (guint)(i + (gint)u));
}

static JSValue host_sum_i64(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint64 a = 0;
    guint64 b = 0;
    if (!gum_quick_call_parse_args(call, "qQ", &a, &b))
        return JS_EXCEPTION;
    return JS_NewBigInt64(call->ctx, a + (gint64)b);
}

static JSValue host_inc_u64(GumQuickCall *call, gpointer ud) {
    (void)ud;
    guint64 u = 0;
    if (!gum_quick_call_parse_args(call, "Q", &u))
        return JS_EXCEPTION;
    return JS_NewBigUint64(call->ctx, u + 1);
}

static JSValue host_mul_num(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gdouble a = 0, b = 0;
    if (!gum_quick_call_parse_args(call, "nn", &a, &b))
        return JS_EXCEPTION;
    return JS_NewFloat64(call->ctx, a * b);
}

static JSValue host_concat(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *a = NULL, *b = NULL;
    if (!gum_quick_call_parse_args(call, "ss", &a, &b))
        return JS_EXCEPTION;
    return gum_quick_string_take_to_js(call->ctx, g_strdup_printf("%s:%s", a, b));
}

static JSValue host_echo_variant(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GVariant *v = NULL;
    if (!gum_quick_call_parse_args(call, "G?", &v))
        return JS_EXCEPTION;
    return v != NULL ? gum_quick_variant_to_js(call->ctx, v) : JS_NULL;
}

static JSValue host_variant_type(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GVariant *v = NULL;
    if (!gum_quick_call_parse_args(call, "G", &v))
        return JS_EXCEPTION;
    return JS_NewString(call->ctx, g_variant_get_type_string(v));
}

static JSValue host_make_variant_obj(GumQuickCall *call, gpointer ud) {
    (void)ud;
    return gum_quick_variant_new_object(call->ctx,
                                        g_variant_new("(su)", "from-c", 99u));
}

static JSValue host_inspect_variant_obj(GumQuickCall *call, gpointer ud) {
    (void)ud;
    JSValue val = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "v", &val))
        return JS_EXCEPTION;
    GVariant *borrowed = gum_quick_variant_peek_from_object(call->ctx, val);
    return borrowed != NULL
        ? JS_NewString(call->ctx, g_variant_get_type_string(borrowed))
        : JS_NULL;
}

static JSValue host_xor_bytes(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GBytes *in = NULL;
    if (!gum_quick_call_parse_args(call, "B", &in))
        return JS_EXCEPTION;
    gsize len = 0;
    const guint8 *raw = g_bytes_get_data(in, &len);
    guint8 *copy = g_malloc(len > 0 ? len : 1);
    for (gsize i = 0; i < len; i++)
        copy[i] = raw[i] ^ 0xFF;
    return gum_quick_bytes_take_to_js(call->ctx, g_bytes_new_take(copy, len));
}

static JSValue host_fail_with(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *msg = NULL;
    if (!gum_quick_call_parse_args(call, "s", &msg))
        return JS_EXCEPTION;
    GError *err = g_error_new(GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
                              "HOST_ERR:%s", msg);
    return gum_quick_call_throw_error(call, &err);
}

typedef struct {
    GumQuickPromise *promise;
    GCancellable *cancellable;
    guint delay_ms;
} CancellableWorkJob;

static gpointer cancellable_work_thread(gpointer ud) {
    CancellableWorkJob *job = ud;
    guint elapsed = 0;

    while (elapsed < job->delay_ms) {
        if (g_cancellable_is_cancelled(job->cancellable)) {
            GError *cancel_err = g_error_new_literal(G_IO_ERROR,
                G_IO_ERROR_CANCELLED, "worker cancelled");
            gum_quick_promise_reject(job->promise, cancel_err);
            g_error_free(cancel_err);
            g_object_unref(job->cancellable);
            gum_quick_promise_unref(job->promise);
            g_free(job);
            return NULL;
        }
        g_usleep(5 * 1000);
        elapsed += 5;
    }

    gum_quick_promise_resolve(job->promise,
        g_variant_new_string("worker-ok"));

    g_object_unref(job->cancellable);
    gum_quick_promise_unref(job->promise);
    g_free(job);
    return NULL;
}

static JSValue host_cancellable_work(GumQuickCall *call, gpointer ud) {
    InteropState *st = ud;
    guint delay_ms = 0;
    JSValue opts = JS_UNDEFINED;
    GumQuickPromise *promise = NULL;
    GCancellable *cancellable = NULL;

    if (!gum_quick_call_parse_args(call, "u|v", &delay_ms, &opts))
        return JS_EXCEPTION;

    const GumQuickPromiseOptions popts = { .js_options = &opts };
    JSValue js_p = gum_quick_call_new_promise(call, &popts, &promise);
    if (promise == NULL)
        return js_p; /* Pre-aborted or error -> already a rejected Promise */
    cancellable = g_object_ref(gum_quick_promise_get_cancellable(promise));

    if (delay_ms == 0) {
        gum_quick_promise_resolve_js(promise, JS_NewString(call->ctx, "sync-js-ok"));
        g_object_unref(cancellable);
        gum_quick_promise_unref(promise);
        return js_p;
    }

    CancellableWorkJob *job = g_new0(CancellableWorkJob, 1);
    job->promise = promise;
    job->cancellable = cancellable;
    job->delay_ms = delay_ms;
    g_ptr_array_add(st->threads,
        g_thread_new("cancellable-work", cancellable_work_thread, job));
    return js_p;
}

static JSValue host_report_done(GumQuickCall *call, gpointer ud) {
    InteropState *st = ud;
    const gchar *tag = NULL;
    if (!gum_quick_call_parse_args(call, "s", &tag))
        return JS_EXCEPTION;
    g_free(st->result);
    st->result = g_strdup(tag);
    st->done = TRUE;
    gum_quick_vm_quit(call->vm);
    return JS_UNDEFINED;
}

static void on_js_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    (void)vm;
    InteropState *st = ud;
    st->error_count++;
    g_free(st->last_error);
    st->last_error = g_strdup(info->stack ? info->stack : info->message);
}

static const GumQuickFuncDef k_host_ext_funcs[] = {
    GUM_QUICK_FUNC("markVoid",          host_mark_void,          0),
    GUM_QUICK_FUNC("boolNot",           host_bool_not,           1),
    GUM_QUICK_FUNC("intUint",           host_int_uint,           2),
    GUM_QUICK_FUNC("sumI64",            host_sum_i64,            2),
    GUM_QUICK_FUNC("incU64",            host_inc_u64,            1),
    GUM_QUICK_FUNC("mulNum",            host_mul_num,            2),
    GUM_QUICK_FUNC("concat",            host_concat,             2),
    GUM_QUICK_FUNC("echoVariant",       host_echo_variant,       1),
    GUM_QUICK_FUNC("variantType",       host_variant_type,       1),
    GUM_QUICK_FUNC("makeVariantObj",    host_make_variant_obj,   0),
    GUM_QUICK_FUNC("inspectVariantObj", host_inspect_variant_obj, 1),
    GUM_QUICK_FUNC("xorBytes",          host_xor_bytes,          1),
    GUM_QUICK_FUNC("failWith",          host_fail_with,          1),
    GUM_QUICK_FUNC("cancellableWork",   host_cancellable_work,   1),
    GUM_QUICK_FUNC("reportDone",        host_report_done,        1),
    GUM_QUICK_FUNC_END,
};

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    /* 1. Pipes for Os.Unix.InputStream/OutputStream (autoClose=true, empty {}, autoClose=false, EPIPE) */
    int pipe_auto[2], pipe_empty[2], pipe_keep[2], pipe_broken[2];
    g_assert_cmpint(pipe(pipe_auto), ==, 0);
    g_assert_cmpint(pipe(pipe_empty), ==, 0);
    g_assert_cmpint(pipe(pipe_keep), ==, 0);
    g_assert_cmpint(pipe(pipe_broken), ==, 0);
    close(pipe_broken[0]);

    /* 2. Real bound TCP pair + bound UNIX path socket for Socket fd introspection */
    int tcp_srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    g_assert_cmpint(bind(tcp_srv, (struct sockaddr *)&sin, sizeof(sin)), ==, 0);
    g_assert_cmpint(listen(tcp_srv, 4), ==, 0);
    socklen_t sin_len = sizeof(sin);
    g_assert_cmpint(getsockname(tcp_srv, (struct sockaddr *)&sin, &sin_len), ==, 0);
    int tcp_port = ntohs(sin.sin_port);

    int tcp_cli = socket(AF_INET, SOCK_STREAM, 0);
    g_assert_cmpint(connect(tcp_cli, (struct sockaddr *)&sin, sizeof(sin)), ==, 0);
    int tcp_acc = accept(tcp_srv, NULL, NULL);
    g_assert_cmpint(tcp_acc, >=, 0);

    char unix_path[128];
    snprintf(unix_path, sizeof(unix_path), "/tmp/gqjs_unix_addr_%d.sock", (int)getpid());
    unlink(unix_path);
    int unix_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un uaddr;
    memset(&uaddr, 0, sizeof(uaddr));
    uaddr.sun_family = AF_UNIX;
    strncpy(uaddr.sun_path, unix_path, sizeof(uaddr.sun_path) - 1);
    g_assert_cmpint(bind(unix_fd, (struct sockaddr *)&uaddr, sizeof(uaddr)), ==, 0);

    /* 3. Real Unix DGRAM socket for gumqjs/systemd.js sdNotify */
    char notify_path[128];
    snprintf(notify_path, sizeof(notify_path), "/tmp/gqjs_sdnotify_%d.sock", (int)getpid());
    unlink(notify_path);
    int notify_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, notify_path, sizeof(sa.sun_path) - 1);
    g_assert_cmpint(bind(notify_fd, (struct sockaddr *)&sa, sizeof(sa)), ==, 0);
    g_setenv("NOTIFY_SOCKET", notify_path, TRUE);

    /* 4. Create VM explicitly bound to a dedicated GMainContext & register HostExt */
    GMainContext *ctx = g_main_context_new();
    GError *err = NULL;
    InteropState st = { 0 };
    st.threads = g_ptr_array_new();
    GumQuickVm *vm = gum_quick_vm_new(ctx, &err);
    g_assert_no_error(err);
    gum_quick_vm_set_error_handler(vm, on_js_error, &st, NULL);
    gum_quick_vm_register_module(vm, "HostExt", k_host_ext_funcs, &st, NULL);

    char src[8192];
    snprintf(src, sizeof(src),
        "(async () => {\n"
        "  const assert = (c, m) => { if (!c) throw new Error('FAIL: ' + m); };\n"
        "  const approx = (a, b, m) => assert(Math.abs(a - b) < 1e-6, m + ' got=' + a);\n"
        "  const mustThrow = (fn, m) => {\n"
        "    let ok = false; try { fn(); } catch (_) { ok = true; }\n"
        "    assert(ok, 'expected throw: ' + m);\n"
        "  };\n"
        "\n"
        "  // 1. Sandbox check: raw FFI/memory primitives & ungrouped Unix globals must not exist\n"
        "  for (const g of ['Memory', 'Module', 'NativePointer', 'NativeFunction', 'SystemFunction', 'NativeCallback', 'Int64', 'UInt64', 'hexdump', 'SourceMap', 'UnixInputStream', 'UnixOutputStream'])\n"
        "    assert(typeof globalThis[g] === 'undefined', 'removed global: ' + g);\n"
        "  assert(!('sdNotify' in Process) && !('writeSysfs' in File) && !('mmap' in File), 'removed ad-hoc methods');\n"
        "\n"
        "  // 2. Per-VM HostExt module: all types + BigInt + GVariant + GBytes + GError + arity\n"
        "  HostExt.markVoid();\n"
        "  assert(HostExt.boolNot(false) === true && HostExt.boolNot(true) === false, 'host bool');\n"
        "  assert(HostExt.intUint(-10, 52) === 42, 'host int/uint');\n"
        "  assert(HostExt.sumI64(-5000000000n, 5000000042n) === 42n, 'host i64/u64 BigInt');\n"
        "  assert(HostExt.incU64(0xfffffffffffffffen) === 0xffffffffffffffffn, 'host u64 max BigInt');\n"
        "  approx(HostExt.mulNum(3.5, 4.0), 14.0, 'host double');\n"
        "  assert(HostExt.concat('foo', 'bar') === 'foo:bar', 'host take_string');\n"
        "  const gv = HostExt.echoVariant({ k: 'v', big: 9007199254740993n, arr: [1, null, true] });\n"
        "  assert(gv.k === 'v' && gv.big === 9007199254740993n && gv.arr[1] === null, 'host GVariant');\n"
        "  assert(HostExt.echoVariant(null) === null, 'host null GVariant');\n"
        "  assert(HostExt.variantType(new Variant('u', 80)) === 'u', 'JS Variant -> host G preserves u');\n"
        "  assert(HostExt.variantType(new Variant('(su)', ['a', 1])) === '(su)', 'JS Variant -> host G preserves tuple');\n"
        "  assert(HostExt.inspectVariantObj(new Variant('q', 5)) === 'q', 'host borrow Variant');\n"
        "  assert(HostExt.inspectVariantObj({ plain: 1 }) === null, 'host non-Variant returns null');\n"
        "  const fromC = HostExt.makeVariantObj();\n"
        "  assert(fromC instanceof Variant && fromC.type === '(su)' && fromC.getChild(1).type === 'u' && fromC.unpack()[1] === 99, 'host new_object Variant');\n"
        "  const xored = new Uint8Array(HostExt.xorBytes(new Uint8Array([0x10, 0x20, 0x30]).buffer));\n"
        "  assert(xored.length === 3 && xored[0] === 0xef && xored[2] === 0xcf, 'host bytes');\n"
        "  let apiErr = null;\n"
        "  try { HostExt.failWith('badarg'); } catch (e) { apiErr = e.message; }\n"
        "  assert(apiErr && apiErr.includes('HOST_ERR:badarg'), 'host GError');\n"
        "  mustThrow(() => HostExt.concat('only-one'), 'host arity');\n"
        "\n"
        "  // 3. Os.Unix.InputStream & OutputStream: autoClose=true, empty {}, autoClose=false, EPIPE\n"
        "  const rx = new Os.Unix.InputStream(%d, { autoClose: true });\n"
        "  const tx = new Os.Unix.OutputStream(%d, { autoClose: true });\n"
        "  const msg = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]);\n"
        "  const [w1, r1] = await Promise.all([tx.writeAll(msg.buffer), rx.readAll(8)]);\n"
        "  assert(w1 === 8 && new Uint8Array(r1)[7] === 8, 'UnixStream writeAll/readAll');\n"
        "  await tx.writeAll([0xaa, 0xbb]);\n"
        "  await tx.close();\n"
        "  let partial = null;\n"
        "  try { await rx.readAll(10); } catch (e) { partial = new Uint8Array(e.partialData); }\n"
        "  assert(partial !== null && partial.length === 2 && partial[0] === 0xaa, 'UnixStream EOF partialData');\n"
        "  await rx.close();\n"
        "\n"
        "  const emptyRx = new Os.Unix.InputStream(%d, {});\n"
        "  const emptyTx = new Os.Unix.OutputStream(%d, {});\n"
        "  await emptyTx.writeAll(new Uint8Array([0x2a]).buffer);\n"
        "  const er = new Uint8Array(await emptyRx.read(1));\n"
        "  assert(er.length === 1 && er[0] === 0x2a, 'UnixStream empty options');\n"
        "  await emptyRx.close();\n"
        "  await emptyTx.close();\n"
        "\n"
        "  const keepTx = new Os.Unix.OutputStream(%d, { autoClose: false });\n"
        "  await keepTx.writeAll([0x41, 0x42]);\n"
        "  await keepTx.close();\n"
        "  const keepRx = new Os.Unix.InputStream(%d, { autoClose: false });\n"
        "  const kr = new Uint8Array(await keepRx.readAll(2));\n"
        "  assert(kr[0] === 0x41 && kr[1] === 0x42, 'autoClose:false read');\n"
        "  await keepRx.close();\n"
        "\n"
        "  const brokenTx = new Os.Unix.OutputStream(%d, { autoClose: true });\n"
        "  let brokenErr = null;\n"
        "  try { await brokenTx.writeAll([1, 2, 3, 4]); } catch (e) { brokenErr = e; }\n"
        "  assert(brokenErr !== null && brokenErr.partialSize === 0, 'broken pipe partialSize');\n"
        "  await brokenTx.close();\n"
        "\n"
        "  // 4. Os.Unix.Socket.type, localAddress, peerAddress on real TCP & bound Unix FDs\n"
        "  assert(Os.Unix.Socket.type(%d) === 'tcp', 'tcp_cli type');\n"
        "  const loc = Os.Unix.Socket.localAddress(%d);\n"
        "  const peer = Os.Unix.Socket.peerAddress(%d);\n"
        "  assert(loc && loc.ip === '127.0.0.1' && loc.port > 0, 'tcp localAddress');\n"
        "  assert(peer && peer.ip === '127.0.0.1' && peer.port === %d, 'tcp peerAddress');\n"
        "  assert(Os.Unix.Socket.type(%d) === 'unix:dgram', 'unix_fd type');\n"
        "  const uloc = Os.Unix.Socket.localAddress(%d);\n"
        "  assert(uloc && uloc.path === '%s', 'unix localAddress path: ' + JSON.stringify(uloc));\n"
        "\n"
        "  // 5. Real gumqjs/systemd.js sdNotify over Unix DGRAM NOTIFY_SOCKET\n"
        "  const { sdNotify } = await import('gumqjs/systemd.js');\n"
        "  assert(await sdNotify('READY=1\\nSTATUS=gqjs-ok') === true, 'sdNotify');\n"
        "\n"
        "  // 6. Public C host gum_quick_call_new_cancellable_promise + resolve_js\n"
        "  assert(await HostExt.cancellableWork(0) === 'sync-js-ok', 'resolve_js');\n"
        "  assert(await HostExt.cancellableWork(0, null) === 'sync-js-ok', 'null opts sync');\n"
        "  assert(await HostExt.cancellableWork(10) === 'worker-ok', 'worker resolve');\n"
        "  assert(await HostExt.cancellableWork(10, null) === 'worker-ok', 'null opts worker');\n"
        "  let badNumErr = null;\n"
        "  try { await HostExt.cancellableWork(10, 123); } catch (e) { badNumErr = e; }\n"
        "  assert(badNumErr instanceof TypeError, 'host invalid number opts TypeError');\n"
        "  let badFnErr = null;\n"
        "  try { await HostExt.cancellableWork(10, () => {}); } catch (e) { badFnErr = e; }\n"
        "  assert(badFnErr instanceof TypeError, 'host invalid fn opts TypeError');\n"
        "  let preErr = null;\n"
        "  try { await HostExt.cancellableWork(5000, AbortSignal.abort('pre-host')); } catch (e) { preErr = e; }\n"
        "  assert(preErr === 'pre-host', 'host pre-aborted');\n"
        "  const hac = new AbortController();\n"
        "  setTimeout(() => hac.abort('worker-abort'), 15);\n"
        "  let abortErr = null;\n"
        "  try { await HostExt.cancellableWork(5000, { signal: hac.signal }); } catch (e) { abortErr = e; }\n"
        "  assert(abortErr === 'worker-abort', 'host live AbortSignal');\n"
        "  let toErr = null;\n"
        "  try { await HostExt.cancellableWork(5000, { timeout: 25 }); } catch (e) { toErr = e; }\n"
        "  assert(toErr && toErr.name === 'TimeoutError' && toErr.code === 'TIMEOUT_ERR', 'host timeout sugar');\n"
        "\n"
        "  HostExt.reportDone('HOST_INTEROP_ALL_OK');\n"
        "})();\n",
        pipe_auto[0], pipe_auto[1],
        pipe_empty[0], pipe_empty[1],
        pipe_keep[1], pipe_keep[0],
        pipe_broken[1],
        tcp_cli, tcp_cli, tcp_cli, tcp_port,
        unix_fd, unix_fd, unix_path);

    g_assert_true(gum_quick_vm_exec(vm, src, "host_interop.js", &err));
    g_assert_no_error(err);

    gum_quick_vm_run(vm, TRUE);
    g_assert_true(st.done);

    g_assert_cmpstr(st.result, ==, "HOST_INTEROP_ALL_OK");
    g_assert_cmpint(st.error_count, ==, 0);
    g_assert_true(g_void_api_called);

    /* Verify autoClose=false left pipe_keep FDs open and usable in C */
    const char probe = 'Z';
    g_assert_cmpint((int)write(pipe_keep[1], &probe, 1), ==, 1);
    char got = 0;
    g_assert_cmpint((int)read(pipe_keep[0], &got, 1), ==, 1);
    g_assert_cmpint(got, ==, 'Z');

    /* Verify exact datagram received on NOTIFY_SOCKET */
    char dgram[128] = { 0 };
    ssize_t n = recv(notify_fd, dgram, sizeof(dgram) - 1, 0);
    g_assert_cmpint((int)n, >, 0);
    g_assert_cmpstr(dgram, ==, "READY=1\nSTATUS=gqjs-ok");

    /* Verify per-VM module isolation: a second VM must NOT see HostExt */
    GumQuickVm *vm2 = gum_quick_vm_new(ctx, &err);
    g_assert_no_error(err);
    g_autoptr(GVariant) iso = NULL;
    g_assert_true(gum_quick_vm_eval(vm2, "typeof HostExt === 'undefined'", "iso.js", &iso, &err));
    g_assert_no_error(err);
    g_assert_nonnull(iso);
    g_assert_true(g_variant_get_boolean(iso));

    g_autoptr(GVariant) typed_u = NULL;
    g_assert_true(gum_quick_vm_eval(vm2, "new Variant('u', 1234)", "var.js", &typed_u, &err));
    g_assert_no_error(err);
    g_assert_nonnull(typed_u);
    g_assert_true(g_variant_is_of_type(typed_u, G_VARIANT_TYPE_UINT32));
    g_assert_cmpuint(g_variant_get_uint32(typed_u), ==, 1234u);
    gum_quick_vm_close(vm2);
    gum_quick_vm_unref(vm2);

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    for (guint i = 0; i < st.threads->len; i++)
        g_thread_join(g_ptr_array_index(st.threads, i));
    g_ptr_array_free(st.threads, TRUE);
    g_main_context_unref(ctx);
    g_free(st.result);
    g_free(st.last_error);
    close(pipe_keep[0]);
    close(pipe_keep[1]);
    close(tcp_cli);
    close(tcp_acc);
    close(tcp_srv);
    close(unix_fd);
    unlink(unix_path);
    close(notify_fd);
    unlink(notify_path);
    g_unsetenv("NOTIFY_SOCKET");

    printf("PASS [test_host_interop] all per-VM HostExt, sandbox, UnixStream, Socket fd & sdNotify checks\n");
    return 0;
}
