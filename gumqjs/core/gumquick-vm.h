/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — VM lifecycle, event loop, memory monitoring & host embedding
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 *
 * Public ABI ownership contract (shared by gumquick-vm.h & gumquick-addon.h):
 *  1. Handle methods never consume @self (transfer none) — safe with g_autoptr.
 *  2. Closure (user_data, destroy) & take_* args are taken unconditionally
 *     (even on failure/closed VM); 4-phase Binding/Module finalize runs only
 *     after init() succeeds.
 *  3. GVariant* inputs are (transfer floating) (ref_sink + unref); non-floating
 *     ownership transfer is marked explicitly with take_* / GError**.
 *  4. GumQuickCall* outputs (parse_args, parse_options, call_opt_*) are
 *     frame-borrowed and auto-freed on return; escape via steal / dup.
 *  5. JSValueConst is borrowed; JSValue is owned/consumed. (transfer full)
 *     pointer returns carry G_GNUC_WARN_UNUSED_RESULT.
 */

#ifndef __GUM_QUICK_VM_H__
#define __GUM_QUICK_VM_H__

#include <gio/gio.h>
#include <quickjs.h>

#include "gumdefs.h"

G_BEGIN_DECLS

typedef struct _GumQuickVm GumQuickVm;
typedef struct _GumQuickScope GumQuickScope;
typedef struct _GumQuickSource GumQuickSource;
typedef struct _GumQuickCallback GumQuickCallback;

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

typedef void (* GumQuickLogHandler) (GumQuickVm * vm, GumQuickLogLevel level,
    const gchar * text, gpointer user_data);
typedef void (* GumQuickErrorHandler) (GumQuickVm * vm,
    const GumQuickErrorInfo * info, gpointer user_data);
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

/* Invoked on the VM thread inside an active GumQuickScope via gum_quick_vm_post(). */
typedef void (* GumQuickPostFunc) (GumQuickVm * vm, JSContext * ctx,
    gpointer user_data);

/* Invoked on the VM thread inside an active GumQuickScope when a managed
 * GumQuickSource fires. Return G_SOURCE_CONTINUE (TRUE) to keep watching or
 * G_SOURCE_REMOVE (FALSE) to detach and finalize. */
typedef gboolean (* GumQuickSourceFunc) (GumQuickSource * source,
    JSContext * ctx, gpointer user_data);

/* Completion callback for C -> JS async calls.
 * @result and @error are (transfer none) borrowed for the callback invocation
 * only (@result is NULL when JS resolved undefined/null or on error). */
typedef void (* GumQuickAsyncCallReady) (GVariant * result, const GError * error,
    gpointer user_data);

/* ── VM Constructor, Options, Memory Service & Lifecycle ─────────────────── */

typedef struct
{
  gsize memory_limit_bytes;          /* 0 = unlimited; unified JS heap + accounted external ABs */
  gsize max_stack_size_bytes;        /* 0 = QuickJS default (256 KiB) */
  gsize gc_threshold_bytes;          /* 0 = QuickJS default */
  gboolean disallow_code_generation; /* Block eval()/Function() strings (Node.js semantics) */

  /* Optional backing allocator wrapped by GumQJS's O(1) usage & quota tracker.
   * When non-NULL, all 5 JSMallocFunctions callbacks (incl. js_malloc_usable_size)
   * must be provided. */
  const JSMallocFunctions * allocator;
  gpointer allocator_opaque;
} GumQuickVmOptions;

typedef struct
{
  gsize js_malloc_bytes;     /* Live QuickJS backing allocator bytes (O(1)) */
  gsize js_malloc_count;     /* Live QuickJS backing allocation blocks */
  gsize js_peak_bytes;       /* Peak js_malloc_bytes */
  gsize external_bytes;      /* Live accounted external ArrayBuffer bytes */
  gsize external_count;      /* Live accounted external ArrayBuffer count */
  gsize total_bytes;         /* js_malloc_bytes + external_bytes */
  gsize peak_total_bytes;    /* Peak (js_malloc_bytes + external_bytes) */
  gsize memory_limit_bytes;  /* Configured unified quota (0 = unlimited) */
} GumQuickMemoryUsage;

/*
 * Create a GumQuickVm bound to @context (zero background threads).
 *  - Pass NULL to attach to the calling thread's current GLib context via
 *    g_main_context_ref_thread_default().
 *  - Pass an explicit GMainContext* to isolate or share a custom event loop.
 */
GUM_API GumQuickVm * gum_quick_vm_new (GMainContext * context,
    GError ** error) G_GNUC_WARN_UNUSED_RESULT;
GUM_API GumQuickVm * gum_quick_vm_new_with_options (GMainContext * context,
    const GumQuickVmOptions * options,
    GError ** error) G_GNUC_WARN_UNUSED_RESULT;

GUM_API GumQuickVm * gum_quick_vm_ref (GumQuickVm * self);
/* Release a strong reference (NULL-safe no-op). Dropping the final reference
 * automatically runs gum_quick_vm_close() if not already closed. */
GUM_API void gum_quick_vm_unref (GumQuickVm * self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickVm, gum_quick_vm_unref)

/*
 * Cleanly unload and cancel pending async work/bindings (transfer none, idempotent).
 * Does NOT consume the caller's reference; release with gum_quick_vm_unref()
 * or g_autoptr(GumQuickVm).
 */
GUM_API void gum_quick_vm_close (GumQuickVm * self);

/* Trigger a full QuickJS cycle-collecting GC on the VM thread. */
GUM_API void gum_quick_vm_gc (GumQuickVm * self);

/* Lock-free O(1) memory snapshot (thread-safe from any thread). */
GUM_API void gum_quick_vm_get_memory_usage (GumQuickVm * self,
    GumQuickMemoryUsage * out_usage);

/* ── Event-Loop Driving, Thread Dispatch & Managed Long-Lived Sources ────── */

/* Returns the VM's bound GMainContext (transfer none; NULL once closed). */
GUM_API GMainContext * gum_quick_vm_get_main_context (GumQuickVm * self);
GUM_API gboolean gum_quick_vm_is_owner_thread (GumQuickVm * self);
GUM_API void gum_quick_vm_bind_current_thread (GumQuickVm * self);

GUM_API gboolean gum_quick_vm_has_pending_activity (GumQuickVm * self);
GUM_API gboolean gum_quick_vm_has_signal_handler (GumQuickVm * self,
    gint signum, guint * out_dispatch_count);
GUM_API gboolean gum_quick_vm_set_external_signal (GumQuickVm * self,
    gint signum, GumQuickUnhandledSignalHandler unhandled_handler,
    gpointer user_data, GDestroyNotify destroy);
GUM_API gboolean gum_quick_vm_deliver_signal (GumQuickVm * self, gint signum);
GUM_API gboolean gum_quick_vm_pump (GumQuickVm * self, gboolean may_block);
GUM_API void gum_quick_vm_run (GumQuickVm * self, gboolean exit_when_idle);
GUM_API void gum_quick_vm_quit (GumQuickVm * self);

/* Thread-safe asynchronous dispatch onto the VM's GMainContext inside a
 * GumQuickScope. Always takes ownership of @user_data (invokes @destroy even
 * if the VM is already closing/closed and FALSE is returned). */
GUM_API gboolean gum_quick_vm_post (GumQuickVm * self, GumQuickPostFunc func,
    gpointer user_data, GDestroyNotify destroy);

/* Attach an arbitrary GLib/GIO GSource* (transfer full) to the VM's event loop
 * with automatic GClosure dispatch, GumQuickScope entry, keep-alive tracking
 * (default TRUE), optional GCancellable* (transfer none) auto-destroy, and
 * VM-flush cleanup. Always takes ownership of @take_source and @user_data
 * (destroys both on failure).
 *  - gum_quick_source_attach(): returns (transfer full) handle (ref_count = 2)
 *    for explicit set_keep_alive() / destroy(); pair with g_autoptr(GumQuickSource).
 *  - gum_quick_vm_watch_source(): fire-and-forget variant that immediately drops
 *    the caller ref (returns FALSE on failure/closed VM). */
GUM_API GumQuickSource * gum_quick_source_attach (GumQuickVm * vm,
    GSource * take_source, GCancellable * cancellable,
    GumQuickSourceFunc callback, gpointer user_data,
    GDestroyNotify destroy) G_GNUC_WARN_UNUSED_RESULT;
GUM_API gboolean gum_quick_vm_watch_source (GumQuickVm * self,
    GSource * take_source, GCancellable * cancellable,
    GumQuickSourceFunc callback, gpointer user_data,
    GDestroyNotify destroy);
GUM_API GumQuickSource * gum_quick_source_ref (GumQuickSource * self);
GUM_API void gum_quick_source_unref (GumQuickSource * self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickSource, gum_quick_source_unref)
/* VM-thread only; returns borrowed (transfer none) VM pointer. */
GUM_API GumQuickVm * gum_quick_source_get_vm (const GumQuickSource * self);
GUM_API void gum_quick_source_set_keep_alive (GumQuickSource * self,
    gboolean keep_alive);
/* Idempotently detach and destroy the underlying GSource (transfer none). */
GUM_API void gum_quick_source_destroy (GumQuickSource * self);

GUM_API void gum_quick_vm_interrupt (GumQuickVm * self);
GUM_API gboolean gum_quick_vm_interrupt_if_seq (GumQuickVm * self,
    guint64 expected_seq);
GUM_API void gum_quick_vm_terminate (GumQuickVm * self);
GUM_API gboolean gum_quick_vm_is_executing (GumQuickVm * self,
    gint64 * out_enter_mono_us, guint64 * out_exec_seq);

/* Direct typed callbacks for console.* output, async/unhandled JS errors, and Process.exit(). */
GUM_API void gum_quick_vm_set_log_handler (GumQuickVm * self,
    GumQuickLogHandler handler, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_set_error_handler (GumQuickVm * self,
    GumQuickErrorHandler handler, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_set_exit_handler (GumQuickVm * self,
    GumQuickExitHandler handler, gpointer user_data, GDestroyNotify destroy);
GUM_API void gum_quick_vm_set_subprocess_hook (GumQuickVm * self,
    GumQuickSubprocessHook hook, gpointer user_data, GDestroyNotify destroy);

/* Map bare ESM prefix (e.g. "app/" or "@app/") lazily to JS modules strictly
 * confined within canonical @dir_path (rejects symlink escapes and native .so). */
GUM_API gboolean gum_quick_vm_add_module_dir_alias (GumQuickVm * self,
    const gchar * prefix, const gchar * dir_path);

/* ── Script Arguments, Script Path & Host-Safe Exit Code ─────────────────── */

GUM_API void gum_quick_vm_set_args (GumQuickVm * self, gint argc,
    const gchar * const * argv);
GUM_API void gum_quick_vm_set_script_path (GumQuickVm * self, const gchar * path);
GUM_API gint gum_quick_vm_get_exit_code (GumQuickVm * self,
    gboolean * out_has_exited);

/* ── Native Module Policy & SOABI ────────────────────────────────────────── */

typedef enum
{
  GUM_QUICK_NATIVE_MODULES_DISABLED = 0,
  GUM_QUICK_NATIVE_MODULES_ALLOWLIST,
  GUM_QUICK_NATIVE_MODULES_ALLOW_ALL,
} GumQuickNativeModulePolicy;

GUM_API void gum_quick_vm_set_native_module_policy (GumQuickVm * self,
    GumQuickNativeModulePolicy policy);
GUM_API void gum_quick_vm_add_native_module_dir (GumQuickVm * self,
    const gchar * dir_path);
GUM_API const gchar * gum_quick_get_soabi (void);
GUM_API const gchar * gum_quick_get_ext_suffix (void);
GUM_API gboolean gum_quick_vm_load_native_module (GumQuickVm * self,
    const gchar * path, const gchar * global_name, GError ** error);

/* ── Executing JS, Files & Bytecode ──────────────────────────────────────── */

GUM_API gboolean gum_quick_vm_exec (GumQuickVm * self, const gchar * source,
    const gchar * filename, GError ** error);
/* Evaluate a strict global expression. Returns TRUE on success (if @out_result
 * is non-NULL, receives (transfer full) GVariant* or NULL for undefined/null;
 * pass NULL to skip JS->GVariant conversion). Returns FALSE with @error set. */
GUM_API gboolean gum_quick_vm_eval (GumQuickVm * self, const gchar * source,
    const gchar * filename, GVariant ** out_result, GError ** error);
GUM_API gboolean gum_quick_vm_dofile (GumQuickVm * self, const gchar * path,
    GError ** error);
GUM_API GBytes * gum_quick_compile_bytecode (const gchar * source,
    const gchar * filename, GError ** error) G_GNUC_WARN_UNUSED_RESULT;
GUM_API gboolean gum_quick_vm_load_bytes (GumQuickVm * self, GBytes * bytecode,
    GError ** error);

/* ── C -> JS Calls & Globals (GVariant-based, thread-safe) ───────────────── */

/* @args is (transfer floating) (NULL = 0 args; tuple unpacked as args).
 * Returns TRUE on success; @out_result (optional) receives (transfer full)
 * GVariant* or NULL for undefined/null (pass NULL to skip conversion). */
GUM_API gboolean gum_quick_vm_call (GumQuickVm * self, const gchar * func_path,
    GVariant * args, GVariant ** out_result, GError ** error);
GUM_API gboolean gum_quick_vm_call_va (GumQuickVm * self,
    const gchar * func_path, GVariant ** out_result, GError ** error,
    const gchar * format, ...);
/* @args is (transfer floating). Always invokes @callback (when non-NULL) and
 * @destroy (even if the VM is already closed). */
GUM_API void gum_quick_vm_call_async (GumQuickVm * self,
    const gchar * func_path, GVariant * args, GumQuickAsyncCallReady callback,
    gpointer user_data, GDestroyNotify destroy);

/* @value is (transfer floating) (NULL sets JS null). */
GUM_API gboolean gum_quick_vm_set_global (GumQuickVm * self, const gchar * path,
    GVariant * value, GError ** error);
/* Returns TRUE on success; @out_value (optional) receives (transfer full)
 * GVariant* or NULL when the resolved JS value is undefined/null. */
GUM_API gboolean gum_quick_vm_get_global (GumQuickVm * self, const gchar * path,
    GVariant ** out_value, GError ** error);

/* ── Lifecycle-Safe JS Callback Handles ──────────────────────────────────── */

GUM_API GumQuickCallback * gum_quick_callback_ref (GumQuickCallback * self);
GUM_API void gum_quick_callback_unref (GumQuickCallback * self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickCallback, gum_quick_callback_unref)
GUM_API gboolean gum_quick_callback_is_valid (GumQuickCallback * self);
/* @args is (transfer floating). Returns TRUE on success; pass @out_result == NULL
 * to ignore the return value and skip JS->GVariant serialization. */
GUM_API gboolean gum_quick_callback_call (GumQuickCallback * self,
    GVariant * args, GVariant ** out_result, GError ** error);
GUM_API gboolean gum_quick_callback_call_va (GumQuickCallback * self,
    GVariant ** out_result, GError ** error, const gchar * format, ...);
GUM_API void gum_quick_callback_call_async (GumQuickCallback * self,
    GVariant * args, GumQuickAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);

/* ── Direct QuickJS Context & Scope Access ───────────────────────────────── */

GUM_API JSContext * gum_quick_vm_get_js_context (GumQuickVm * self);
GUM_API JSRuntime * gum_quick_vm_get_js_runtime (GumQuickVm * self);
/* Enter a VM-thread QuickJS scope (returns NULL if off-thread or VM closed).
 * Pair with g_autoptr(GumQuickScope) and gum_quick_scope_get_js_context(). */
GUM_API GumQuickScope * gum_quick_scope_enter (
    GumQuickVm * vm) G_GNUC_WARN_UNUSED_RESULT;
/* Returns the active JSContext* for @scope, or NULL if @scope is NULL. */
GUM_API JSContext * gum_quick_scope_get_js_context (GumQuickScope * scope);
/* NULL-safe no-op; works seamlessly with g_autoptr(GumQuickScope). */
GUM_API void gum_quick_scope_leave (GumQuickScope * scope);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GumQuickScope, gum_quick_scope_leave)

G_END_DECLS

#endif
