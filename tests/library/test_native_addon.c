/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Test helper .so compiled in 4 variants via -DTEST_ADDON_MODE:
 *   0: full 4-phase Context-Aware addon with lifecycle counters & native class
 *   1: bad ABI version (999)
 *   2: missing gum_quick_module_descriptor symbol
 *   3: init() returns FALSE with GError
 */

#include <gumquick.h>

#ifndef TEST_ADDON_MODE
# define TEST_ADDON_MODE 0
#endif

#ifndef TEST_ADDON_NAME
# define TEST_ADDON_NAME "test_addon_ok"
#endif

#if TEST_ADDON_MODE == 0

static gint g_init_count = 0;
static gint g_flush_count = 0;
static gint g_dispose_count = 0;
static gint g_finalize_count = 0;
static gint g_next_instance_id = 0;

GUM_API void test_addon_get_counts(gint *inits, gint *flushes,
                                   gint *disposes, gint *finalizes) {
    if (inits) *inits = g_atomic_int_get(&g_init_count);
    if (flushes) *flushes = g_atomic_int_get(&g_flush_count);
    if (disposes) *disposes = g_atomic_int_get(&g_dispose_count);
    if (finalizes) *finalizes = g_atomic_int_get(&g_finalize_count);
}

typedef struct {
    gint instance_id;
    gint counter;
    JSClassID box_class_id;
    GSource *pending_timer;
    GumQuickPromise *pending_promise;
} TestAddonState;

typedef struct {
    gint value;
} TestBox;

static void box_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    TestBox *b = JS_GetOpaque(val, JS_GetClassID(val));
    g_free(b);
}

static const JSClassDef k_box_def = {
    .class_name = "Box",
    .finalizer = box_finalizer,
};

static JSValue box_ctor(GumQuickCall *call, gpointer ud) {
    TestAddonState *st = ud;
    gint v = 0;
    if (!gum_quick_call_parse_args(call, "i", &v))
        return JS_EXCEPTION;
    JSValue obj = gum_quick_call_new_instance(call, st->box_class_id);
    if (JS_IsException(obj))
        return JS_EXCEPTION;
    TestBox *b = g_new0(TestBox, 1);
    b->value = v;
    JS_SetOpaque(obj, b);
    return obj;
}

static JSValue box_get(GumQuickCall *call, gpointer ud) {
    TestAddonState *st = ud;
    TestBox *b = NULL;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, st->box_class_id, (gpointer *)&b))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, b->value);
}

static const GumQuickFuncDef k_box_methods[] = {
    { "get", box_get, 0 },
    { NULL, NULL, 0 }
};

static JSValue fn_instance_id(GumQuickCall *call, gpointer ud) {
    TestAddonState *st = ud;
    return JS_NewInt32(call->ctx, st->instance_id);
}

static JSValue fn_bump(GumQuickCall *call, gpointer ud) {
    TestAddonState *st = ud;
    gint delta = 1;
    if (!gum_quick_call_parse_args(call, "|i", &delta))
        return JS_EXCEPTION;
    st->counter += delta;
    return JS_NewInt32(call->ctx, st->counter);
}

static gboolean on_pending_timer(gpointer ud) {
    TestAddonState *st = ud;
    GumQuickPromise *p = g_steal_pointer(&st->pending_promise);
    g_clear_pointer(&st->pending_timer, g_source_unref);
    if (p != NULL) {
        gum_quick_promise_resolve(p, g_variant_new_string("TIMER_DONE"));
        gum_quick_promise_unref(p);
    }
    return G_SOURCE_REMOVE;
}

static JSValue fn_start_pending(GumQuickCall *call, gpointer ud) {
    TestAddonState *st = ud;
    guint ms = 10000;
    if (!gum_quick_call_parse_args(call, "|u", &ms))
        return JS_EXCEPTION;

    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, &p);
    if (JS_IsException(ret))
        return JS_EXCEPTION;

    if (st->pending_timer != NULL) {
        g_source_destroy(st->pending_timer);
        g_clear_pointer(&st->pending_timer, g_source_unref);
    }
    g_clear_pointer(&st->pending_promise, gum_quick_promise_unref);

    st->pending_promise = p;
    st->pending_timer = g_timeout_source_new(ms);
    g_source_set_callback(st->pending_timer, on_pending_timer, st, NULL);
    g_source_attach(st->pending_timer, gum_quick_vm_get_context(call->vm));
    return ret;
}

static const GumQuickFuncDef k_funcs[] = {
    { "instanceId",   fn_instance_id,   0 },
    { "bump",         fn_bump,          0 },
    { "startPending", fn_start_pending, 0 },
    { NULL, NULL, 0 }
};

static gboolean addon_init(GumQuickVm *vm, JSContext *ctx, JSValue exports,
                           gpointer *out_user_data, GError **error) {
    (void)error;
    g_atomic_int_inc(&g_init_count);

    TestAddonState *st = g_new0(TestAddonState, 1);
    st->instance_id = g_atomic_int_add(&g_next_instance_id, 1) + 1;

    gum_quick_vm_define_funcs(vm, exports, k_funcs, st, NULL);

    JSValue proto = JS_UNDEFINED;
    gum_quick_vm_create_class(vm, &k_box_def, &st->box_class_id, &proto);
    gum_quick_vm_define_funcs(vm, proto, k_box_methods, st, NULL);
    JSValue ctor = gum_quick_vm_new_constructor(vm, "Box", box_ctor, 1, proto, st);
    JS_DefinePropertyValueStr(ctx, exports, "Box", ctor, JS_PROP_C_W_E);

    *out_user_data = st;
    return TRUE;
}

static void addon_flush(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    TestAddonState *st = ud;
    g_atomic_int_inc(&g_flush_count);
    if (st->pending_timer != NULL) {
        g_source_destroy(st->pending_timer);
        g_clear_pointer(&st->pending_timer, g_source_unref);
    }
    g_clear_pointer(&st->pending_promise, gum_quick_promise_unref);
}

static void addon_dispose(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx; (void)ud;
    g_atomic_int_inc(&g_dispose_count);
}

static void addon_finalize(gpointer ud) {
    TestAddonState *st = ud;
    g_atomic_int_inc(&g_finalize_count);
    g_free(st);
}

static gboolean addon_has_pending(gpointer ud) {
    TestAddonState *st = ud;
    return st->pending_timer != NULL;
}

static const gchar * const k_exports[] = { "instanceId", "bump", "startPending", "Box", NULL };

static const GumQuickModuleDef k_def = {
    .abi_version = GUM_QUICK_MODULE_ABI_VERSION,
    .name = TEST_ADDON_NAME,
    .init = addon_init,
    .flush = addon_flush,
    .dispose = addon_dispose,
    .finalize = addon_finalize,
    .has_pending_activity = addon_has_pending,
    .export_names = k_exports,
};

GUM_QUICK_MODULE_DEFINE(k_def)

#elif TEST_ADDON_MODE == 1

static gboolean dummy_init(GumQuickVm *vm, JSContext *ctx, JSValue exports,
                           gpointer *out_user_data, GError **error) {
    (void)vm; (void)ctx; (void)exports; (void)out_user_data; (void)error;
    return TRUE;
}

static const GumQuickModuleDef k_bad_abi_def = {
    .abi_version = 999u,
    .name = "test_addon_bad_abi",
    .init = dummy_init,
};

GUM_QUICK_MODULE_DEFINE(k_bad_abi_def)

#elif TEST_ADDON_MODE == 2

GUM_API int test_addon_not_a_gum_module(void) { return 42; }

#elif TEST_ADDON_MODE == 3

static gboolean fail_init(GumQuickVm *vm, JSContext *ctx, JSValue exports,
                          gpointer *out_user_data, GError **error) {
    (void)vm; (void)ctx; (void)exports; (void)out_user_data;
    g_set_error_literal(error, GUM_ERROR, GUM_ERROR_FAILED, "hardware probe failed");
    return FALSE;
}

GUM_QUICK_MODULE(test_addon_fail_init, fail_init)

#endif
