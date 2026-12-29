/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 01: Native loadable .so addon using GumQuickModuleDef (Context-Aware)
 *
 * Demonstrates replacing raw FFI with a type-safe C .so module that exports:
 *  - Sync C helpers using GumQuickCall (`add`, `fnv1a`)
 *  - A GSource-driven cancellable async Promise (`readSensorAsync`) via
 *    `gum_quick_promise_attach_source()` with zero manual flush/activity tracking
 *  - A first-class GumQuickResource native class (`DeviceChannel`) supporting
 *    ES6 subclasses, serialized GLib GTask thread-pool work (`sampleAsync`),
 *    and draining async `close()`
 *
 * Build standalone (after `meson install`):
 *   gcc -shared -fPIC examples/01_native_addon.c $(pkg-config --cflags --libs gumqjs) \
 *       -o "native_addon$(pkg-config --variable=ext_suffix gumqjs)"
 */

#include <gumquick.h>

#include <math.h>
#include <string.h>

typedef struct {
    GumQuickVm *vm;
    JSClassID channel_class_id;
} AddonState;

typedef struct {
    gchar *name;
    gdouble sum;
    gint count;
} DeviceChannel;

typedef struct {
    gdouble sample;
    guint delay_ms;
} SampleWork;

static void channel_destroy(gpointer handle) {
    DeviceChannel *ch = handle;
    g_free(ch->name);
    g_free(ch);
}

static const GumQuickResourceOps k_channel_ops = {
    .destroy = channel_destroy,
};

static const JSClassDef k_channel_class_def = {
    .class_name = "DeviceChannel",
    .finalizer = gum_quick_resource_finalizer,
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
    gum_quick_resource_new(call->vm, obj, ch, &k_channel_ops, NULL,
                           GUM_QUICK_RESOURCE_FLAG_SERIALIZED);
    return obj;
}

static JSValue channel_push(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    DeviceChannel *ch = NULL;
    gdouble sample = 0.0;

    if (!gum_quick_call_unwrap_resource(call, st->channel_class_id, TRUE, NULL, (gpointer *)&ch))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "n", &sample))
        return JS_EXCEPTION;

    ch->sum += sample;
    ch->count++;
    return JS_NewInt32(call->ctx, ch->count);
}

static gboolean channel_sample_work(gpointer handle, gpointer task_data,
                                    GCancellable *cancellable, GError **error) {
    SampleWork *w = task_data;
    guint elapsed = 0;

    (void)handle;
    /* Demonstrate business error returned from GTask worker thread -> rejected Promise. */
    if (!isfinite(w->sample) || w->sample < 0.0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "sample must be a finite non-negative number (got %g)", w->sample);
        return FALSE;
    }

    /* Blocking hardware read runs on GLib's thread pool without blocking JS. */
    while (elapsed < w->delay_ms) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error))
            return FALSE;
        guint step = MIN(5u, w->delay_ms - elapsed);
        g_usleep((gulong)step * 1000ul);
        elapsed += step;
    }

    return TRUE;
}

static JSValue channel_sample_finish(JSContext *ctx, gpointer handle,
                                     gpointer task_data, GError **error) {
    DeviceChannel *ch = handle;
    SampleWork *w = task_data;

    /* Runs on the JS thread ONLY when work_fn returned TRUE and VM is live.
     * Setting *error rejects the Promise (return value is ignored & freed);
     * returning JS_EXCEPTION also rejects with the thrown JS error. */
    if (w->sample > 1000.0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    "sample %g exceeds channel limit 1000", w->sample);
        return JS_UNDEFINED;
    }

    ch->sum += w->sample;
    ch->count++;
    return JS_NewInt32(ctx, ch->count);
}

static JSValue channel_sample_async(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    GumQuickResource *res = NULL;
    gdouble sample = 0.0;
    guint delay_ms = 5;
    JSValueConst opts = JS_UNDEFINED;

    if (!gum_quick_call_unwrap_resource(call, st->channel_class_id, TRUE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    if (!gum_quick_call_parse_args(call, "n|uv", &sample, &delay_ms, &opts))
        return gum_quick_call_reject_exception(call);

    SampleWork *w = g_new0(SampleWork, 1);
    w->sample = sample;
    w->delay_ms = delay_ms;
    return gum_quick_call_run_in_thread(call, res, opts, w, g_free,
                                        channel_sample_work, channel_sample_finish);
}

static JSValue channel_stats(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    GumQuickResource *res = NULL;
    DeviceChannel *ch = NULL;

    if (!gum_quick_call_unwrap_resource(call, st->channel_class_id, FALSE, &res, (gpointer *)&ch))
        return JS_EXCEPTION;

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(ch->name));
    g_variant_builder_add(&b, "{sv}", "count", g_variant_new_int32(ch->count));
    g_variant_builder_add(&b, "{sv}", "avg",
                          g_variant_new_double(ch->count > 0 ? ch->sum / ch->count : 0.0));
    g_variant_builder_add(&b, "{sv}", "closed",
                          g_variant_new_boolean(!gum_quick_resource_is_open(res)));
    return gum_quick_variant_take_to_js(call->ctx, g_variant_builder_end(&b));
}

static JSValue channel_close(GumQuickCall *call, gpointer ud) {
    AddonState *st = ud;
    GumQuickResource *res = NULL;
    if (!gum_quick_call_unwrap_resource(call, st->channel_class_id, FALSE, &res, NULL))
        return gum_quick_call_reject_exception(call);
    return gum_quick_call_close_resource_async(call, res, JS_UNDEFINED);
}

static const GumQuickFuncDef k_channel_methods[] = {
    { "push",        channel_push,         1 },
    { "sampleAsync", channel_sample_async, 1 },
    { "stats",       channel_stats,        0 },
    { "close",       channel_close,        0 },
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

static gboolean sensor_job_complete(gpointer ud) {
    GumQuickPromise *promise = ud;
    const gchar *channel = gum_quick_promise_get_user_data(promise);

    /* Demonstrate structured GError rejection (preserves err.code='ENOENT' & err.domain). */
    if (channel[0] == '\0' || g_strcmp0(channel, "offline") == 0) {
        GError *err = g_error_new(G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                  "sensor channel '%s' is offline", channel);
        gum_quick_promise_reject(promise, err);
        g_error_free(err);
        return G_SOURCE_REMOVE;
    }

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "channel", g_variant_new_string(channel));
    g_variant_builder_add(&b, "{sv}", "celsius", g_variant_new_double(36.75));
    gum_quick_promise_resolve(promise, g_variant_builder_end(&b));
    return G_SOURCE_REMOVE;
}

static JSValue addon_read_sensor_async(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *channel = NULL;
    guint delay_ms = 5;
    JSValueConst opts = JS_UNDEFINED;

    if (!gum_quick_call_parse_args(call, "s|uv", &channel, &delay_ms, &opts))
        return gum_quick_call_reject_exception(call);

    GumQuickPromise *promise = NULL;
    JSValue js_promise = gum_quick_call_new_promise_full(
        call, NULL, opts, GUM_QUICK_PROMISE_FLAG_NONE, &promise);
    if (promise == NULL)
        return js_promise;

    gum_quick_promise_set_user_data(promise, g_strdup(channel), g_free);

    GSource *src = g_timeout_source_new(delay_ms);
    g_source_set_callback(src, sensor_job_complete, promise,
                          (GDestroyNotify)gum_quick_promise_unref);
    gum_quick_promise_attach_source(promise, src);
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

    gum_quick_vm_define_funcs(vm, exports, k_addon_funcs, st, NULL);

    JSValue proto = JS_UNDEFINED;
    gum_quick_vm_create_class(vm, &k_channel_class_def, &st->channel_class_id, &proto);
    gum_quick_vm_define_funcs(vm, proto, k_channel_methods, st, NULL);

    JSValue ctor = gum_quick_vm_new_constructor(vm, "DeviceChannel",
                                                channel_ctor, 1, proto, st);
    if (JS_IsException(ctor) ||
        JS_DefinePropertyValueStr(ctx, exports, "DeviceChannel", ctor, JS_PROP_C_W_E) < 0) {
        g_free(st);
        return FALSE;
    }

    *out_user_data = st;
    return TRUE;
}

static void addon_finalize(gpointer ud) {
    g_free(ud);
}

static const gchar * const k_addon_exports[] = {
    "add", "fnv1a", "readSensorAsync", "DeviceChannel", NULL
};

static const GumQuickModuleDef k_native_addon_def = {
    .abi_version = GUM_QUICK_MODULE_ABI_VERSION,
    .name = "native_addon",
    .init = addon_init,
    .finalize = addon_finalize,
    .export_names = k_addon_exports,
};

GUM_QUICK_MODULE_DEFINE(k_native_addon_def)
