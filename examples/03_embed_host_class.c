/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 03: Embedding libgumqjs in a C host — unified GumQuickFuncDef,
 * 4-phase GumQuickBindingDef native C class, async Promise, GumQuickCallback,
 * and bytecode precompilation / hot-reload.
 *
 * Highlights why libgumqjs beats raw QuickJS or Lua for Linux C/C++ hosts:
 *  - Explicitly binds onto the host's GMainLoop (zero hidden threads; shares GTK/GIO loop)
 *  - One unified GumQuickFuncDef table mixes sync, JS callback, and async Promise APIs
 *  - First-class 4-phase GumQuickBindingDef creates real JS classes (`new TelemetryChannel`)
 *    sharing the exact same GumJS parse_args / unwrap / GC / keepalive primitives as built-ins
 *  - Precompile policy JS to bytecode (compile -> load_bytes) for fast cold-start & hot-reload
 *
 * Build standalone (after `meson install`):
 *   gcc examples/03_embed_host_class.c $(pkg-config --cflags --libs gumqjs) -o embed_host_class
 */

#include <gumquick.h>

#include <stdio.h>
#include <string.h>

/* ── 1. Custom 4-phase native C class: `new TelemetryChannel(name)` ──────── */

typedef struct {
    gchar *name;
    gint sample_count;
    gdouble sum;
    gint *freed_counter;
} TelemetryChannel;

typedef struct {
    JSClassID class_id;
    gboolean has_active_stream;
    gint init_calls;
    gint flush_calls;
    gint dispose_calls;
    gint finalize_calls;
    gint channels_freed;
} TelemetryBinding;

static void channel_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    TelemetryChannel *ch = JS_GetOpaque(val, JS_GetClassID(val));
    if (ch != NULL) {
        if (ch->freed_counter != NULL)
            (*ch->freed_counter)++;
        g_free(ch->name);
        g_free(ch);
    }
}

static const JSClassDef k_channel_class_def = {
    .class_name = "TelemetryChannel",
    .finalizer = channel_finalizer,
};

static JSValue channel_ctor(GumQuickCall *call, gpointer ud) {
    TelemetryBinding *b = ud;
    const gchar *name = NULL;
    if (!gum_quick_call_parse_args(call, "s", &name))
        return JS_EXCEPTION;

    JSValue obj = gum_quick_call_new_instance(call, b->class_id);
    if (JS_IsException(obj))
        return JS_EXCEPTION;

    TelemetryChannel *ch = g_new0(TelemetryChannel, 1);
    ch->name = g_strdup(name);
    ch->freed_counter = &b->channels_freed;
    JS_SetOpaque(obj, ch);
    return obj;
}

static JSValue channel_push(GumQuickCall *call, gpointer ud) {
    TelemetryBinding *b = ud;
    TelemetryChannel *ch = NULL;
    gdouble sample = 0.0;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, b->class_id, (gpointer *)&ch))
        return JS_EXCEPTION;
    if (!gum_quick_call_parse_args(call, "n", &sample))
        return JS_EXCEPTION;

    ch->sample_count++;
    ch->sum += sample;
    return JS_NewInt32(call->ctx, ch->sample_count);
}

static JSValue channel_summary(GumQuickCall *call, gpointer ud) {
    TelemetryBinding *b = ud;
    TelemetryChannel *ch = NULL;
    if (!gum_quick_vm_unwrap(call->vm, call->this_val, b->class_id, (gpointer *)&ch))
        return JS_EXCEPTION;

    GVariantDict d;
    g_variant_dict_init(&d, NULL);
    g_variant_dict_insert(&d, "name", "s", ch->name);
    g_variant_dict_insert(&d, "count", "i", ch->sample_count);
    g_variant_dict_insert(&d, "avg", "d",
                          ch->sample_count > 0 ? ch->sum / ch->sample_count : 0.0);
    return gum_quick_variant_take_to_js(call->ctx, g_variant_dict_end(&d));
}

static const GumQuickFuncDef k_channel_methods[] = {
    { "push",    channel_push,    1 },
    { "summary", channel_summary, 0 },
    { NULL, NULL, 0 }
};

static gboolean telemetry_init(GumQuickVm *vm, JSContext *ctx, JSValue global_obj,
                               gpointer ud, GError **error) {
    (void)error;
    TelemetryBinding *b = ud;
    JSValue proto = JS_UNDEFINED;

    b->init_calls++;
    gum_quick_vm_create_class(vm, &k_channel_class_def, &b->class_id, &proto);
    gum_quick_vm_define_funcs(vm, proto, k_channel_methods, b, NULL);

    JSValue ctor = gum_quick_vm_new_constructor(vm, "TelemetryChannel",
                                              channel_ctor, 1, proto, b);
    JS_DefinePropertyValueStr(ctx, global_obj, "TelemetryChannel", ctor, JS_PROP_C_W_E);
    return TRUE;
}

static void telemetry_flush(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    TelemetryBinding *b = ud;
    b->flush_calls++;
    b->has_active_stream = FALSE;
}

static void telemetry_dispose(GumQuickVm *vm, JSContext *ctx, gpointer ud) {
    (void)vm; (void)ctx;
    ((TelemetryBinding *)ud)->dispose_calls++;
}

static void telemetry_finalize(gpointer ud) {
    ((TelemetryBinding *)ud)->finalize_calls++;
}

static gboolean telemetry_has_pending(gpointer ud) {
    return ((TelemetryBinding *)ud)->has_active_stream;
}

static const GumQuickBindingDef k_telemetry_binding = {
    .name = "Telemetry",
    .init = telemetry_init,
    .flush = telemetry_flush,
    .dispose = telemetry_dispose,
    .finalize = telemetry_finalize,
    .has_pending_activity = telemetry_has_pending,
};

/* ── 2. Unified host module (`HmiHost`): sync + callback + async Promise ─── */

typedef struct {
    gint brightness;
    gboolean done;
    gchar *summary_json;
    GumQuickCallback *on_change;
    GMainLoop *loop;
} AppState;

static JSValue host_set_brightness(GumQuickCall *call, gpointer ud) {
    AppState *app = ud;
    gint val = 0;
    if (!gum_quick_call_parse_args(call, "i", &val))
        return JS_EXCEPTION;
    if (val < 0 || val > 100)
        return gum_quick_call_throw(call, "brightness %d out of [0, 100]", val);

    app->brightness = val;
    if (app->on_change != NULL) {
        GError *cb_err = NULL;
        GVariant *ignored = gum_quick_callback_call_va(app->on_change, &cb_err, "(i)", val);
        g_clear_pointer(&ignored, g_variant_unref);
        if (cb_err != NULL)
            return gum_quick_call_throw_error(call, &cb_err);
    }
    return JS_TRUE;
}

static JSValue host_on_change(GumQuickCall *call, gpointer ud) {
    AppState *app = ud;
    JSValue fn = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "F", &fn))
        return JS_EXCEPTION;
    g_clear_pointer(&app->on_change, gum_quick_callback_unref);
    app->on_change = gum_quick_call_dup_callback(call, fn);
    return JS_UNDEFINED;
}

static gboolean complete_sensor_poll(gpointer ud) {
    GumQuickPromise *promise = ud;
    gum_quick_promise_resolve(promise, g_variant_new_int32(5));
    return G_SOURCE_REMOVE;
}

static JSValue host_read_ambient_dim(GumQuickCall *call, gpointer ud) {
    (void)ud;
    GumQuickPromise *promise = NULL;
    JSValue js_promise = gum_quick_call_new_promise(call, &promise);
    if (JS_IsException(js_promise))
        return JS_EXCEPTION;

    GSource *src = g_timeout_source_new(10);
    g_source_set_callback(src, complete_sensor_poll, promise,
                          (GDestroyNotify)gum_quick_promise_unref);
    g_source_attach(src, gum_quick_vm_get_context(call->vm));
    g_source_unref(src);
    return js_promise;
}

static JSValue host_finish(GumQuickCall *call, gpointer ud) {
    AppState *app = ud;
    const gchar *report = NULL;
    if (!gum_quick_call_parse_args(call, "s", &report))
        return JS_EXCEPTION;
    g_free(app->summary_json);
    app->summary_json = g_strdup(report);
    app->done = TRUE;
    g_main_loop_quit(app->loop);
    return JS_UNDEFINED;
}

static const GumQuickFuncDef k_hmi_host[] = {
    { "setBrightness",  host_set_brightness,   1 },
    { "onChange",       host_on_change,        1 },
    { "readAmbientDim", host_read_ambient_dim, 0 },
    { "finish",         host_finish,           1 },
    { NULL, NULL, 0 }
};

static void on_js_error(const GumQuickErrorInfo *info, gpointer ud) {
    AppState *app = ud;
    fprintf(stderr, "[03_embed_host_class] JS error: %s\n",
            info->stack ? info->stack : info->message);
    g_main_loop_quit(app->loop);
}

int main(void) {
    AppState app = { .brightness = 50 };
    TelemetryBinding telemetry = { 0 };
    GMainContext *ctx = g_main_context_new();
    app.loop = g_main_loop_new(ctx, FALSE);
    GError *err = NULL;

    /* 1. Explicitly bind VM to the host's GMainLoop (zero extra threads) */
    GumQuickVm *vm = gum_quick_vm_new_for_loop(app.loop, &err);
    g_assert_no_error(err);
    gum_quick_vm_set_error_handler(vm, on_js_error, &app, NULL);

    /* 2. Register both a 4-phase native class binding AND a unified host module */
    g_assert_true(gum_quick_vm_register_binding(vm, &k_telemetry_binding, &telemetry, &err));
    gum_quick_vm_register_module(vm, "HmiHost", k_hmi_host, &app, NULL);

    /* 3. Precompile JS policy to bytecode, then load bytecode (AOT / hot-reload pattern) */
    const char *policy_src =
        "const ch = new TelemetryChannel('panel-lux');\n"
        "HmiHost.onChange(level => ch.push(level));\n"
        "globalThis.applyNightPolicy = async function (target) {\n"
        "  const dim = await HmiHost.readAmbientDim();\n"
        "  HmiHost.setBrightness(target);\n"
        "  HmiHost.setBrightness(Math.max(0, target - dim));\n"
        "  HmiHost.finish(JSON.stringify(ch.summary()));\n"
        "};\n";

    GBytes *bytecode = gum_quick_vm_compile(vm, policy_src, "night_policy.js", &err);
    g_assert_no_error(err);
    g_assert_true(gum_quick_vm_load_bytes(vm, bytecode, &err));
    g_assert_no_error(err);
    g_bytes_unref(bytecode);

    /* 4. Invoke JS async entry directly from C and drive the host GMainLoop */
    GVariant *ignored = gum_quick_vm_call_va(vm, "applyNightPolicy", &err, "(i)", 30);
    g_assert_no_error(err);
    g_clear_pointer(&ignored, g_variant_unref);

    g_main_loop_run(app.loop);

    g_assert_true(app.done);
    g_assert_cmpint(app.brightness, ==, 25);
    g_assert_nonnull(strstr(app.summary_json, "\"panel-lux\""));
    g_assert_nonnull(strstr(app.summary_json, "\"count\":2"));

    /* 5. Clean 4-phase teardown (init -> flush -> dispose -> finalize + GC cleanup) */
    gum_quick_vm_close(vm);
    g_clear_pointer(&app.on_change, gum_quick_callback_unref);

    g_assert_cmpint(telemetry.init_calls, ==, 1);
    g_assert_cmpint(telemetry.flush_calls, ==, 1);
    g_assert_cmpint(telemetry.dispose_calls, ==, 1);
    g_assert_cmpint(telemetry.finalize_calls, ==, 1);
    g_assert_cmpint(telemetry.channels_freed, ==, 1);

    printf("[03_embed_host_class] OK | brightness=%d | telemetry=%s | 4-phase lifecycle verified\n",
           app.brightness, app.summary_json);

    g_free(app.summary_json);
    g_main_loop_unref(app.loop);
    g_main_context_unref(ctx);
    return 0;
}
