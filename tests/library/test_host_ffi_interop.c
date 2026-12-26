/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Library Test Suite 2: Native FFI (all types, structs, variadic, call/apply,
 * exclusive scheduling, throwing & re-entrant NativeCallback, error paths),
 * unified GumQjsVm host module registration, UnixStream (autoClose & EPIPE),
 * Socket fd introspection (TCP/UDP/Unix sun_path), and Process.sdNotify.
 */

#include <gumqjs.h>
#include <glib/gstdio.h>

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    int32_t a;
    int32_t b;
    double y;
} TestTriplet;

static uint8_t g_shared_buf[64];
static gboolean g_void_api_called = FALSE;

__attribute__((visibility("default")))
int32_t test_ffi_ints(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f) {
    return (int32_t)a + (int32_t)b + (int32_t)c + (int32_t)d + e + (int32_t)f;
}

__attribute__((visibility("default")))
int64_t test_ffi_i64_u64(int64_t a, uint64_t b) {
    return a + (int64_t)b;
}

__attribute__((visibility("default")))
double test_ffi_floats(float a, double b) {
    return (double)a * 2.0 + b;
}

__attribute__((visibility("default")))
TestTriplet test_ffi_struct_by_val(TestTriplet t) {
    TestTriplet out = { t.a * 3, t.b + 7, t.y + 1.5 };
    return out;
}

__attribute__((visibility("default")))
int test_ffi_variadic_sum(int count, ...) {
    va_list ap;
    va_start(ap, count);
    int total = 0;
    for (int i = 0; i < count; i++)
        total += va_arg(ap, int);
    va_end(ap);
    return total;
}

__attribute__((visibility("default")))
int test_ffi_set_errno(int code) {
    errno = code;
    return -1;
}

__attribute__((visibility("default")))
int test_ffi_invoke_cb(int (*cb)(int, double), int a, double b, int *out_errno) {
    errno = 0;
    int r = cb(a, b);
    if (out_errno != NULL)
        *out_errno = errno;
    return r;
}

__attribute__((visibility("default")))
int test_ffi_reentrant(int (*cb)(int), int n) {
    return cb(n) + 1;
}

__attribute__((visibility("default")))
void test_ffi_mutate_buf(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++)
        buf[i] ^= 0x55;
}

/* ── Unified GumQjsCall host module callbacks covering all format types ── */

typedef struct {
    gboolean done;
    gchar *result;
    int error_count;
    gchar *last_error;
} InteropState;

static JSValue host_mark_void(GumQjsCall *call, gpointer ud) {
    (void)call; (void)ud;
    g_void_api_called = TRUE;
    return JS_UNDEFINED;
}

static JSValue host_bool_not(GumQjsCall *call, gpointer ud) {
    (void)ud;
    gboolean b = FALSE;
    if (!gum_qjs_call_parse_args(call, "t", &b))
        return JS_EXCEPTION;
    return JS_NewBool(call->ctx, !b);
}

static JSValue host_int_uint(GumQjsCall *call, gpointer ud) {
    (void)ud;
    gint i = 0;
    guint u = 0;
    if (!gum_qjs_call_parse_args(call, "iu", &i, &u))
        return JS_EXCEPTION;
    return JS_NewUint32(call->ctx, (guint)(i + (gint)u));
}

static JSValue host_sum_i64(GumQjsCall *call, gpointer ud) {
    (void)ud;
    gint64 a = 0;
    guint64 b = 0;
    if (!gum_qjs_call_parse_args(call, "qQ", &a, &b))
        return JS_EXCEPTION;
    return gum_qjs_int64_to_js(call, a + (gint64)b);
}

static JSValue host_inc_u64(GumQjsCall *call, gpointer ud) {
    (void)ud;
    guint64 u = 0;
    if (!gum_qjs_call_parse_args(call, "Q", &u))
        return JS_EXCEPTION;
    return gum_qjs_uint64_to_js(call, u + 1);
}

static JSValue host_mul_num(GumQjsCall *call, gpointer ud) {
    (void)ud;
    gdouble a = 0, b = 0;
    if (!gum_qjs_call_parse_args(call, "nn", &a, &b))
        return JS_EXCEPTION;
    return JS_NewFloat64(call->ctx, a * b);
}

static JSValue host_concat(GumQjsCall *call, gpointer ud) {
    (void)ud;
    const gchar *a = NULL, *b = NULL;
    if (!gum_qjs_call_parse_args(call, "ss", &a, &b))
        return JS_EXCEPTION;
    return gum_qjs_string_take_to_js(call->ctx, g_strdup_printf("%s:%s", a, b));
}

static JSValue host_ptr_off(GumQjsCall *call, gpointer ud) {
    (void)ud;
    gpointer p = NULL;
    gint off = 0;
    if (!gum_qjs_call_parse_args(call, "pi", &p, &off))
        return JS_EXCEPTION;
    return gum_qjs_pointer_to_js(call, (guint8 *)p + off);
}

static JSValue host_xor_bytes(GumQjsCall *call, gpointer ud) {
    (void)ud;
    GBytes *in = NULL;
    if (!gum_qjs_call_parse_args(call, "B", &in))
        return JS_EXCEPTION;
    gsize len = 0;
    const guint8 *raw = g_bytes_get_data(in, &len);
    guint8 *copy = g_malloc(len > 0 ? len : 1);
    for (gsize i = 0; i < len; i++)
        copy[i] = raw[i] ^ 0xFF;
    return gum_qjs_bytes_take_to_js(call->ctx, g_bytes_new_take(copy, len));
}

static JSValue host_fail_with(GumQjsCall *call, gpointer ud) {
    (void)ud;
    const gchar *msg = NULL;
    if (!gum_qjs_call_parse_args(call, "s", &msg))
        return JS_EXCEPTION;
    GError *err = g_error_new(GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
                              "HOST_ERR:%s", msg);
    return gum_qjs_call_throw_error(call, &err);
}

static JSValue host_report_done(GumQjsCall *call, gpointer ud) {
    InteropState *st = ud;
    const gchar *tag = NULL;
    if (!gum_qjs_call_parse_args(call, "s", &tag))
        return JS_EXCEPTION;
    g_free(st->result);
    st->result = g_strdup(tag);
    st->done = TRUE;
    gum_qjs_vm_quit(call->vm);
    return JS_UNDEFINED;
}

static void on_js_error(const GumQjsErrorInfo *info, gpointer ud) {
    InteropState *st = ud;
    st->error_count++;
    g_free(st->last_error);
    st->last_error = g_strdup(info->stack ? info->stack : info->message);
}

static const GumQjsFuncDef k_host_ext_funcs[] = {
    { "markVoid",   host_mark_void,   0 },
    { "boolNot",    host_bool_not,    1 },
    { "intUint",    host_int_uint,    2 },
    { "sumI64",     host_sum_i64,     2 },
    { "incU64",     host_inc_u64,     1 },
    { "mulNum",     host_mul_num,     2 },
    { "concat",     host_concat,      2 },
    { "ptrOff",     host_ptr_off,     2 },
    { "xorBytes",   host_xor_bytes,   1 },
    { "failWith",   host_fail_with,   1 },
    { "reportDone", host_report_done, 1 },
    { NULL, NULL, 0 }
};

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    memset(g_shared_buf, 0x33, sizeof(g_shared_buf));

    /* 1. Pipes for UnixInputStream/UnixOutputStream (autoClose=true, autoClose=false, EPIPE) */
    int pipe_auto[2], pipe_keep[2], pipe_broken[2];
    g_assert_cmpint(pipe(pipe_auto), ==, 0);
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

    /* 3. Real Unix DGRAM socket for Process.sdNotify */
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
    GumQjsVm *vm = gum_qjs_vm_new_for_context(ctx, &err);
    g_assert_no_error(err);
    gum_qjs_vm_set_error_handler(vm, on_js_error, &st, NULL);
    gum_qjs_vm_register_module(vm, "HostExt", k_host_ext_funcs, &st, NULL);

    char src[16384];
    snprintf(src, sizeof(src),
        "(async () => {\n"
        "  const assert = (c, m) => { if (!c) throw new Error('FAIL: ' + m); };\n"
        "  const approx = (a, b, m) => assert(Math.abs(a - b) < 1e-6, m + ' got=' + a);\n"
        "  const mustThrow = (fn, m) => {\n"
        "    let ok = false; try { fn(); } catch (_) { ok = true; }\n"
        "    assert(ok, 'expected throw: ' + m);\n"
        "  };\n"
        "\n"
        "  // 1. NativeFunction: ints, 64-bit, floats, call/apply, exclusive scheduling\n"
        "  const fInts = new NativeFunction(Module.getGlobalExportByName('test_ffi_ints'),\n"
        "      'int32', ['int8', 'uint8', 'int16', 'uint16', 'int32', 'uint32']);\n"
        "  assert(fInts(-10, 200, -300, 4000, -5000, 6000) === 4890, 'fInts');\n"
        "  assert(fInts.call(null, -10, 200, -300, 4000, -5000, 6000) === 4890, 'fInts.call');\n"
        "  assert(fInts.apply(null, [-10, 200, -300, 4000, -5000, 6000]) === 4890, 'fInts.apply');\n"
        "\n"
        "  const f64 = new NativeFunction(Module.getGlobalExportByName('test_ffi_i64_u64'),\n"
        "      'int64', ['int64', 'uint64'], { scheduling: 'exclusive' });\n"
        "  assert(f64(int64('-10000000000'), uint64('10000000042')).toNumber() === 42, 'f64 exclusive');\n"
        "\n"
        "  const fFlt = new NativeFunction(Module.getGlobalExportByName('test_ffi_floats'),\n"
        "      'double', ['float', 'double']);\n"
        "  approx(fFlt(1.5, 4.25), 7.25, 'fFlt');\n"
        "\n"
        "  // 2. Struct-by-value with 4-byte offset member inside 8-byte aligned struct\n"
        "  const fStruct = new NativeFunction(Module.getGlobalExportByName('test_ffi_struct_by_val'),\n"
        "      ['int32', 'int32', 'double'], [['int32', 'int32', 'double']]);\n"
        "  const tripOut = fStruct([14, 10, 2.5]);\n"
        "  assert(tripOut[0] === 42 && tripOut[1] === 17, 'struct.a/b');\n"
        "  approx(tripOut[2], 4.0, 'struct.y');\n"
        "  mustThrow(() => fStruct([1, 2]), 'struct field count mismatch');\n"
        "\n"
        "  // 3. Variadic '...'\n"
        "  const fVar = new NativeFunction(Module.getGlobalExportByName('test_ffi_variadic_sum'),\n"
        "      'int', ['int', '...', 'int', 'int', 'int', 'int']);\n"
        "  assert(fVar(4, 10, 20, 30, 40) === 100, 'variadic sum');\n"
        "\n"
        "  // 4. SystemFunction errno + call/apply\n"
        "  const fErrno = new SystemFunction(Module.getGlobalExportByName('test_ffi_set_errno'),\n"
        "      'int', ['int']);\n"
        "  const er = fErrno(13);\n"
        "  assert(er.value === -1 && er.errno === 13, 'SystemFunction errno');\n"
        "  const er2 = fErrno.call(null, 22);\n"
        "  assert(er2.value === -1 && er2.errno === 22, 'SystemFunction.call');\n"
        "  const er3 = fErrno.apply(null, [1]);\n"
        "  assert(er3.value === -1 && er3.errno === 1, 'SystemFunction.apply');\n"
        "\n"
        "  // 5. NativeFunction / NativeCallback error paths\n"
        "  mustThrow(() => new NativeFunction(ptr(1), 'bogus_type', []), 'bad ret type');\n"
        "  mustThrow(() => new NativeFunction(ptr(1), 'void', ['bogus_type']), 'bad arg type');\n"
        "  mustThrow(() => new NativeFunction(ptr(1), 'void', [], 'bogus_abi'), 'bad abi');\n"
        "  mustThrow(() => fFlt(1.0), 'too few args');\n"
        "  mustThrow(() => fFlt('not-num', 2.0), 'wrong arg type');\n"
        "  mustThrow(() => new NativeCallback(() => {}, 'bogus', []), 'bad cb ret type');\n"
        "\n"
        "  // 6. NativeCallback: args, this.errno, re-entrant C->JS->C->JS, throwing safety\n"
        "  const fCb = new NativeFunction(Module.getGlobalExportByName('test_ffi_invoke_cb'),\n"
        "      'int', ['pointer', 'int', 'double', 'pointer']);\n"
        "  const errnoOut = Memory.alloc(4);\n"
        "  const cb = new NativeCallback(function (a, b) {\n"
        "    this.errno = 22;\n"
        "    return Math.round(a * b);\n"
        "  }, 'int', ['int', 'double']);\n"
        "  assert(fCb(cb, 6, 7.0, errnoOut) === 42, 'NativeCallback retval');\n"
        "  assert(errnoOut.readS32() === 22, 'NativeCallback this.errno');\n"
        "\n"
        "  const fRe = new NativeFunction(Module.getGlobalExportByName('test_ffi_reentrant'),\n"
        "      'int', ['pointer', 'int']);\n"
        "  const reCb = new NativeCallback(n => (n <= 0 ? 0 : fRe(reCb, n - 1)), 'int', ['int']);\n"
        "  assert(fRe(reCb, 5) === 6, 're-entrant C->JS->C->JS');\n"
        "\n"
        "  const badCb = new NativeCallback(() => { throw new Error('CB_EXPLODED'); }, 'int', ['int', 'double']);\n"
        "  assert(fCb(badCb, 1, 2.0, errnoOut) === 0, 'throwing callback returns 0');\n"
        "\n"
        "  // 7. Zero-copy ArrayBuffer.wrap mutated by C FFI\n"
        "  const sharedPtr = ptr('0x%llx');\n"
        "  const u8 = new Uint8Array(ArrayBuffer.wrap(sharedPtr, 64));\n"
        "  assert(u8[0] === 0x33 && u8[63] === 0x33, 'initial shared mem');\n"
        "  const fMut = new NativeFunction(Module.getGlobalExportByName('test_ffi_mutate_buf'),\n"
        "      'void', ['pointer', 'size_t']);\n"
        "  fMut(sharedPtr, 64);\n"
        "  assert(u8[0] === (0x33 ^ 0x55) && u8[63] === (0x33 ^ 0x55), 'zero-copy C mutation');\n"
        "\n"
        "  // 8. Per-VM HostExt module: all types + bytes + GError + arity check\n"
        "  HostExt.markVoid();\n"
        "  assert(HostExt.boolNot(false) === true && HostExt.boolNot(true) === false, 'host bool');\n"
        "  assert(HostExt.intUint(-10, 52) === 42, 'host int/uint');\n"
        "  assert(HostExt.sumI64(int64('-5000000000'), uint64('5000000042')).toNumber() === 42, 'host i64/u64');\n"
        "  assert(HostExt.incU64(uint64('9000000000')).toString() === '9000000001', 'host u64');\n"
        "  approx(HostExt.mulNum(3.5, 4.0), 14.0, 'host double');\n"
        "  assert(HostExt.concat('foo', 'bar') === 'foo:bar', 'host take_string');\n"
        "  assert(HostExt.ptrOff(ptr('0x1000'), 16).equals(ptr('0x1010')), 'host pointer');\n"
        "  const xored = new Uint8Array(HostExt.xorBytes(new Uint8Array([0x10, 0x20, 0x30]).buffer));\n"
        "  assert(xored.length === 3 && xored[0] === 0xef && xored[2] === 0xcf, 'host bytes');\n"
        "  let apiErr = null;\n"
        "  try { HostExt.failWith('badarg'); } catch (e) { apiErr = e.message; }\n"
        "  assert(apiErr && apiErr.includes('HOST_ERR:badarg'), 'host GError');\n"
        "  mustThrow(() => HostExt.concat('only-one'), 'host arity');\n"
        "\n"
        "  // 9. UnixInputStream & UnixOutputStream: autoClose=true, autoClose=false, EPIPE partialSize\n"
        "  const rx = new UnixInputStream(%d, { autoClose: true });\n"
        "  const tx = new UnixOutputStream(%d, { autoClose: true });\n"
        "  const msg = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]);\n"
        "  const [w1, r1] = await Promise.all([tx.writeAll(msg.buffer), rx.readAll(8)]);\n"
        "  assert(w1 === 8 && new Uint8Array(r1)[7] === 8, 'UnixStream writeAll/readAll');\n"
        "  const mptr = Memory.alloc(4); mptr.writeByteArray([9, 8, 7, 6]);\n"
        "  const [w2, r2] = await Promise.all([tx.writeMemoryRegion(mptr, 4), rx.readAll(4)]);\n"
        "  assert(w2 === 4 && new Uint8Array(r2)[0] === 9 && new Uint8Array(r2)[3] === 6, 'UnixStream writeMemoryRegion');\n"
        "  await tx.writeAll([0xaa, 0xbb]);\n"
        "  await tx.close();\n"
        "  let partial = null;\n"
        "  try { await rx.readAll(10); } catch (e) { partial = new Uint8Array(e.partialData); }\n"
        "  assert(partial !== null && partial.length === 2 && partial[0] === 0xaa, 'UnixStream EOF partialData');\n"
        "  await rx.close();\n"
        "\n"
        "  const keepTx = new UnixOutputStream(%d, { autoClose: false });\n"
        "  await keepTx.writeAll([0x41, 0x42]);\n"
        "  await keepTx.close();\n"
        "  const keepRx = new UnixInputStream(%d, { autoClose: false });\n"
        "  const kr = new Uint8Array(await keepRx.readAll(2));\n"
        "  assert(kr[0] === 0x41 && kr[1] === 0x42, 'autoClose:false read');\n"
        "  await keepRx.close();\n"
        "\n"
        "  const brokenTx = new UnixOutputStream(%d, { autoClose: true });\n"
        "  let brokenErr = null;\n"
        "  try { await brokenTx.writeAll([1, 2, 3, 4]); } catch (e) { brokenErr = e; }\n"
        "  assert(brokenErr !== null && brokenErr.partialSize === 0, 'broken pipe partialSize');\n"
        "  await brokenTx.close();\n"
        "\n"
        "  // 10. Socket.type, localAddress, peerAddress on real TCP & bound Unix FDs\n"
        "  assert(Socket.type(%d) === 'tcp', 'tcp_cli type');\n"
        "  const loc = Socket.localAddress(%d);\n"
        "  const peer = Socket.peerAddress(%d);\n"
        "  assert(loc && loc.ip === '127.0.0.1' && loc.port > 0, 'tcp localAddress');\n"
        "  assert(peer && peer.ip === '127.0.0.1' && peer.port === %d, 'tcp peerAddress');\n"
        "  assert(Socket.type(%d) === 'unix:dgram', 'unix_fd type');\n"
        "  const uloc = Socket.localAddress(%d);\n"
        "  assert(uloc && uloc.path === '%s', 'unix localAddress path: ' + JSON.stringify(uloc));\n"
        "\n"
        "  // 11. Real Process.sdNotify over Unix DGRAM NOTIFY_SOCKET\n"
        "  assert(Process.sdNotify('READY=1\\nSTATUS=gqjs-ok') === true, 'sdNotify');\n"
        "\n"
        "  HostExt.reportDone('HOST_FFI_INTEROP_ALL_OK');\n"
        "})();\n",
        (unsigned long long)(uintptr_t)g_shared_buf,
        pipe_auto[0], pipe_auto[1],
        pipe_keep[1], pipe_keep[0],
        pipe_broken[1],
        tcp_cli, tcp_cli, tcp_cli, tcp_port,
        unix_fd, unix_fd, unix_path);

    g_assert_true(gum_qjs_vm_exec(vm, src, "ffi_host.js", &err));
    g_assert_no_error(err);

    gum_qjs_vm_run(vm, TRUE);
    g_assert_true(st.done);

    g_assert_cmpstr(st.result, ==, "HOST_FFI_INTEROP_ALL_OK");
    /* Exactly 1 error expected: from the intentionally throwing NativeCallback `badCb` */
    g_assert_cmpint(st.error_count, ==, 1);
    g_assert_nonnull(strstr(st.last_error, "CB_EXPLODED"));
    g_assert_true(g_void_api_called);
    g_assert_cmpuint(g_shared_buf[0], ==, (uint8_t)(0x33 ^ 0x55));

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
    GumQjsVm *vm2 = gum_qjs_vm_new_for_context(ctx, &err);
    g_assert_no_error(err);
    GVariant *iso = gum_qjs_vm_eval(vm2, "typeof HostExt === 'undefined'", "iso.js", &err);
    g_assert_no_error(err);
    g_assert_nonnull(iso);
    g_assert_true(g_variant_get_boolean(iso));
    g_variant_unref(iso);
    gum_qjs_vm_close(vm2);

    gum_qjs_vm_close(vm);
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
    gum_deinit_embedded();

    printf("PASS [test_host_ffi_interop] all FFI, re-entrant/throwing cb, per-VM HostExt, UnixStream, Socket fd & sdNotify checks\n");
    return 0;
}
