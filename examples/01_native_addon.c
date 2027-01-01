/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 01: Native loadable .so addon using declarative GumQuickModuleDef & GumQuickClassDef
 *
 * Build standalone (after `meson install`):
 *   gcc -shared -fPIC examples/01_native_addon.c $(pkg-config --cflags --libs gumqjs) \
 *       -o "native_addon$(pkg-config --variable=ext_suffix gumqjs)"
 */

#include <gumquick.h>

#include <math.h>
#include <string.h>

typedef struct {
    gchar *name;
    gdouble sum;
    gint count;
} DeviceChannel;

typedef struct {
    gdouble sample;
    guint delay_ms;
} SampleWork;

static const GumQuickClassDef k_channel_class;

static void channel_destroy(gpointer handle) {
    DeviceChannel *ch = handle;
    g_free(ch->name);
    g_free(ch);
}

static const GumQuickResourceOps k_channel_ops = {
    .destroy = channel_destroy,
};

static JSValue channel_ctor(GumQuickCall *call, gpointer ud) {
    (void)ud;
    const gchar *name = NULL;
    if (!gum_quick_call_parse_args(call, "s", &name))
        return JS_EXCEPTION;

    DeviceChannel *ch = g_new0(DeviceChannel, 1);
    ch->name = g_strdup(name);
    return gum_quick_call_new_resource(call, &k_channel_class, ch, NULL, NULL);
}

static JSValue channel_push(GumQuickCall *call, gpointer ud) {
    (void)ud;
    DeviceChannel *ch = NULL;
    gdouble sample = 0.0;

    if (!gum_quick_call_unwrap_resource(call, &k_channel_class, TRUE, NULL, (gpointer *)&ch))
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
    if (!isfinite(w->sample) || w->sample < 0.0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "sample must be a finite non-negative number (got %g)", w->sample);
        return FALSE;
    }

    while (elapsed < w->delay_ms) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error))
            return FALSE;
        guint step = MIN(5u, w->delay_ms - elapsed);
        g_usleep((gulong)step * 1000ul);
        elapsed += step;
    }

    return TRUE;
}

static JSValue channel_sample_finish(GumQuickPromise *promise, JSContext *ctx,
                                     gpointer handle, gpointer task_data) {
    DeviceChannel *ch = handle;
    SampleWork *w = task_data;

    (void)promise;
    if (w->sample > 1000.0) {
        GError *err = g_error_new(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                  "sample %g exceeds channel limit 1000", w->sample);
        return gum_quick_throw_error(ctx, &err);
    }

    ch->sum += w->sample;
    ch->count++;
    return JS_NewInt32(ctx, ch->count);
}

static JSValue channel_sample_async(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    gdouble sample = 0.0;
    guint delay_ms = 5;
    JSValueConst opts = JS_UNDEFINED;

    if (!gum_quick_call_unwrap_resource(call, &k_channel_class, TRUE, &res, NULL))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "n|uv", &sample, &delay_ms, &opts))
        return JS_EXCEPTION;

    SampleWork *w = g_new0(SampleWork, 1);
    w->sample = sample;
    w->delay_ms = delay_ms;
    const GumQuickPromiseOptions popts = {
        .resource = res,
        .js_options = &opts,
    };
    return gum_quick_call_run_in_thread(call, &popts, w, g_free,
                                        channel_sample_work, channel_sample_finish);
}

static JSValue channel_stats(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickResource *res = NULL;
    DeviceChannel *ch = NULL;

    if (!gum_quick_call_unwrap_resource(call, &k_channel_class, FALSE, &res, (gpointer *)&ch))
        return JS_EXCEPTION;

    g_auto(GumQuickJsVal) obj = gum_quick_js_val_new(call->ctx, JS_NewObject(call->ctx));
    if (JS_IsException(obj.val))
        return JS_EXCEPTION;

    JSValue name_val = JS_NewString(call->ctx, ch->name);
    if (JS_IsException(name_val) ||
        JS_SetPropertyStr(call->ctx, obj.val, "name", name_val) < 0 ||
        JS_SetPropertyStr(call->ctx, obj.val, "count", JS_NewInt32(call->ctx, ch->count)) < 0 ||
        JS_SetPropertyStr(call->ctx, obj.val, "avg",
            JS_NewFloat64(call->ctx, ch->count > 0 ? ch->sum / ch->count : 0.0)) < 0 ||
        JS_SetPropertyStr(call->ctx, obj.val, "closed",
            JS_NewBool(call->ctx, !gum_quick_resource_is_open(res))) < 0)
        return JS_EXCEPTION;

    return gum_quick_js_val_steal(&obj);
}

static const GumQuickFuncDef k_channel_methods[] = {
    GUM_QUICK_FUNC("push",              channel_push,         1),
    GUM_QUICK_ASYNC_FUNC("sampleAsync", channel_sample_async, 1),
    GUM_QUICK_FUNC("stats",             channel_stats,        0),
    GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef k_channel_class = {
    .name = "DeviceChannel",
    .ctor = channel_ctor,
    .ctor_length = 1,
    .flags = GUM_QUICK_CLASS_FLAG_AUTO_ASYNC_CLOSE,
    .resource_ops = &k_channel_ops,
    .resource_flags = GUM_QUICK_RESOURCE_FLAG_SERIALIZED,
    .methods = k_channel_methods,
};

static JSValue addon_add(GumQuickCall *call, gpointer ud) {
    (void)ud;
    gint64 a = 0, b = 0, sum = 0;
    if (!gum_quick_call_parse_args(call, "qq", &a, &b))
        return JS_EXCEPTION;
    if (__builtin_add_overflow(a, b, &sum))
        return gum_quick_call_throw(call, "64-bit signed integer overflow");
    return gum_quick_variant_to_js(call->ctx, g_variant_new_int64(sum));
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

static gboolean sensor_job_complete(GumQuickPromise *promise, JSContext *ctx,
                                    gpointer ud) {
    const gchar *channel = ud;
    (void)ctx;

    if (channel[0] == '\0' || g_strcmp0(channel, "offline") == 0) {
        GError *err = g_error_new(G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                  "sensor channel '%s' is offline", channel);
        gum_quick_promise_reject_take_error(promise, &err);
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
        return JS_EXCEPTION;

    const GumQuickPromiseOptions popts = { .js_options = &opts };
    return gum_quick_call_watch_source(call, &popts, g_timeout_source_new(delay_ms),
                                       sensor_job_complete, g_strdup(channel), g_free);
}

static const GumQuickFuncDef k_addon_funcs[] = {
    GUM_QUICK_FUNC("add",                   addon_add,               2),
    GUM_QUICK_FUNC("fnv1a",                 addon_fnv1a,             1),
    GUM_QUICK_ASYNC_FUNC("readSensorAsync", addon_read_sensor_async, 1),
    GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef * const k_addon_classes[] = {
    &k_channel_class,
    NULL,
};

static const GumQuickModuleDef k_native_addon_def = {
    .abi_version = GUM_QUICK_MODULE_ABI_VERSION,
    .name = "native_addon",
    .funcs = k_addon_funcs,
    .classes = k_addon_classes,
};

GUM_QUICK_MODULE_DEFINE(k_native_addon_def)
