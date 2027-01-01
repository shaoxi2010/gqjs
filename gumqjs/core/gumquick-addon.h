/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — Native addon, class/module ABI, Resource, Promise & GIO helpers
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_ADDON_H__
#define __GUM_QUICK_ADDON_H__

#include "gumquick-vm.h"

G_BEGIN_DECLS

typedef struct _GumQuickCall GumQuickCall;
typedef struct _GumQuickClassDef GumQuickClassDef;
typedef struct _GumQuickModuleDef GumQuickModuleDef;
typedef struct _GumQuickPromise GumQuickPromise;
typedef struct _GumQuickResource GumQuickResource;
typedef struct _GumQuickResourceOps GumQuickResourceOps;

/* ── Call Frame & Declarative Function / Property / Class / Module ABI ───── */

/* Stack frame allocated by the runtime; do not instantiate directly. */
struct _GumQuickCall
{
  GumQuickVm * vm;
  JSContext * ctx;
  JSValueConst this_val;
  int argc;
  JSValueConst * argv;
};

typedef JSValue (* GumQuickFunc) (GumQuickCall * call, gpointer user_data);

typedef enum
{
  GUM_QUICK_FUNC_FLAG_NONE  = 0,
  /* Catch thrown JS_EXCEPTION (except uncatchable termination) and return a rejected Promise. */
  GUM_QUICK_FUNC_FLAG_ASYNC = 1u << 0,
} GumQuickFuncFlags;

typedef struct
{
  const gchar * name;
  GumQuickFunc func;
  gint16 length;
  guint16 flags; /* GumQuickFuncFlags */
} GumQuickFuncDef;

#define GUM_QUICK_FUNC(name, fn, len) \
    { (name), (fn), (len), GUM_QUICK_FUNC_FLAG_NONE }
#define GUM_QUICK_ASYNC_FUNC(name, fn, len) \
    { (name), (fn), (len), GUM_QUICK_FUNC_FLAG_ASYNC }
#define GUM_QUICK_FUNC_END \
    { NULL, NULL, 0, 0 }

typedef struct
{
  const gchar * name;
  GumQuickFunc getter; /* argc == 0 */
  GumQuickFunc setter; /* NULL = read-only; argc == 1 */
} GumQuickPropDef;

#define GUM_QUICK_PROP_END \
    { NULL, NULL, NULL }

typedef enum
{
  GUM_QUICK_RESOURCE_FLAG_NONE                   = 0,
  GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN = 1u << 0,
  GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE             = 1u << 1,
  GUM_QUICK_RESOURCE_FLAG_SERIALIZED             = 1u << 2,
} GumQuickResourceFlags;

struct _GumQuickResourceOps
{
  void (* on_cancel) (gpointer handle);
  gboolean (* close_sync) (gpointer handle, GError ** error);
  void (* close_async) (GumQuickResource * res, gpointer handle);
  GDestroyNotify destroy;
};

typedef enum
{
  GUM_QUICK_CLASS_FLAG_NONE             = 0,
  /* Auto-install idempotent sync close() + [Symbol.dispose]() (requires resource_ops). */
  GUM_QUICK_CLASS_FLAG_AUTO_SYNC_CLOSE  = 1u << 0,
  /* Auto-install draining async close() -> Promise<undefined> + [Symbol.asyncDispose](). */
  GUM_QUICK_CLASS_FLAG_AUTO_ASYNC_CLOSE = 1u << 1,
} GumQuickClassFlags;

struct _GumQuickClassDef
{
  const gchar * name;
  const GumQuickClassDef * parent;          /* NULL = Object.prototype */

  GumQuickFunc ctor;                        /* NULL = non-constructible from JS */
  gint16 ctor_length;
  guint16 flags;                            /* GumQuickClassFlags */

  /* Managed resource path (when non-NULL, auto-wires resource finalizer and
   * idempotent [Symbol.dispose] / [Symbol.asyncDispose] based on flags/hooks). */
  const GumQuickResourceOps * resource_ops;
  guint32 resource_flags;                   /* default GumQuickResourceFlags */

  /* Lightweight opaque path (used when resource_ops == NULL):
   *  - Set @opaque_destroy for pure-C handles (auto-wires shared O(1) finalizer
   *    and gives gum_quick_call_new_object / gum_quick_object_wrap unconditional
   *    ownership transfer with automatic cleanup on OOM).
   *  - Leave @opaque_destroy == NULL and provide @finalizer/@gc_mark only for
   *    advanced GC-traced objects holding embedded JSValue fields. */
  GDestroyNotify opaque_destroy;
  JSClassFinalizer * finalizer;
  JSClassGCMark * gc_mark;

  const GumQuickFuncDef * methods;          /* prototype methods (NULL-terminated) */
  const GumQuickPropDef * props;            /* prototype get/set (NULL-terminated) */
  const GumQuickFuncDef * static_funcs;     /* constructor methods (NULL-terminated) */
  const GumQuickPropDef * static_props;     /* constructor get/set (NULL-terminated) */
};

/* Full 4-phase native binding protocol (mirrors bindings/).
 * Transactional lifecycle: VM takes ownership of @user_data via @finalize ONLY
 * when init() succeeds (registration returns TRUE). If init() returns FALSE or
 * the VM is already closed, flush/dispose/finalize are NOT invoked. */
typedef struct
{
  const gchar * name;
  gboolean (* init) (GumQuickVm * vm, JSContext * ctx, JSValueConst global_obj,
      gpointer user_data, GError ** error);
  void (* flush) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* dispose) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* finalize) (gpointer user_data);
  gboolean (* has_pending_activity) (gpointer user_data);
} GumQuickBindingDef;

#define GUM_QUICK_MODULE_ABI_VERSION 1u
#define GUM_QUICK_MODULE_SYMBOL      "gum_quick_module_descriptor"

struct _GumQuickModuleDef
{
  guint32 abi_version;
  const gchar * name;

  /* Declarative exports: scanned before instantiation for JS_AddModuleExport,
   * then materialized onto both default export and named ESM slots during init. */
  const GumQuickFuncDef * funcs;
  const GumQuickClassDef * const * classes; /* NULL-terminated array of ClassDef* */

  /* Optional lifecycle hooks & dynamic export supplement.
   * Transactional: @finalize runs only if init() succeeds (returns TRUE). */
  gboolean (* init) (GumQuickVm * vm, JSContext * ctx, JSValueConst exports,
      gpointer * out_user_data, GError ** error);
  void (* flush) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* dispose) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* finalize) (gpointer user_data);
  gboolean (* has_pending_activity) (gpointer user_data);
  const gchar * const * extra_exports;
};

typedef const GumQuickModuleDef * (* GumQuickModuleDescriptorFunc) (void);

#define GUM_QUICK_MODULE_DEFINE(def_symbol)                                    \
  GUM_API const GumQuickModuleDef *                                            \
  gum_quick_module_descriptor (void)                                           \
  {                                                                            \
    return &(def_symbol);                                                      \
  }

#define GUM_QUICK_MODULE(mod_name, init_fn)                                    \
  static const GumQuickModuleDef _gum_quick_module_def_##mod_name = {          \
    .abi_version = GUM_QUICK_MODULE_ABI_VERSION,                               \
    .name = #mod_name,                                                         \
    .init = (init_fn),                                                         \
  };                                                                           \
  GUM_QUICK_MODULE_DEFINE (_gum_quick_module_def_##mod_name)

/* ── Host Function, Class, Module & Binding Registration ─────────────────── */

GUM_API void gum_quick_vm_register_func (GumQuickVm * self, const gchar * name,
    GumQuickFunc func, gint length, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_register_module (GumQuickVm * self,
    const gchar * module_name, const GumQuickFuncDef * funcs, gpointer user_data,
    GDestroyNotify destroy);
/* Takes ownership of @user_data via def->finalize ONLY when registration
 * succeeds (returns TRUE). If def->init fails or @self is closed, def->finalize
 * is NOT invoked and the caller retains ownership of @user_data. */
GUM_API gboolean gum_quick_vm_register_binding (GumQuickVm * self,
    const GumQuickBindingDef * def, gpointer user_data, GError ** error);

/* Register a declarative class on @self (idempotent; auto-registers @cls->parent first)
 * and optionally expose its constructor on @target (pass JS_UNDEFINED to skip).
 * Always takes ownership of @user_data via @destroy (when non-NULL). */
GUM_API gboolean gum_quick_vm_register_class (GumQuickVm * self,
    const GumQuickClassDef * cls, JSValueConst target, gpointer user_data,
    GDestroyNotify destroy);

GUM_API void gum_quick_vm_define_funcs (GumQuickVm * self, JSValueConst target,
    const GumQuickFuncDef * funcs, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_define_props (GumQuickVm * self, JSValueConst target,
    const GumQuickPropDef * props, gpointer user_data, GDestroyNotify destroy);

/* ── Declarative Lightweight Opaque Objects (cls->resource_ops == NULL) ──── */

/* Inside a GumQuickClassDef.ctor: allocate ES6 subclass-aware JS instance and
 * attach @opaque. When cls->opaque_destroy != NULL, always takes ownership of
 * @opaque (calls cls->opaque_destroy(opaque) on OOM). */
GUM_API JSValue gum_quick_call_new_object (GumQuickCall * call,
    const GumQuickClassDef * cls, gpointer opaque);

/* Outside a ctor: wrap @opaque into a fresh instance of @cls. When
 * cls->opaque_destroy != NULL, always takes ownership of @opaque on OOM. */
GUM_API JSValue gum_quick_object_wrap (GumQuickVm * vm,
    const GumQuickClassDef * cls, gpointer opaque);

GUM_API gboolean gum_quick_call_unwrap_object (GumQuickCall * call,
    const GumQuickClassDef * cls, gpointer * out_opaque);
GUM_API gboolean gum_quick_object_unwrap (GumQuickVm * vm, JSValueConst val,
    const GumQuickClassDef * cls, gpointer * out_opaque);

/* ── Argument Parsing, Zero-Copy BytesView, Options & Semantic Errors ────── */

/* Zero-copy read-only view extracted by parse_args 'y'/'y?' (extracted after all
 * JS-reentrant coercions finish; for empty buffers data == "" and size == 0;
 * for 'y?' omitted/null data == NULL and size == 0; borrow valid only for the
 * current synchronous C frame before re-entering JS). */
typedef struct
{
  const guint8 * data;
  gsize size;
} GumQuickBytesView;

GUM_API gboolean gum_quick_bytes_view_get (JSContext * ctx, JSValueConst val,
    GumQuickBytesView * out_view);

/*
 * Parse JS arguments using the unified GumJS format grammar (all extracted
 * values are frame-borrowed by @call and auto-freed when the C callback returns):
 *   i (gint*), u (guint*), q/q~ (gint64*), Q/Q~ (guint64*), z (gssize*),
 *   Z (gsize*), n (gdouble*), t (gboolean*), s/s? (const char**),
 *   y/y? (GumQuickBytesView* — zero-copy, post-coercion safe),
 *   B/B~/B? (GBytes**), G/G? (GVariant**), O/O? (JSValueConst*),
 *   A/A? (JSValueConst*), V/V? (JSValueConst*), v (JSValueConst*),
 *   F/F?/F{a,b?} (JSValueConst*), | (optional split).
 */
GUM_API gboolean gum_quick_call_parse_args (GumQuickCall * call,
    const gchar * format, ...);
/* Validate @options_val (undefined / null / AbortSignal / plain options object),
 * stash cancel spec inside @call for automatic cleanup on early error return
 * (or automatic consumption by the next Promise/GIO/Thread helper on @call),
 * and set @out_plain_opts to @options_val if it is a plain object else JS_UNDEFINED. */
GUM_API gboolean gum_quick_call_parse_options (GumQuickCall * call,
    JSValueConst options_val, JSValueConst * out_plain_opts);
GUM_API GBytes * gum_quick_call_steal_bytes (GumQuickCall * call,
    GBytes * bytes) G_GNUC_WARN_UNUSED_RESULT;
GUM_API GVariant * gum_quick_call_steal_variant (GumQuickCall * call,
    GVariant * variant) G_GNUC_WARN_UNUSED_RESULT;
GUM_API GumQuickCallback * gum_quick_call_dup_callback (GumQuickCall * call,
    JSValueConst func) G_GNUC_WARN_UNUSED_RESULT;

/* Call-frame-borrowed option object readers (same lifetime model as parse_args:
 * all returned strings/GBytes/JSValueConst are auto-freed when @call returns,
 * and absent/undefined/null fields preserve the caller's pre-initialized *out).
 * Return FALSE with a pending JS exception on type error. */
GUM_API gboolean gum_quick_call_opt_bool (GumQuickCall * call, JSValueConst obj,
    const gchar * key, gboolean * out);
GUM_API gboolean gum_quick_call_opt_int (GumQuickCall * call, JSValueConst obj,
    const gchar * key, gint * out, gboolean * out_present);
GUM_API gboolean gum_quick_call_opt_uint (GumQuickCall * call, JSValueConst obj,
    const gchar * key, guint * out, gboolean * out_present);
GUM_API gboolean gum_quick_call_opt_int64 (GumQuickCall * call, JSValueConst obj,
    const gchar * key, gint64 * out, gboolean * out_present);
GUM_API gboolean gum_quick_call_opt_string (GumQuickCall * call,
    JSValueConst obj, const gchar * key, const gchar ** out);
GUM_API gboolean gum_quick_call_opt_bytes (GumQuickCall * call,
    JSValueConst obj, const gchar * key, GBytes ** out);
GUM_API gboolean gum_quick_call_opt_func (GumQuickCall * call, JSValueConst obj,
    const gchar * key, JSValueConst * out);

/* GStrv <-> JS string array helpers. */
GUM_API gboolean gum_quick_js_to_strv (JSContext * ctx, JSValueConst array,
    gboolean allow_empty, gchar *** out_strv, guint * out_len);
GUM_API JSValue gum_quick_strv_to_js (JSContext * ctx,
    const gchar * const * strv, gssize len);

/* Semantic error helpers (unlimited UTF-8 length via cached intrinsics). */
GUM_API JSValue gum_quick_throw (JSContext * ctx,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_throw_type (JSContext * ctx,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_throw_range (JSContext * ctx,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_throw_error (JSContext * ctx, GError ** error);

GUM_API JSValue gum_quick_call_throw (GumQuickCall * call,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_call_throw_type (GumQuickCall * call,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_call_throw_range (GumQuickCall * call,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_call_throw_error (GumQuickCall * call, GError ** error);
GUM_API JSValue gum_quick_call_reject_exception (GumQuickCall * call);

/* ── Stack-Scoped JSValue RAII Helper (g_auto(GumQuickJsVal)) ────────────── */

typedef struct
{
  JSContext * ctx;
  JSValue val;
} GumQuickJsVal;

#define GUM_QUICK_JS_VAL_INIT { NULL, JS_UNDEFINED }

static inline GumQuickJsVal
gum_quick_js_val_new (JSContext * ctx,
                      JSValue take_val)
{
  GumQuickJsVal v = { ctx, take_val };
  return v;
}

static inline void
gum_quick_js_val_clear (GumQuickJsVal * self)
{
  if (self->ctx != NULL)
  {
    JS_FreeValue (self->ctx, self->val);
    self->ctx = NULL;
    self->val = JS_UNDEFINED;
  }
}

/* Safe re-assignment inside loops (frees previous value first). */
static inline void
gum_quick_js_val_reset (GumQuickJsVal * self,
                        JSContext * ctx,
                        JSValue take_val)
{
  gum_quick_js_val_clear (self);
  self->ctx = ctx;
  self->val = take_val;
}

static inline JSValue
gum_quick_js_val_steal (GumQuickJsVal * self)
{
  JSValue v = self->val;
  self->ctx = NULL;
  self->val = JS_UNDEFINED;
  return v;
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (GumQuickJsVal, gum_quick_js_val_clear)

/* ── External Zero-Copy ArrayBuffers & Value Conversions ─────────────────── */

typedef enum
{
  GUM_QUICK_AB_FLAG_NONE      = 0,
  GUM_QUICK_AB_FLAG_ACCOUNTED = 1u << 0, /* counts toward memory_limit_bytes & adaptive GC */
  GUM_QUICK_AB_FLAG_READONLY  = 1u << 1, /* JS_SetImmutableArrayBuffer (read-only + non-transferable) */
  GUM_QUICK_AB_FLAG_PINNED    = 1u << 2, /* blocks transfer()/transferToFixedLength()/transferToImmutable() */
} GumQuickArrayBufferFlags;

/* Always takes ownership of @data/@user_data via @destroy (invokes @destroy on
 * quota exceeded or OOM). Passing destroy == g_free && user_data == data enables
 * zero-copy g_try_realloc() on ArrayBuffer.prototype.transfer(). */
GUM_API JSValue gum_quick_array_buffer_new_external (JSContext * ctx,
    gpointer data, gsize len, GDestroyNotify destroy, gpointer user_data,
    guint32 flags);

/* @value is (transfer floating): sinks and frees floating refs, borrows strong refs. */
GUM_API JSValue gum_quick_variant_to_js (JSContext * ctx, GVariant * value);
/* @take_value is (transfer full): consumes floating OR strong ref. */
GUM_API JSValue gum_quick_variant_take_to_js (JSContext * ctx,
    GVariant * take_value);
/* Returns TRUE on success (@out_variant receives (transfer full) GVariant* or
 * NULL for JS undefined/null). Returns FALSE with @error set on invalid type. */
GUM_API gboolean gum_quick_js_to_variant (JSContext * ctx, JSValueConst value,
    GVariant ** out_variant, GError ** error);
/* @value is (transfer floating). */
GUM_API JSValue gum_quick_variant_new_object (JSContext * ctx,
    GVariant * value);
/* Returns borrowed (transfer none) GVariant* held by a JS Variant object, or NULL. */
GUM_API GVariant * gum_quick_variant_peek_from_object (JSContext * ctx,
    JSValueConst value);

GUM_API JSValue gum_quick_bytes_to_js (JSContext * ctx, GBytes * bytes);
GUM_API JSValue gum_quick_bytes_take_to_js (JSContext * ctx,
    GBytes * take_bytes);
GUM_API JSValue gum_quick_string_take_to_js (JSContext * ctx,
    gchar * take_str);

/* ── Managed Lifecycle Resources (cls->resource_ops != NULL) ─────────────── */

/* Inside a GumQuickClassDef.ctor: allocate ES6 subclass-aware JS instance + bind
 * GumQuickResource. Always takes ownership of @handle (destroys @handle on OOM).
 * @out_res: (out) (optional) (transfer none) — tied to the returned JS object. */
GUM_API JSValue gum_quick_call_new_resource (GumQuickCall * call,
    const GumQuickClassDef * cls, gpointer handle, GumQuickResource * parent,
    GumQuickResource ** out_res);

/* Outside a ctor (e.g. GIO finish callback): wrap @handle into a fresh instance of @cls.
 * Always takes ownership of @handle (destroys @handle on OOM).
 * @out_res: (out) (optional) (transfer none) — tied to the returned JS object. */
GUM_API JSValue gum_quick_resource_wrap (GumQuickVm * vm,
    const GumQuickClassDef * cls, gpointer handle, GumQuickResource * parent,
    GumQuickResource ** out_res);

/* @out_res / @out_handle: (out) (optional) (transfer none). */
GUM_API gboolean gum_quick_call_unwrap_resource (GumQuickCall * call,
    const GumQuickClassDef * cls, gboolean require_open,
    GumQuickResource ** out_res, gpointer * out_handle);
GUM_API gboolean gum_quick_resource_unwrap (GumQuickVm * vm, JSValueConst val,
    const GumQuickClassDef * cls, gboolean require_open,
    GumQuickResource ** out_res, gpointer * out_handle);

GUM_API GumQuickResource * gum_quick_resource_ref (GumQuickResource * self);
GUM_API void gum_quick_resource_unref (GumQuickResource * self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickResource, gum_quick_resource_unref)

GUM_API gpointer gum_quick_resource_get_handle (const GumQuickResource * self);
GUM_API gboolean gum_quick_resource_is_open (const GumQuickResource * self);
GUM_API GCancellable * gum_quick_resource_get_cancellable (
    GumQuickResource * self);

GUM_API gboolean gum_quick_resource_close_sync (GumQuickResource * self,
    GError ** error);
/* Consumes @closed_value (transfer full). */
GUM_API JSValue gum_quick_call_close_resource_async (GumQuickCall * call,
    GumQuickResource * self, JSValue closed_value);
GUM_API void gum_quick_resource_finish_close (GumQuickResource * self,
    const GError * error);

/* ── Thread-Safe Async Host Promises, Serial Scheduler & GIO Bridge ──────── */

typedef enum
{
  GUM_QUICK_PROMISE_FLAG_NONE           = 0,
  GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH = 1u << 0,
} GumQuickPromiseFlags;

typedef struct
{
  GumQuickResource * resource;     /* optional: pins resource & honors FLAG_SERIALIZED */
  const JSValueConst * js_options; /* optional: &opts (AbortSignal or { signal, timeout }); NULL = none / stashed */
  guint32 default_timeout_ms;      /* fallback C timeout when js_options has no timeout (0 = none) */
  guint32 flags;                   /* GumQuickPromiseFlags */
} GumQuickPromiseOptions;

/* Invoked on the VM thread inside an active GumQuickScope when the watched
 * GSource fires. Return G_SOURCE_CONTINUE to keep watching or G_SOURCE_REMOVE. */
typedef gboolean (* GumQuickPromiseSourceFunc) (GumQuickPromise * promise,
    JSContext * ctx, gpointer user_data);

/* Layer 0: Generalized serialized async scheduler (shared by GIO, GTask & FFI).
 * If options->resource has FLAG_SERIALIZED and is busy, queues FIFO with instant
 * mid-queue cancellation; otherwise invokes @start_fn synchronously on the VM thread.
 * @start_fn takes ownership of @promise (1 user_ref). @op_data is stored on @promise
 * and freed via @op_data_destroy after settlement/cancel. */
typedef void (* GumQuickAsyncStartFunc) (GumQuickPromise * promise,
    gpointer handle, gpointer op_data);

/* Layer 1: First-class GLib/GIO GAsyncReadyCallback bridge. */
typedef void (* GumQuickGioStartFunc) (GumQuickResource * resource,
    gpointer handle, gpointer op_data, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer callback_data);

/* Invoked inside GumQuickScope ONLY when VM is live and Promise is still pending.
 * Return resolved JSValue, or throw on @ctx and return JS_EXCEPTION to reject. */
typedef JSValue (* GumQuickGioFinishFunc) (GumQuickPromise * promise,
    JSContext * ctx, GObject * source_object, GAsyncResult * result,
    gpointer op_data);

/* Optional (NULL for 95% of GIO APIs): invoked ONLY when VM flushed before completion,
 * for stateful cleanup like closing g_file_replace_finish() with a cancelled GCancellable. */
typedef void (* GumQuickGioAbortFunc) (GObject * source_object,
    GAsyncResult * result, gpointer op_data);

typedef gboolean (* GumQuickAsyncWorkFunc) (gpointer handle,
    gpointer task_data, GCancellable * cancellable, GError ** error);
/* Invoked inside GumQuickScope ONLY when work_fn succeeded, VM is live, and
 * Promise is still pending. Return resolved JSValue, or throw on @ctx and
 * return JS_EXCEPTION to reject. */
typedef JSValue (* GumQuickAsyncFinishFunc) (GumQuickPromise * promise,
    JSContext * ctx, gpointer handle, gpointer task_data);

/* Unified Promise constructor. Pass @options == NULL for default plain Promise.
 * Consumes cancel options stashed by gum_quick_call_parse_options() when
 * options->js_options is NULL / JS_UNDEFINED / same value.
 * On recoverable failure (closed resource, invalid options, pre-aborted signal,
 * flushing VM), sets *out_promise = NULL and returns an already-rejected JS Promise.
 * On success, *out_promise receives (transfer full) 1 ref — pair with
 * g_autoptr(GumQuickPromise). All argument/option parsing should precede this
 * call; on subsequent local failure before returning js_promise, prefer
 * gum_quick_promise_reject_*() + return js_promise, or call
 * gum_quick_promise_discard(p, js_promise) before returning JS_EXCEPTION. */
GUM_API JSValue gum_quick_call_new_promise (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    GumQuickPromise ** out_promise);

/* One-step immediate GSource Promise wrapper (does not enter FLAG_SERIALIZED
 * queue; use gum_quick_call_submit_async() when serialization is required).
 * Always takes ownership of @take_source and @user_data via @user_data_destroy. */
GUM_API JSValue gum_quick_call_watch_source (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    GSource * take_source, GumQuickPromiseSourceFunc func,
    gpointer user_data, GDestroyNotify user_data_destroy);

GUM_API JSValue gum_quick_call_submit_async (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    gpointer op_data, GDestroyNotify op_data_destroy,
    GumQuickAsyncStartFunc start_fn);

/* Standard GAsyncReadyCallback trampoline passed to g_*_async(..., callback, gio_data). */
GUM_API void gum_quick_promise_gio_callback (GObject * source_object,
    GAsyncResult * result, gpointer gio_data);

/* Unqueued immediate GIO helper (always sets DRAIN_ON_FLUSH).
 * On recoverable failure, sets *out_gio_data = NULL (and *out_cancellable = NULL)
 * and returns an already-rejected JS Promise. On success, pass @out_cancellable
 * (optional, transfer none) and @out_gio_data directly to
 * g_*_async(..., cancellable, gum_quick_promise_gio_callback, gio_data). */
GUM_API JSValue gum_quick_call_new_gio_promise (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    GumQuickGioFinishFunc finish_fn, GumQuickGioAbortFunc abort_fn,
    gpointer op_data, GDestroyNotify op_data_destroy,
    GCancellable ** out_cancellable, gpointer * out_gio_data);

/* Resource-aware GIO submission (honors options->resource FLAG_SERIALIZED FIFO queue). */
GUM_API JSValue gum_quick_call_submit_gio (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    GumQuickGioStartFunc start_fn, GumQuickGioFinishFunc finish_fn,
    GumQuickGioAbortFunc abort_fn,
    gpointer op_data, GDestroyNotify op_data_destroy);

/* Throw a GError on @ctx (consuming *error) with an attached property @prop_val
 * (always consumes @prop_val). VM-thread only. */
GUM_API JSValue gum_quick_promise_throw_error_with_prop (
    GumQuickPromise * promise, JSContext * ctx, GError ** error,
    const gchar * prop_name, JSValue prop_val);

/* Run blocking work_fn on GLib's GTask thread pool (always sets DRAIN_ON_FLUSH,
 * honors options->resource FLAG_SERIALIZED, options->js_options & default_timeout_ms). */
GUM_API JSValue gum_quick_call_run_in_thread (GumQuickCall * call,
    const GumQuickPromiseOptions * options,
    gpointer task_data, GDestroyNotify task_data_destroy,
    GumQuickAsyncWorkFunc work_fn, GumQuickAsyncFinishFunc finish_fn);

/* ── GumQuickPromise: Any-Thread Safe Operations (never consume @self) ───── */

GUM_API GumQuickPromise * gum_quick_promise_ref (GumQuickPromise * self);
GUM_API void gum_quick_promise_unref (GumQuickPromise * self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickPromise, gum_quick_promise_unref)

/* @value is (transfer floating) (NULL resolves undefined). */
GUM_API void gum_quick_promise_resolve (GumQuickPromise * self,
    GVariant * value);
/* Build a single GVariant from @format (NULL/empty resolves undefined) and settle. */
GUM_API void gum_quick_promise_resolve_va (GumQuickPromise * self,
    const gchar * format, ...);
/* @value is (transfer none) (borrows and refs across threads). */
GUM_API void gum_quick_promise_resolve_bytes (GumQuickPromise * self,
    GBytes * value);
/* @take_value is (transfer full) (always unrefs @take_value). */
GUM_API void gum_quick_promise_resolve_take_bytes (GumQuickPromise * self,
    GBytes * take_value);
/* @error is (transfer none). */
GUM_API void gum_quick_promise_reject (GumQuickPromise * self,
    const GError * error);
/* Takes and clears *@error (transfer full, sets *@error = NULL). */
GUM_API void gum_quick_promise_reject_take_error (GumQuickPromise * self,
    GError ** error);
GUM_API void gum_quick_promise_reject_literal (GumQuickPromise * self,
    const gchar * message);

/* ── GumQuickPromise: VM-Thread Only Operations (never consume @self) ────── */

/* Borrowed (transfer none) getters valid on the VM thread. */
GUM_API GumQuickVm * gum_quick_promise_get_vm (const GumQuickPromise * self);
GUM_API GCancellable * gum_quick_promise_get_cancellable (
    GumQuickPromise * self);
GUM_API GumQuickResource * gum_quick_promise_get_resource (
    const GumQuickPromise * self);
GUM_API void gum_quick_promise_set_user_data (GumQuickPromise * self,
    gpointer user_data, GDestroyNotify destroy);
GUM_API gpointer gum_quick_promise_get_user_data (const GumQuickPromise * self);

/* Attach @take_source (transfer full) to VM's GMainContext via GumQuickSource.
 * Does NOT consume @self (internally refs @self — safe with g_autoptr); always
 * takes ownership of @take_source and @user_data via @user_data_destroy. */
GUM_API void gum_quick_promise_watch_source (GumQuickPromise * self,
    GSource * take_source, GumQuickPromiseSourceFunc func,
    gpointer user_data, GDestroyNotify user_data_destroy);

/* Silently detach an unreturned pending Promise without firing reject_fn or
 * unhandledRejection, and free @take_js_promise. Does NOT consume @self. */
GUM_API void gum_quick_promise_discard (GumQuickPromise * self,
    JSValue take_js_promise);

/* Consume @take_value / @take_error (transfer full). */
GUM_API void gum_quick_promise_resolve_js (GumQuickPromise * self,
    JSValue take_value);
GUM_API void gum_quick_promise_reject_js (GumQuickPromise * self,
    JSValue take_error);

G_END_DECLS

#endif
