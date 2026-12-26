/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QJS_VM_H__
#define __GUM_QJS_VM_H__

#include <gio/gio.h>
#include <quickjs.h>

#include "gum.h"

G_BEGIN_DECLS

#define GUM_TYPE_QJS_VM (gum_qjs_vm_get_type ())
GUM_API GType gum_qjs_vm_get_type (void);
G_DECLARE_FINAL_TYPE (GumQjsVm, gum_qjs_vm, GUM, QJS_VM, GObject)

typedef struct _GumQjsCall GumQjsCall;
typedef struct _GumQjsCallback GumQjsCallback;
typedef struct _GumQjsPromise GumQjsPromise;

typedef enum
{
  GUM_QJS_LOG_DEBUG,
  GUM_QJS_LOG_INFO,
  GUM_QJS_LOG_WARNING,
  GUM_QJS_LOG_ERROR,
} GumQjsLogLevel;

typedef struct
{
  const gchar * message;
  const gchar * stack;
  const gchar * file_name;
  gint line_number;
  gint column_number;
} GumQjsErrorInfo;

typedef void (* GumQjsLogHandler) (GumQjsLogLevel level, const gchar * text,
    gpointer user_data);
typedef void (* GumQjsErrorHandler) (const GumQjsErrorInfo * info,
    gpointer user_data);

/*
 * Unified GumJS-style call context passed to every registered host function.
 * Shares the exact argument parser (gum_qjs_call_parse_args), error throwing,
 * GVariant conversion, Callback handles, and Promise creation with bindings/.
 */
struct _GumQjsCall
{
  GumQjsVm * vm;
  JSContext * ctx;
  JSValueConst this_val;
  int argc;
  JSValueConst * argv;

  gpointer _args;
};

/*
 * Unified host function signature for sync, async (via gum_qjs_call_new_promise),
 * and native QuickJS operations. Return JS_EXCEPTION on error.
 */
typedef JSValue (* GumQjsFunc) (GumQjsCall * call, gpointer user_data);

/* NULL-terminated module function table. */
typedef struct
{
  const gchar * name;
  GumQjsFunc func;
  gint length;
} GumQjsFuncDef;

/*
 * Full 4-phase GumJS-compatible native binding protocol (mirrors bindings/).
 * Allows hosts to register custom native classes/subsystems with constructors,
 * prototypes, flush cancellation, GC cleanup, and event-loop keepalive.
 */
typedef struct
{
  const gchar * name;
  gboolean (* init) (GumQjsVm * vm, JSContext * ctx, JSValue global_obj,
      gpointer user_data, GError ** error);
  void (* flush) (GumQjsVm * vm, JSContext * ctx, gpointer user_data);
  void (* dispose) (GumQjsVm * vm, JSContext * ctx, gpointer user_data);
  void (* finalize) (gpointer user_data);
  gboolean (* has_pending_activity) (gpointer user_data);
} GumQjsBindingDef;

/* Completion callback for C -> JS async calls. */
typedef void (* GumQjsAsyncCallReady) (GVariant * result, const GError * error,
    gpointer user_data);

/* ── Explicit VM & Event-Loop / Thread Binding Constructors ──────────────── */

/*
 * Create a standalone VM owning its own private GMainContext on the calling
 * thread (zero background threads). Safe to call independently across N worker
 * threads without touching g_main_context_default().
 */
GUM_API GumQjsVm * gum_qjs_vm_new (GError ** error);

/*
 * Create a VM explicitly bound to an existing non-NULL GMainContext (zero
 * background threads). Passing NULL fails with GUM_ERROR_INVALID_ARGUMENT so
 * callers never accidentally collide on g_main_context_default().
 */
GUM_API GumQjsVm * gum_qjs_vm_new_for_context (GMainContext * js_context,
    GError ** error);

/* Explicitly bind a VM to the process-global g_main_context_default() (GTK/Qt). */
GUM_API GumQjsVm * gum_qjs_vm_new_for_default_context (GError ** error);

/* Explicitly bind a VM to an existing non-NULL GMainLoop's GMainContext. */
GUM_API GumQjsVm * gum_qjs_vm_new_for_loop (GMainLoop * loop, GError ** error);

/* Create a VM running on its own dedicated background thread ("gum-js-loop"). */
GUM_API GumQjsVm * gum_qjs_vm_new_threaded (GError ** error);

/* Cleanly unload, cancel pending async work/bindings, and release the VM. */
GUM_API void gum_qjs_vm_close (GumQjsVm * self);

/* ── Event-Loop Driving & Thread Ownership ───────────────────────────────── */

GUM_API GMainContext * gum_qjs_vm_get_context (GumQjsVm * self);
GUM_API gboolean gum_qjs_vm_is_threaded (GumQjsVm * self);
GUM_API gboolean gum_qjs_vm_is_owner_thread (GumQjsVm * self);
GUM_API void gum_qjs_vm_bind_current_thread (GumQjsVm * self);

GUM_API gboolean gum_qjs_vm_has_pending_activity (GumQjsVm * self);
GUM_API gboolean gum_qjs_vm_pump (GumQjsVm * self, gboolean may_block);
/* Drive the VM loop on the current thread until quit() or (if exit_when_idle) idle. */
GUM_API void gum_qjs_vm_run (GumQjsVm * self, gboolean exit_when_idle);
/* Thread-safe wakeup to exit gum_qjs_vm_run(). */
GUM_API void gum_qjs_vm_quit (GumQjsVm * self);

GUM_API void gum_qjs_vm_interrupt (GumQjsVm * self);
GUM_API void gum_qjs_vm_terminate (GumQjsVm * self);

/* Direct typed callbacks for console.* output and async/unhandled JS errors. */
GUM_API void gum_qjs_vm_set_log_handler (GumQjsVm * self,
    GumQjsLogHandler handler, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_qjs_vm_set_error_handler (GumQjsVm * self,
    GumQjsErrorHandler handler, gpointer user_data, GDestroyNotify destroy);

/* ── Script Arguments, Script Path & Host-Safe Exit Code ─────────────────── */

/* Set arguments visible to JS via Process.getArgs() (argc < 0 for NULL-terminated). */
GUM_API void gum_qjs_vm_set_args (GumQjsVm * self, gint argc,
    const gchar * const * argv);
/* Set script path visible to JS via Process.getScriptPath() (auto-set by dofile). */
GUM_API void gum_qjs_vm_set_script_path (GumQjsVm * self, const gchar * path);
/* Query exit code set by Process.exit() / Process.setExitCode() (never calls libc exit). */
GUM_API gint gum_qjs_vm_get_exit_code (GumQjsVm * self,
    gboolean * out_has_exited);

/* ── Unified Host Function, Module & Binding Registration ────────────────── */

GUM_API void gum_qjs_vm_register_func (GumQjsVm * self, const gchar * name,
    GumQjsFunc func, gint length, gpointer user_data, GDestroyNotify destroy);

/*
 * Register a NULL-terminated GumQjsFuncDef table onto globalThis[module_name]
 * (merging into an existing namespace, or onto globalThis if module_name == NULL).
 * @destroy is invoked once when the VM closes after JSRuntime teardown.
 */
GUM_API void gum_qjs_vm_register_module (GumQjsVm * self,
    const gchar * module_name, const GumQjsFuncDef * funcs, gpointer user_data,
    GDestroyNotify destroy);

/* Register a full 4-phase GumJS-compatible native binding on this VM. */
GUM_API gboolean gum_qjs_vm_register_binding (GumQjsVm * self,
    const GumQjsBindingDef * def, gpointer user_data, GError ** error);

/*
 * Per-runtime class/subclass helpers for GumQjsBindingDef authors (mirror bindings/).
 * @out_proto is a borrowed reference owned by JSRuntime (do not JS_FreeValue).
 */
GUM_API void gum_qjs_vm_create_class (GumQjsVm * self, const JSClassDef * def,
    JSClassID * out_class_id, JSValue * out_proto);
GUM_API void gum_qjs_vm_create_subclass (GumQjsVm * self,
    const JSClassDef * def, JSClassID parent_class, JSValue parent_proto,
    JSClassID * out_class_id, JSValue * out_proto);
/* Define GumQjsFuncDef methods onto an arbitrary JS object (e.g. class prototype). */
GUM_API void gum_qjs_vm_define_funcs (GumQjsVm * self, JSValue target,
    const GumQjsFuncDef * funcs, gpointer user_data, GDestroyNotify destroy);
/* Create a JS constructor backed by a GumQjsFunc (enforces `new`) and wire it to @proto. */
GUM_API JSValue gum_qjs_vm_new_constructor (GumQjsVm * self, const gchar * name,
    GumQjsFunc ctor, gint length, JSValue proto, gpointer user_data);
/* Allocate an instance of @class_id honoring ES6 subclass new.target.prototype. */
GUM_API JSValue gum_qjs_call_new_instance (GumQjsCall * call,
    JSClassID class_id);
GUM_API gboolean gum_qjs_vm_unwrap (GumQjsVm * self, JSValueConst val,
    JSClassID class_id, gpointer * out_instance);

/* ── Executing JS, Files & Bytecode ──────────────────────────────────────── */

GUM_API gboolean gum_qjs_vm_exec (GumQjsVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API GVariant * gum_qjs_vm_eval (GumQjsVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API gboolean gum_qjs_vm_dofile (GumQjsVm * self, const gchar * path,
    GError ** error);
GUM_API GBytes * gum_qjs_vm_compile (GumQjsVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API gboolean gum_qjs_vm_load_bytes (GumQjsVm * self, GBytes * bytecode,
    GError ** error);

/* ── C -> JS Calls & Globals (GVariant-based, thread-safe) ───────────────── */

/*
 * Call a JS function at @func_path (global name or dotted path, preserving `this`).
 * @args: NULL (0 args), a GVariant tuple (unpacked positionally), or a single
 * non-tuple GVariant (1 arg). Floating refs on @args are consumed.
 */
GUM_API GVariant * gum_qjs_vm_call (GumQjsVm * self, const gchar * func_path,
    GVariant * args, GError ** error);
GUM_API GVariant * gum_qjs_vm_call_va (GumQjsVm * self, const gchar * func_path,
    GError ** error, const gchar * format, ...);
GUM_API void gum_qjs_vm_call_async (GumQjsVm * self, const gchar * func_path,
    GVariant * args, GumQjsAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);

GUM_API gboolean gum_qjs_vm_set_global (GumQjsVm * self, const gchar * path,
    GVariant * value, GError ** error);
GUM_API GVariant * gum_qjs_vm_get_global (GumQjsVm * self, const gchar * path,
    GError ** error);

/* ── Unified GumJS Call Primitives (shared grammar with bindings/) ───────── */

/*
 * Parse JS arguments using the unified GumJS format grammar:
 *   i (gint*), u (guint*), q/q~ (gint64*), Q/Q~ (guint64*), z (gssize*),
 *   Z (gsize*), n (gdouble*), t (gboolean*), p/p~ (gpointer*), s/s? (const char**),
 *   B/B~/B? (GBytes**), G/G? (GVariant**), O/O? (JSValue*), A/A? (JSValue*),
 *   V/V? (JSValue*), v (JSValue*), F/F?/F{a,b?} (JSValue*), | (optional split).
 * Parsed strings, GBytes, and GVariants are auto-freed when the call returns.
 */
GUM_API gboolean gum_qjs_call_parse_args (GumQjsCall * call,
    const gchar * format, ...);
GUM_API GBytes * gum_qjs_call_steal_bytes (GumQjsCall * call, GBytes * bytes);
GUM_API GVariant * gum_qjs_call_steal_variant (GumQjsCall * call,
    GVariant * variant);

GUM_API GumQjsCallback * gum_qjs_call_dup_callback (GumQjsCall * call,
    JSValueConst func);
GUM_API JSValue gum_qjs_call_new_promise (GumQjsCall * call,
    GumQjsPromise ** out_promise);

GUM_API JSValue gum_qjs_call_throw (GumQjsCall * call,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_qjs_call_throw_error (GumQjsCall * call, GError ** error);

GUM_API JSValue gum_qjs_int64_to_js (GumQjsCall * call, gint64 value);
GUM_API JSValue gum_qjs_uint64_to_js (GumQjsCall * call, guint64 value);
GUM_API JSValue gum_qjs_pointer_to_js (GumQjsCall * call, gpointer value);

/* ── Value Conversion Helpers (shared with bindings/dbus & GumQjsVm) ─────── */

/* Borrowed (transfer none) GVariant -> JSValue. */
GUM_API JSValue gum_qjs_variant_to_js (JSContext * ctx, GVariant * value);
/* Consumes floating or owned GVariant ref -> JSValue. */
GUM_API JSValue gum_qjs_variant_take_to_js (JSContext * ctx, GVariant * value);
/* Dynamic JSValue -> (transfer full) GVariant (NULL on null/undefined). */
GUM_API GVariant * gum_qjs_js_to_variant (JSContext * ctx, JSValueConst value,
    GError ** error);

GUM_API JSValue gum_qjs_bytes_to_js (JSContext * ctx, GBytes * bytes);
GUM_API JSValue gum_qjs_bytes_take_to_js (JSContext * ctx, GBytes * bytes);
/* Converts heap string to JS string and g_free()s @str. */
GUM_API JSValue gum_qjs_string_take_to_js (JSContext * ctx, gchar * str);

/* ── Lifecycle-Safe JS Callback Handles ──────────────────────────────────── */

GUM_API GumQjsCallback * gum_qjs_callback_ref (GumQjsCallback * self);
GUM_API void gum_qjs_callback_unref (GumQjsCallback * self);
GUM_API gboolean gum_qjs_callback_is_valid (GumQjsCallback * self);
GUM_API GVariant * gum_qjs_callback_call (GumQjsCallback * self,
    GVariant * args, GError ** error);
GUM_API GVariant * gum_qjs_callback_call_va (GumQjsCallback * self,
    GError ** error, const gchar * format, ...);
GUM_API void gum_qjs_callback_call_async (GumQjsCallback * self,
    GVariant * args, GumQjsAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);

/* ── Thread-Safe Async Host Promises ─────────────────────────────────────── */

GUM_API GumQjsPromise * gum_qjs_promise_ref (GumQjsPromise * self);
GUM_API void gum_qjs_promise_unref (GumQjsPromise * self);
/* Floating ref on @value is consumed; NULL resolves to JS undefined. */
GUM_API void gum_qjs_promise_resolve (GumQjsPromise * self, GVariant * value);
GUM_API void gum_qjs_promise_resolve_bytes (GumQjsPromise * self,
    GBytes * value);
GUM_API void gum_qjs_promise_reject (GumQjsPromise * self,
    const GError * error);
GUM_API void gum_qjs_promise_reject_literal (GumQjsPromise * self,
    const gchar * message);

/* ── Direct QuickJS Context & Scope Access ───────────────────────────────── */

GUM_API JSContext * gum_qjs_vm_get_js_context (GumQjsVm * self);
GUM_API JSRuntime * gum_qjs_vm_get_js_runtime (GumQjsVm * self);
GUM_API gpointer gum_qjs_vm_enter_scope (GumQjsVm * self);
GUM_API void gum_qjs_vm_leave_scope (GumQjsVm * self, gpointer scope);

G_END_DECLS

#endif
