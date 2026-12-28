/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 01: Native loadable .so addon using GumQuickModuleDef (4-phase Context-Aware)
 *
 * Demonstrates replacing raw FFI with a type-safe C .so module that exports:
 *  - Sync C helpers using GumQuickCall (`add`, `fnv1a`)
 *  - An async GumQuickPromise operation attached to the VM's GMainContext
 *  - A first-class 4-phase native class (`DeviceChannel`) supporting ES6 subclasses
 *  - Full per-VM state isolation & 4-phase teardown (init/flush/dispose/finalize)
 *
 * Build standalone (after `meson install`):
 *   gcc -shared -fPIC examples/01_native_addon.c $(pkg-config --cflags --libs gumqjs) \
 *       -o "native_addon$(pkg-config --variable=ext_suffix gumqjs)"
 */

#include <gumquick.h>

#include <string.h>

typedef struct {
    GumQuickVm *vm;
    JSClassID channel_class_id;
    GPtrArray *pending_sources;
    gint active_ops;
} AddonState;

typedef struct {
    gchar *name;
    gdouble sum;
    gint count;
    gboolean closed;
} DeviceChannel;

typedef struct {
    AddonState *state;
    GumQuickPromise *promise;
    GSource *source;
    gchar *channel;
} SensorReadJob;

static void channel_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    DeviceChannel *ch = JS_GetOpaque(val, JS_GetClassID(val));
    if (ch == NULL)
        return;
    g_free(ch->name);
    g_free(ch);
}

static const JSClassDef k_channel_class_def = {
    .class_name = "DeviceChannel",
    .finalizer = channel_finalizer,
};

static JSValue channel_ctor(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    const gchar *name = NULL;
    if (!gum_quick_call_parse_args(call, "s", &name))
        return JS_EXCEPTION;

    JSValue obj = gum_quick_call_new_instance(call, st->channel_class_id);
    if (JS_IsException(obj))
        return JS_EXCEPTION;

    DeviceChannel *ch = g_new0(DeviceChannel, 1);
    ch->name = g_strdup(name);
    JS_SetOpaque(obj, ch);
    return obj;
}

static JSValue channel_push(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    DeviceChannel *ch = NULL;
    gdouble sample = 0.0;

    if (!gum_quick_vm_unwrap(call->vm, call->this_val, st->channel_class_id, (gpointer *)&ch))
        return JS_EXCEPTION;
    if (ch->closed)
        return gum_quick_call_throw(call, "channel '%s' is closed", ch->name);
    if (!gum_quick_call_parse_args(call, "n", &sample))
        return JS_EXCEPTION;

    ch->sum += sample;
    ch->count++;
    return JS_NewInt32(call->ctx, ch->count);
}

static JSValue channel_stats(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    DeviceChannel *ch = NULL;

    if (!gum_quick_vm_unwrap(call->vm, call->this_val, st->channel_class_id, (gpointer *)&ch))
        return JS_EXCEPTION;

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(ch->name));
    g_variant_builder_add(&b, "{sv}", "count", g_variant_new_int32(ch->count));
    g_variant_builder_add(&b, "{sv}", "avg",
                          g_variant_new_double(ch->count > 0 ? ch->sum / ch->count : 0.0));
    g_variant_builder_add(&b, "{sv}", "closed", g_variant_new_boolean(ch->closed));
    return gum_quick_variant_take_to_js(call->ctx, g_variant_builder_end(&b));
}

static JSValue channel_close(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    DeviceChannel *ch = NULL;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, st->channel_class_id, (gpointer *)&ch))
        return JS_EXCEPTION;
    ch->closed = TRUE;
    return JS_UNDEFINED;
}

static const GumQuickFuncDef k_channel_methods[] = {
    { "push",  channel_push,  1 },
    { "stats", channel_stats, 0 },
    { "close", channel_close, 0 },
    { NULL, NULL, 0 }
};

static JSValue addon_add(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint64 a = 0, b = 0, sum = 0;
    if (!gum_quick_call_parse_args(call, "qq", &a, &b))
        return JS_EXCEPTION;
    if (__builtin_add_overflow(a, b, &sum))
        return gum_quick_call_throw(call, "64-bit signed integer overflow");
    return gum_quick_variant_take_to_js(call->ctx, g_variant_new_int64(sum));
}

static JSValue addon_fnv1a(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GBytes *bytes = NULL;
    if (!gum_quick_call_parse_args(call, "B~", &bytes))
        return JS_EXCEPTION;

    gsize len = 0;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    guint32 h = 2166136261u;
    for (gsize i = 0; i < len; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return JS_NewUint32(call->ctx, h);
}

static void sensor_job_free(gpointer ud) {
    SensorReadJob *job = ud;
    if (job->state != NULL && job->source != NULL) {
        g_ptr_array_remove_fast(job->state->pending_sources, job->source);
        job->state->active_ops--;
    }
    g_clear_pointer(&job->promise, gum_quick_promise_unref);
    g_free(job->channel);
    g_free(job);
}

static gboolean sensor_job_complete(gpointer ud) {
    SensorReadJob *job = ud;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "channel", g_variant_new_string(job->channel));
    g_variant_builder_add(&b, "{sv}", "celsius", g_variant_new_double(36.75));
    gum_quick_promise_resolve(job->promise, g_variant_builder_end(&b));
    return G_SOURCE_REMOVE;
}

static JSValue addon_read_sensor_async(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    const gchar *channel = NULL;
    guint delay_ms = 5;

    if (!gum_quick_call_parse_args(call, "s|u", &channel, &delay_ms))
        return JS_EXCEPTION;

    GumQuickPromise *promise = NULL;
    JSValue js_promise = gum_quick_call_new_promise(call, &promise);
    if (JS_IsException(js_promise))
        return JS_EXCEPTION;

    SensorReadJob *job = g_new0(SensorReadJob, 1);
    job->state = st;
    job->promise = promise;
    job->channel = g_strdup(channel);

    GSource *src = g_timeout_source_new(delay_ms);
    job->source = src;
    g_ptr_array_add(st->pending_sources, g_source_ref(src));
    st->active_ops++;
    g_source_set_callback(src, sensor_job_complete, job, sensor_job_free);
    g_source_attach(src, gum_quick_vm_get_context(call->vm));
    g_source_unref(src);
    return js_promise;
}

static const GumQuickFuncDef k_addon_funcs[] = {
    { "add",             addon_add,               2 },
    { "fnv1a",           addon_fnv1a,             1 },
    { "readSensorAsync", addon_read_sensor_async, 1 },
    { NULL, NULL, 0 }
};

static gboolean addon_init(GumQuickVm *vm, JSContext *ctx, JSValue exports,
                           gpointer *out_user_data, GError **error) {
    (void)error;
    AddonState *st = g_new0(AddonState, 1);
    st->vm = vm;
    st->pending_sources = g_ptr_array_new_with_free_func((GDestroyNotify)g_source_unref);

    gum_quick_vm_define_funcs(vm, exports, k_addon_funcs, st, NULL);

    JSValue proto = JS_UNDEFINED;
    gum_quick_vm_create_class(vm, &k_channel_class_def, &st->channel_class_id, &proto);
    gum_quick_vm_define_funcs(vm, proto, k_channel_methods, st, NULL);

    JSValue ctor = gum_quick_vm_new_constructor(vm, "DeviceChannel",
                                                channel_ctor, 1, proto, st);
    if (JS_IsException(ctor) ||
        JS_DefinePropertyValueStr(ctx, exports, "DeviceChannel", ctor, JS_PROP_C_W_E) < 0) {
        g_clear_pointer(&st->pending_sources, g_ptr_array_unref);
        g_free(st);
        return FALSE;
    }

    *out_user_data = st;
    return TRUE;
}

static void addon_flush(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    AddonState *st = ud;
    while (st->pending_sources->len > 0) {
        GSource *src = g_ptr_array_index(st->pending_sources, st->pending_sources->len - 1);
        g_source_destroy(src);
    }
}

static void addon_finalize(gpointer ud) {
    AddonState *st = ud;
    g_clear_pointer(&st->pending_sources, g_ptr_array_unref);
    g_free(st);
}

static gboolean addon_has_pending_activity(gpointer ud) {
    AddonState *st = ud;
    return st->active_ops > 0;
}

static const gchar * const k_addon_exports[] = {
    "add", "fnv1a", "readSensorAsync", "DeviceChannel", NULL
};

static const GumQuickModuleDef k_native_addon_def = {
    .abi_version = GUM_QUICK_MODULE_ABI_VERSION,
    .name = "native_addon",
    .init = addon_init,
    .flush = addon_flush,
    .finalize = addon_finalize,
    .has_pending_activity = addon_has_pending_activity,
    .export_names = k_addon_exports,
};

GUM_QUICK_MODULE_DEFINE(k_native_addon_def)
