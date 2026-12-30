/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_VM_H__
#define __GUM_QUICK_VM_H__

#include <gio/gio.h>
#include <quickjs.h>

#include "gumdefs.h"

G_BEGIN_DECLS

#define GUM_TYPE_QUICK_VM (gum_quick_vm_get_type ())
GUM_API GType gum_quick_vm_get_type (void);
G_DECLARE_FINAL_TYPE (GumQuickVm, gum_quick_vm, GUM, QUICK_VM, GObject)

typedef struct _GumQuickCall GumQuickCall;
typedef struct _GumQuickCallback GumQuickCallback;
typedef struct _GumQuickPromise GumQuickPromise;
typedef struct _GumQuickResource GumQuickResource;
typedef struct _GumQuickResourceOps GumQuickResourceOps;

typedef enum
{
  GUM_QUICK_RESOURCE_OPEN = 0,
  GUM_QUICK_RESOURCE_CLOSING,
  GUM_QUICK_RESOURCE_CLOSED,
} GumQuickResourceState;

typedef enum
{
  GUM_QUICK_RESOURCE_FLAG_NONE                   = 0,
  /* Parent's close callback internally closes child handles (e.g. GIOStream):
   * parent drains child pending ops and marks children CLOSED without calling
   * child close callbacks separately. */
  GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN = 1u << 0,
  /* Keep the VM event loop alive while this resource is OPEN (released on close/flush). */
  GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE             = 1u << 1,
  /* Serialize gum_quick_call_run_in_thread() work items FIFO on this resource (zero lock). */
  GUM_QUICK_RESOURCE_FLAG_SERIALIZED             = 1u << 2,
} GumQuickResourceFlags;

/*
 * Static lifecycle vtable shared by all instances of a native resource class.
 * Every hook is optional; @destroy NEVER defaults to g_object_unref.
 */
struct _GumQuickResourceOps
{
  /* Single-shot interrupt hook invoked on close() or VM flush (JS thread). */
  void (* on_cancel) (gpointer handle);
  /* Synchronous close (mutually exclusive with close_async; JS thread). */
  gboolean (* close_sync) (gpointer handle, GError ** error);
  /* Asynchronous close; must finish via gum_quick_resource_finish_close(). */
  void (* close_async) (GumQuickResource * res, gpointer handle);
  /* Final C handle release when ref_count drops to 0. */
  GDestroyNotify destroy;
};

typedef enum
{
  GUM_QUICK_PROMISE_FLAG_NONE           = 0,
  /* Wait for completion callback on VM flush before releasing user_data / unpinning
   * (forced automatically when bound to a GumQuickResource or run_in_thread). */
  GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH = 1u << 0,
} GumQuickPromiseFlags;

/* Background thread-pool work callback (pure C; never touches JSContext). */
typedef gboolean (* GumQuickAsyncWorkFunc) (gpointer handle,
    gpointer task_data, GCancellable * cancellable, GError ** error);
/* JS-thread completion callback converting C @task_data into a JSValue. */
typedef JSValue (* GumQuickAsyncFinishFunc) (JSContext * ctx,
    gpointer handle, gpointer task_data, GError ** error);

typedef enum
{
  GUM_QUICK_LOG_DEBUG,
  GUM_QUICK_LOG_INFO,
  GUM_QUICK_LOG_WARNING,
  GUM_QUICK_LOG_ERROR,
} GumQuickLogLevel;

typedef struct
{
  const gchar * message;
  const gchar * stack;
  const gchar * file_name;
  gint line_number;
  gint column_number;
} GumQuickErrorInfo;

typedef void (* GumQuickLogHandler) (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
typedef void (* GumQuickErrorHandler) (const GumQuickErrorInfo * info,
    gpointer user_data);
typedef void (* GumQuickExitHandler) (GumQuickVm * vm, gint exit_code,
    gpointer user_data);
typedef void (* GumQuickUnhandledSignalHandler) (GumQuickVm * vm,
    gint signum, gpointer user_data);
/* Invoked on the VM thread right before g_subprocess_launcher_spawnv().
 * Hosts may inspect @argv, adjust env/cwd/fds, or attach child_setup on
 * @launcher (do not override stdio flags via g_subprocess_launcher_set_flags()).
 * Return FALSE and set @error to block spawning. */
typedef gboolean (* GumQuickSubprocessHook) (GumQuickVm * vm,
    GSubprocessLauncher * launcher, const gchar * const * argv,
    gpointer user_data, GError ** error);

/*
 * Unified GumJS-style call context passed to every registered host function.
 * Shares the exact argument parser (gum_quick_call_parse_args), error throwing,
 * GVariant conversion, Callback handles, and Promise creation with bindings/.
 */
struct _GumQuickCall
{
  GumQuickVm * vm;
  JSContext * ctx;
  JSValueConst this_val;
  int argc;
  JSValueConst * argv;

  gpointer _args;
};

/*
 * Unified host function signature for sync, async (via gum_quick_call_new_promise),
 * and native QuickJS operations. Return JS_EXCEPTION on error.
 */
typedef JSValue (* GumQuickFunc) (GumQuickCall * call, gpointer user_data);

/* NULL-terminated module function table. */
typedef struct
{
  const gchar * name;
  GumQuickFunc func;
  gint length;
} GumQuickFuncDef;

/*
 * Full 4-phase GumJS-compatible native binding protocol (mirrors bindings/).
 * Allows hosts to register custom native classes/subsystems with constructors,
 * prototypes, flush cancellation, GC cleanup, and event-loop keepalive.
 */
typedef struct
{
  const gchar * name;
  gboolean (* init) (GumQuickVm * vm, JSContext * ctx, JSValue global_obj,
      gpointer user_data, GError ** error);
  void (* flush) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* dispose) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* finalize) (gpointer user_data);
  gboolean (* has_pending_activity) (gpointer user_data);
} GumQuickBindingDef;

/* Completion callback for C -> JS async calls. */
typedef void (* GumQuickAsyncCallReady) (GVariant * result, const GError * error,
    gpointer user_data);

/* ── VM Constructor & Lifecycle ──────────────────────────────────────────── */

/*
 * Create a GumQuickVm bound to @context (zero background threads).
 *  - Pass NULL to attach to the calling thread's current GLib context via
 *    g_main_context_ref_thread_default() (hits g_main_context_default() on
 *    GTK/Qt main threads and QEventDispatcherGlib's context inside Qt QThreads).
 *  - Pass an explicit GMainContext* (e.g. g_main_context_new() or
 *    g_main_loop_get_context(loop)) to isolate or share a custom event loop.
 */
typedef struct
{
  gsize memory_limit_bytes;          /* 0 = unlimited; includes accounted external ArrayBuffers */
  gsize max_stack_size_bytes;        /* 0 = QuickJS default (256 KiB) */
  gsize gc_threshold_bytes;          /* 0 = QuickJS default */
  gboolean disallow_code_generation; /* Block eval()/Function() strings (Node.js semantics) */
} GumQuickVmOptions;

GUM_API GumQuickVm * gum_quick_vm_new (GMainContext * context, GError ** error);
GUM_API GumQuickVm * gum_quick_vm_new_with_options (GMainContext * context,
    const GumQuickVmOptions * options, GError ** error);

/* Trigger a full QuickJS cycle-collecting GC on the VM thread (no implicit malloc_trim). */
GUM_API void gum_quick_vm_gc (GumQuickVm * self);

/*
 * Cleanly unload, cancel pending async work/bindings, and consume the caller's
 * GObject reference to @self (calls g_object_unref). Do not use @self afterward.
 */
GUM_API void gum_quick_vm_close (GumQuickVm * self);

/* ── Event-Loop Driving & Thread Ownership ───────────────────────────────── */

GUM_API GMainContext * gum_quick_vm_get_context (GumQuickVm * self);
GUM_API gboolean gum_quick_vm_is_owner_thread (GumQuickVm * self);
GUM_API void gum_quick_vm_bind_current_thread (GumQuickVm * self);

GUM_API gboolean gum_quick_vm_has_pending_activity (GumQuickVm * self);
/*
 * Thread-safe check whether JS currently watches @signum via Os.Unix.onSignal().
 * Optional @out_dispatch_count receives the cumulative JS dispatch count for @signum.
 */
GUM_API gboolean gum_quick_vm_has_signal_handler (GumQuickVm * self,
    gint signum, guint * out_dispatch_count);
/*
 * Opt @signum into host-managed delivery so Os.Unix.onSignal(@signum, ...)
 * does not attach a second GUnixSignalSource that could race with a host signal
 * thread. Pass a non-NULL @unhandled_handler to enable (invoked if a queued
 * delivery finds no active JS watcher) or NULL to restore internal delivery.
 * Configure before running scripts or on the VM owner thread.
 */
GUM_API gboolean gum_quick_vm_set_external_signal (GumQuickVm * self,
    gint signum, GumQuickUnhandledSignalHandler unhandled_handler,
    gpointer user_data, GDestroyNotify destroy);
/*
 * Thread-safe delivery of an externally received Unix signal to @self.
 * Returns TRUE if queued onto the VM loop for JS dispatch, or FALSE immediately
 * when no JS watcher is active or pending (so the host can interrupt tight JS).
 */
GUM_API gboolean gum_quick_vm_deliver_signal (GumQuickVm * self, gint signum);
GUM_API gboolean gum_quick_vm_pump (GumQuickVm * self, gboolean may_block);
/* Drive the VM loop on the current thread until quit() or (if exit_when_idle) idle. */
GUM_API void gum_quick_vm_run (GumQuickVm * self, gboolean exit_when_idle);
/* Thread-safe wakeup to exit gum_quick_vm_run(). */
GUM_API void gum_quick_vm_quit (GumQuickVm * self);

GUM_API void gum_quick_vm_interrupt (GumQuickVm * self);
/* Arm a one-shot JS interrupt only if @self is currently executing @expected_seq
 * (pass 0 to interrupt any active execution unconditionally). */
GUM_API gboolean gum_quick_vm_interrupt_if_seq (GumQuickVm * self,
    guint64 expected_seq);
GUM_API void gum_quick_vm_terminate (GumQuickVm * self);
/* Thread-safe snapshot of whether @self is inside an active JS execution scope
 * (excludes teardown/dispose scopes). Optional @out_enter_mono_us receives
 * g_get_monotonic_time() at outermost scope entry; optional @out_exec_seq
 * receives a monotonically increasing slice ID (> 0). */
GUM_API gboolean gum_quick_vm_is_executing (GumQuickVm * self,
    gint64 * out_enter_mono_us, guint64 * out_exec_seq);

/* Direct typed callbacks for console.* output, async/unhandled JS errors, and Process.exit(). */
GUM_API void gum_quick_vm_set_log_handler (GumQuickVm * self,
    GumQuickLogHandler handler, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_set_error_handler (GumQuickVm * self,
    GumQuickErrorHandler handler, gpointer user_data, GDestroyNotify destroy);
/* Invoked synchronously on the VM thread right after the outermost JS scope
 * unwinds from the first Process.exit(code) call. Do not call gum_quick_vm_close()
 * synchronously inside @handler. */
GUM_API void gum_quick_vm_set_exit_handler (GumQuickVm * self,
    GumQuickExitHandler handler, gpointer user_data, GDestroyNotify destroy);

/* Configure or gate Subprocess.spawn() / Subprocess.exec() via GSubprocessLauncher. */
GUM_API void gum_quick_vm_set_subprocess_hook (GumQuickVm * self,
    GumQuickSubprocessHook hook, gpointer user_data, GDestroyNotify destroy);

/* Map bare ESM prefix (e.g. "app/" or "@app/") lazily to JS modules strictly
 * confined within canonical @dir_path (rejects symlink escapes and native .so). */
GUM_API gboolean gum_quick_vm_add_module_dir_alias (GumQuickVm * self,
    const gchar * prefix, const gchar * dir_path);

/* ── Script Arguments, Script Path & Host-Safe Exit Code ─────────────────── */

/* Set arguments visible to JS via Process.getArgs() (argc < 0 for NULL-terminated). */
GUM_API void gum_quick_vm_set_args (GumQuickVm * self, gint argc,
    const gchar * const * argv);
/* Set script path visible to JS via Process.getScriptPath() (auto-set by dofile). */
GUM_API void gum_quick_vm_set_script_path (GumQuickVm * self, const gchar * path);
/* Query exit code set by Process.exit() / Process.setExitCode() (never calls libc exit). */
GUM_API gint gum_quick_vm_get_exit_code (GumQuickVm * self,
    gboolean * out_has_exited);

/* ── Unified Host Function, Module & Binding Registration ────────────────── */

GUM_API void gum_quick_vm_register_func (GumQuickVm * self, const gchar * name,
    GumQuickFunc func, gint length, gpointer user_data, GDestroyNotify destroy);

/*
 * Register a NULL-terminated GumQuickFuncDef table onto globalThis[module_name]
 * (merging into an existing namespace, or onto globalThis if module_name == NULL).
 * @destroy is invoked once when the VM closes after JSRuntime teardown.
 */
GUM_API void gum_quick_vm_register_module (GumQuickVm * self,
    const gchar * module_name, const GumQuickFuncDef * funcs, gpointer user_data,
    GDestroyNotify destroy);

/* Register a full 4-phase GumJS-compatible native binding on this VM. */
GUM_API gboolean gum_quick_vm_register_binding (GumQuickVm * self,
    const GumQuickBindingDef * def, gpointer user_data, GError ** error);

/*
 * Per-runtime class/subclass helpers for GumQuickBindingDef authors (mirror bindings/).
 * @out_proto is a borrowed reference owned by JSRuntime (do not JS_FreeValue).
 */
GUM_API void gum_quick_vm_create_class (GumQuickVm * self, const JSClassDef * def,
    JSClassID * out_class_id, JSValue * out_proto);
GUM_API void gum_quick_vm_create_subclass (GumQuickVm * self,
    const JSClassDef * def, JSClassID parent_class, JSValueConst parent_proto,
    JSClassID * out_class_id, JSValue * out_proto);
/* Define GumQuickFuncDef methods onto an arbitrary JS object (e.g. class prototype). */
GUM_API void gum_quick_vm_define_funcs (GumQuickVm * self, JSValueConst target,
    const GumQuickFuncDef * funcs, gpointer user_data, GDestroyNotify destroy);
/* Create a JS constructor backed by a GumQuickFunc (enforces `new`) and wire it to @proto. */
GUM_API JSValue gum_quick_vm_new_constructor (GumQuickVm * self, const gchar * name,
    GumQuickFunc ctor, gint length, JSValueConst proto, gpointer user_data);
/* Allocate an instance of @class_id honoring ES6 subclass new.target.prototype. */
GUM_API JSValue gum_quick_call_new_instance (GumQuickCall * call,
    JSClassID class_id);
GUM_API gboolean gum_quick_vm_unwrap (GumQuickVm * self, JSValueConst val,
    JSClassID class_id, gpointer * out_instance);

/* ── Native Loadable .so Modules (4-phase Context-Aware) ─────────────────── */

#define GUM_QUICK_MODULE_ABI_VERSION 1u
#define GUM_QUICK_MODULE_SYMBOL      "gum_quick_module_descriptor"

typedef struct _GumQuickModuleDef GumQuickModuleDef;

/*
 * Descriptor exported by a native .so addon via GUM_QUICK_MODULE_DEFINE() or
 * GUM_QUICK_MODULE(). Shares the exact 4-phase lifecycle of GumQuickBindingDef
 * and runs per-VM so the same .so is safe across multiple isolated VMs.
 */
struct _GumQuickModuleDef
{
  guint32 abi_version;
  const gchar * name;

  /* Required: populates @exports and optionally yields per-VM @out_user_data. */
  gboolean (* init) (GumQuickVm * vm, JSContext * ctx, JSValue exports,
      gpointer * out_user_data, GError ** error);

  /* Optional 4-phase teardown & keepalive hooks (mirror GumQuickBindingDef). */
  void (* flush) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* dispose) (GumQuickVm * vm, JSContext * ctx, gpointer user_data);
  void (* finalize) (gpointer user_data);
  gboolean (* has_pending_activity) (gpointer user_data);

  /* Optional NULL-terminated named export list mirrored from @exports
   * alongside the default export (`import mod, { a, b } from './mod.so'`). */
  const gchar * const * export_names;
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

typedef enum
{
  /* Default for embedded VMs: block JS `import '*.so'` (C host API allowed). */
  GUM_QUICK_NATIVE_MODULES_DISABLED = 0,
  /* Allow JS `import` only for .so files resolved inside added module dirs. */
  GUM_QUICK_NATIVE_MODULES_ALLOWLIST,
  /* Allow JS `import` from any resolved .so path (used by standalone gqjs CLI). */
  GUM_QUICK_NATIVE_MODULES_ALLOW_ALL,
} GumQuickNativeModulePolicy;

GUM_API void gum_quick_vm_set_native_module_policy (GumQuickVm * self,
    GumQuickNativeModulePolicy policy);
GUM_API void gum_quick_vm_add_native_module_dir (GumQuickVm * self,
    const gchar * dir_path);

/*
 * Return this runtime's Python-PEP-3149-style SOABI tag and extension suffix,
 * e.g. "gqjs-abi1-x86_64-linux-gnu" and ".gqjs-abi1-x86_64-linux-gnu.so".
 * Native modules named "<name><ext_suffix>" coexist across architectures and
 * ABI versions in the same directory and take precedence over plain "<name>.so".
 */
GUM_API const gchar * gum_quick_get_soabi (void);
GUM_API const gchar * gum_quick_get_ext_suffix (void);

/*
 * Explicitly load a native .so module from the C host (unaffected by JS policy).
 * Makes the module importable by @def->name and canonical path on this VM, and
 * if @global_name != NULL, also exposes its exports at globalThis[@global_name].
 */
GUM_API gboolean gum_quick_vm_load_native_module (GumQuickVm * self,
    const gchar * path, const gchar * global_name, GError ** error);

/* ── Executing JS, Files & Bytecode ──────────────────────────────────────── */

GUM_API gboolean gum_quick_vm_exec (GumQuickVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API GVariant * gum_quick_vm_eval (GumQuickVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API gboolean gum_quick_vm_dofile (GumQuickVm * self, const gchar * path,
    GError ** error);
GUM_API GBytes * gum_quick_vm_compile (GumQuickVm * self, const gchar * source,
    const gchar * filename, GError ** error);
GUM_API GBytes * gum_quick_compile_bytecode (const gchar * source,
    const gchar * filename, GError ** error);
GUM_API gboolean gum_quick_vm_load_bytes (GumQuickVm * self, GBytes * bytecode,
    GError ** error);

/* ── C -> JS Calls & Globals (GVariant-based, thread-safe) ───────────────── */

/*
 * Call a JS function at @func_path (global name or dotted path, preserving `this`).
 * @args: NULL (0 args), a GVariant tuple (unpacked positionally), or a single
 * non-tuple GVariant (1 arg). Floating refs on @args are consumed.
 */
GUM_API GVariant * gum_quick_vm_call (GumQuickVm * self, const gchar * func_path,
    GVariant * args, GError ** error);
GUM_API GVariant * gum_quick_vm_call_va (GumQuickVm * self, const gchar * func_path,
    GError ** error, const gchar * format, ...);
/*
 * Async C -> JS call (awaits returned Promises). Delivers @callback on the
 * caller's thread-default GMainContext, and notifies with an error if the
 * Promise is abandoned or the VM closes before settlement.
 */
GUM_API void gum_quick_vm_call_async (GumQuickVm * self, const gchar * func_path,
    GVariant * args, GumQuickAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);

GUM_API gboolean gum_quick_vm_set_global (GumQuickVm * self, const gchar * path,
    GVariant * value, GError ** error);
GUM_API GVariant * gum_quick_vm_get_global (GumQuickVm * self, const gchar * path,
    GError ** error);

/* ── Unified GumJS Call Primitives (shared grammar with bindings/) ───────── */

/*
 * Parse JS arguments using the unified GumJS format grammar:
 *   i (gint*), u (guint*), q/q~ (gint64*), Q/Q~ (guint64*), z (gssize*),
 *   Z (gsize*), n (gdouble*), t (gboolean*), s/s? (const char**),
 *   B/B~/B? (GBytes**), G/G? (GVariant**), O/O? (JSValue*), A/A? (JSValue*),
 *   V/V? (JSValue*), v (JSValue*), F/F?/F{a,b?} (JSValue*), | (optional split).
 * Parsed strings, GBytes, and GVariants are auto-freed when the call returns.
 */
GUM_API gboolean gum_quick_call_parse_args (GumQuickCall * call,
    const gchar * format, ...);
GUM_API GBytes * gum_quick_call_steal_bytes (GumQuickCall * call, GBytes * bytes);
GUM_API GVariant * gum_quick_call_steal_variant (GumQuickCall * call,
    GVariant * variant);

GUM_API GumQuickCallback * gum_quick_call_dup_callback (GumQuickCall * call,
    JSValueConst func);
GUM_API JSValue gum_quick_call_new_promise (GumQuickCall * call,
    GumQuickPromise ** out_promise);
/* Creates a Promise wired to JS AbortSignal / { signal, timeout } options.
 * On success, @out_promise and @out_cancellable (optional) receive owned
 * references (transfer full: unref with gum_quick_promise_unref / g_object_unref).
 * On invalid options or pre-aborted signal, sets both out pointers to NULL
 * and returns an already-rejected JS Promise. */
GUM_API JSValue gum_quick_call_new_cancellable_promise (GumQuickCall * call,
    JSValueConst options, GumQuickPromise ** out_promise,
    GCancellable ** out_cancellable);
/* Unified Promise constructor supporting optional @resource, JS { signal, timeout }
 * @options (pass JS_UNDEFINED if unused), and @flags. On closed resource, unloading VM,
 * or invalid/pre-aborted options, sets *out_promise = NULL and returns a rejected Promise. */
GUM_API JSValue gum_quick_call_new_promise_full (GumQuickCall * call,
    GumQuickResource * resource, JSValueConst options, guint32 flags,
    GumQuickPromise ** out_promise);
/* Converts the pending QuickJS exception on @call->ctx into a rejected Promise
 * (preserving uncatchable exceptions like Process.exit()). */
GUM_API JSValue gum_quick_call_reject_exception (GumQuickCall * call);

/* Run blocking C @work_fn on GLib's GTask thread pool (always DRAIN_ON_FLUSH;
 * honors @resource FLAG_SERIALIZED FIFO queue; @task_data_destroy and @finish_fn
 * always execute on the VM's js_context thread). */
GUM_API JSValue gum_quick_call_run_in_thread (GumQuickCall * call,
    GumQuickResource * resource, JSValueConst options,
    gpointer task_data, GDestroyNotify task_data_destroy,
    GumQuickAsyncWorkFunc work_fn, GumQuickAsyncFinishFunc finish_fn);

GUM_API JSValue gum_quick_call_throw (GumQuickCall * call,
    const gchar * format, ...) G_GNUC_PRINTF (2, 3);
GUM_API JSValue gum_quick_call_throw_error (GumQuickCall * call, GError ** error);

/* ── Value Conversion Helpers (shared with bindings/dbus & GumQuickVm) ─────── */

/* Borrowed (transfer none) GVariant -> JSValue. */
GUM_API JSValue gum_quick_variant_to_js (JSContext * ctx, GVariant * value);
/* Consumes floating or owned GVariant ref -> JSValue. */
GUM_API JSValue gum_quick_variant_take_to_js (JSContext * ctx, GVariant * value);
/* Dynamic JSValue -> (transfer full) GVariant (NULL on null/undefined). */
GUM_API GVariant * gum_quick_js_to_variant (JSContext * ctx, JSValueConst value,
    GError ** error);
/* Wraps a GVariant (consuming floating ref, else adding ref) into a JS Variant object. */
GUM_API JSValue gum_quick_variant_new_object (JSContext * ctx,
    GVariant * value);
/* Returns borrowed GVariant* if @value is a JS Variant object, else NULL. */
GUM_API GVariant * gum_quick_variant_from_object (JSContext * ctx,
    JSValueConst value);

GUM_API JSValue gum_quick_bytes_to_js (JSContext * ctx, GBytes * bytes);
GUM_API JSValue gum_quick_bytes_take_to_js (JSContext * ctx, GBytes * bytes);
/* Converts heap string to JS string and g_free()s @str. */
GUM_API JSValue gum_quick_string_take_to_js (JSContext * ctx, gchar * str);

/* ── Lifecycle-Safe JS Callback Handles ──────────────────────────────────── */

GUM_API GumQuickCallback * gum_quick_callback_ref (GumQuickCallback * self);
GUM_API void gum_quick_callback_unref (GumQuickCallback * self);
GUM_API gboolean gum_quick_callback_is_valid (GumQuickCallback * self);
GUM_API GVariant * gum_quick_callback_call (GumQuickCallback * self,
    GVariant * args, GError ** error);
GUM_API GVariant * gum_quick_callback_call_va (GumQuickCallback * self,
    GError ** error, const gchar * format, ...);
GUM_API void gum_quick_callback_call_async (GumQuickCallback * self,
    GVariant * args, GumQuickAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);

/* ── Managed Lifecycle Resources (shared by bindings/ & native .so) ──────── */

GUM_API GumQuickResource * gum_quick_resource_new (GumQuickVm * vm,
    JSValue wrapper, gpointer handle, const GumQuickResourceOps * ops,
    GumQuickResource * parent, guint32 flags);
GUM_API void gum_quick_resource_finalizer (JSRuntime * rt, JSValue val);

GUM_API GumQuickResource * gum_quick_resource_ref (GumQuickResource * self);
GUM_API void gum_quick_resource_unref (GumQuickResource * self);

GUM_API gpointer gum_quick_resource_get_handle (const GumQuickResource * self);
GUM_API gboolean gum_quick_resource_is_open (const GumQuickResource * self);
GUM_API GCancellable * gum_quick_resource_get_cancellable (
    GumQuickResource * self);

GUM_API gboolean gum_quick_call_unwrap_resource (GumQuickCall * call,
    JSClassID class_id, gboolean require_open, GumQuickResource ** out_res,
    gpointer * out_handle);

GUM_API gboolean gum_quick_resource_close_sync (GumQuickResource * self,
    GError ** error);
GUM_API JSValue gum_quick_call_close_resource_async (GumQuickCall * call,
    GumQuickResource * self, JSValue closed_value);
GUM_API void gum_quick_resource_finish_close (GumQuickResource * self,
    const GError * error);

/* ── Thread-Safe Async Host Promises ─────────────────────────────────────── */

GUM_API GumQuickPromise * gum_quick_promise_ref (GumQuickPromise * self);
GUM_API void gum_quick_promise_unref (GumQuickPromise * self);
GUM_API GCancellable * gum_quick_promise_get_cancellable (
    GumQuickPromise * self);
GUM_API GumQuickResource * gum_quick_promise_get_resource (
    const GumQuickPromise * self);
GUM_API void gum_quick_promise_set_user_data (GumQuickPromise * self,
    gpointer user_data, GDestroyNotify destroy);
GUM_API gpointer gum_quick_promise_get_user_data (const GumQuickPromise * self);
/* Attach @source to VM's GMainContext; auto-destroys & rejects on cancel/flush.
 * Callers should transfer @self's initial ref to @source via
 * g_source_set_callback (source, cb, self, (GDestroyNotify) gum_quick_promise_unref)
 * so cancellation/flush paths release @self cleanly without leaking a ref. */
GUM_API void gum_quick_promise_attach_source (GumQuickPromise * self,
    GSource * source);
/* Floating ref on @value is consumed; NULL resolves to JS undefined. */
GUM_API void gum_quick_promise_resolve (GumQuickPromise * self, GVariant * value);
GUM_API void gum_quick_promise_resolve_bytes (GumQuickPromise * self,
    GBytes * value);
/* JS-thread only: consumes ownership of @value and resolves @self directly. */
GUM_API void gum_quick_promise_resolve_js (GumQuickPromise * self,
    JSValue value);
/* Thread-safe structured GError rejection (preserves code/domain/dbusName). */
GUM_API void gum_quick_promise_reject (GumQuickPromise * self,
    const GError * error);
GUM_API void gum_quick_promise_reject_literal (GumQuickPromise * self,
    const gchar * message);
/* JS-thread only: consumes ownership of @error and applies AbortSignal attribution. */
GUM_API void gum_quick_promise_reject_js (GumQuickPromise * self,
    JSValue error);

/* ── Direct QuickJS Context & Scope Access ───────────────────────────────── */

GUM_API JSContext * gum_quick_vm_get_js_context (GumQuickVm * self);
GUM_API JSRuntime * gum_quick_vm_get_js_runtime (GumQuickVm * self);
GUM_API gpointer gum_quick_vm_enter_scope (GumQuickVm * self);
GUM_API void gum_quick_vm_leave_scope (GumQuickVm * self, gpointer scope);

G_END_DECLS

#endif
