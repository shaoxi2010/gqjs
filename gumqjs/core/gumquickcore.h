/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020-2021 Francesco Tamagni <mrmacete@protonmail.ch>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_CORE_H__
#define __GUM_QUICK_CORE_H__

#include "gumquickesm.h"
#include "gumquickvm.h"

#define GUM_QUICK_CORE_ATOM(core, name) \
    (core)->G_PASTE (atom_for_, name)

#define GUM_QUICK_SCOPE_INIT(core) { core, }

/* Per-turn microtask + nextTick cap before yielding back to GMainContext. */
#define GUM_QUICK_MAX_JOBS_PER_TURN 10000

G_BEGIN_DECLS

typedef struct _GumQuickCore GumQuickCore;
typedef struct _GumQuickScope GumQuickScope;
typedef struct _GumQuickAsyncCancel GumQuickAsyncCancel;

typedef struct _GumQuickScheduledCallback GumQuickScheduledCallback;
typedef struct _GumQuickExceptionSink GumQuickExceptionSink;

typedef void (* GumQuickFlushNotify) (gpointer data);
typedef void (* GumQuickLogEmitter) (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
typedef void (* GumQuickErrorEmitter) (const GumQuickErrorInfo * info,
    gpointer user_data);

struct _GumQuickCore
{
  GumQuickVm * vm;
  GumESProgram * program;
  GumQuickLogEmitter log_emitter;
  GumQuickErrorEmitter error_emitter;
  gpointer emitter_data;
  GMainContext * js_context;
  JSRuntime * rt;
  JSContext * ctx;
  GHashTable * module_data;
  GumQuickScope * current_scope;

  GRecMutex * mutex;
  guint usage_count;
  guint user_pin_count;
  guint scope_depth;
  GumQuickFlushNotify flush_notify;
  gpointer flush_data;
  GDestroyNotify flush_data_destroy;

  GumQuickExceptionSink * unhandled_exception_sink;
  GHashTable * unhandled_rejections;

  GHashTable * scheduled_callbacks;
  guint next_callback_id;
  guint active_keepalive_timers;

  GQueue deferred_tick_callbacks;
  GSource * pending_jobs_source;
  GHashTable * pending_module_inits;

  GQueue open_resources;
  GQueue closing_resources;
  GQueue active_promises;
  guint keepalive_resources;
  GCancellable * cancellable;
  gboolean flushing;

  gsize memory_limit;           /* 0 = unlimited; mirrored via JS_SetMemoryLimit */
  gsize base_gc_threshold;      /* initial GC threshold floor for external ABs */
  gsize external_bytes;         /* live accounted external ArrayBuffer bytes */
  gsize external_gc_threshold;  /* adaptive external GC trigger watermark */
  gboolean in_external_gc;
  gboolean runtime_destroying;

  GHashTable * subclasses;
  gchar * process_name;

  JSClassID cancellable_class;
  JSClassID variant_class;
  JSClassID data_view_class;
  JSClassID shared_array_buffer_class;

  JSValue ta_buffer_getter;
  JSValue ta_byte_offset_getter;
  JSValue ta_byte_length_getter;
  JSValue dv_buffer_getter;
  JSValue dv_byte_offset_getter;
  JSValue dv_byte_length_getter;
  JSAtom mmap_ab_atom;

  JSValue abort_signal_ctor;
  JSAtom abort_get_cancellable_atom;
  JSAtom abort_dispose_atom;
  JSValue abort_create_timeout_signal_fn;

#define GUM_DECLARE_ATOM(id) \
    JSAtom G_PASTE (atom_for_, id)

  GUM_DECLARE_ATOM (aborted);
  GUM_DECLARE_ATOM (autoClose);
  GUM_DECLARE_ATOM (ip);
  GUM_DECLARE_ATOM (length);
  GUM_DECLARE_ATOM (partialData);
  GUM_DECLARE_ATOM (partialSize);
  GUM_DECLARE_ATOM (path);
  GUM_DECLARE_ATOM (port);
  GUM_DECLARE_ATOM (prototype);
  GUM_DECLARE_ATOM (reason);
  GUM_DECLARE_ATOM (signal);
  GUM_DECLARE_ATOM (timeout);

#undef GUM_DECLARE_ATOM
};

struct _GumQuickAsyncCancel
{
  JSValue signal;
  GCancellable * user_cancellable;
  gboolean owns_signal;
};

struct _GumQuickScope
{
  GumQuickCore * core;

  GQueue tick_callbacks;
  GQueue scheduled_sources;
};

static inline void
_gum_quick_runtime_apply_debug_flags (JSRuntime * rt)
{
  if (rt != NULL && g_strcmp0 (g_getenv ("GUM_QUICK_DEBUG_LEAKS"), "1") == 0)
    JS_SetDumpFlags (rt, JS_ABORT_ON_LEAKS);
}

G_GNUC_INTERNAL JSContext * _gum_quick_context_new (JSRuntime * rt);

G_GNUC_INTERNAL void _gum_quick_core_init (GumQuickCore * self,
    GumQuickVm * vm, JSContext * ctx, JSValue ns, GRecMutex * mutex,
    GumESProgram * program, GumQuickLogEmitter log_emitter,
    GumQuickErrorEmitter error_emitter, gpointer emitter_data,
    GMainContext * js_context);

G_GNUC_INTERNAL gboolean _gum_quick_core_flush (GumQuickCore * self,
    GumQuickFlushNotify flush_notify, gpointer flush_data,
    GDestroyNotify flush_data_destroy);
G_GNUC_INTERNAL void _gum_quick_core_dispose (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_finalize (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_pin (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_unpin (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_on_unhandled_exception (
    GumQuickCore * self, JSValue exception);

G_GNUC_INTERNAL void _gum_quick_core_clear_unhandled_rejection (
    GumQuickCore * self, JSValueConst promise);

G_GNUC_INTERNAL void _gum_quick_core_store_module_data (GumQuickCore * self,
    const gchar * key, gpointer value);
G_GNUC_INTERNAL gpointer _gum_quick_core_load_module_data (GumQuickCore * self,
    const gchar * key);

G_GNUC_INTERNAL gboolean _gum_quick_cancellable_unwrap (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GCancellable ** out_cancellable);

typedef enum
{
  GUM_QUICK_AWAIT_NOT_THENABLE = 0,
  GUM_QUICK_AWAIT_ATTACHED     = 1,
  GUM_QUICK_AWAIT_ERROR        = -1,
} GumQuickAwaitResult;

typedef void (* GumQuickPromiseSettledFunc) (JSContext * ctx,
    gboolean is_reject, JSValueConst value, gpointer user_data);
typedef void (* GumQuickPromiseAbandonedFunc) (gpointer user_data);

G_GNUC_INTERNAL JSValue _gum_quick_promise_resolve (JSContext * ctx,
    JSValue val);
G_GNUC_INTERNAL JSValue _gum_quick_promise_reject_current_exception (
    JSContext * ctx);
G_GNUC_INTERNAL GumQuickAwaitResult _gum_quick_promise_await (JSContext * ctx,
    JSValueConst val, GumQuickPromiseSettledFunc on_settled,
    GumQuickPromiseAbandonedFunc on_abandoned, gpointer user_data);
G_GNUC_INTERNAL gboolean _gum_quick_cancel_options_parse (JSContext * ctx,
    JSValueConst options_val, GumQuickCore * core,
    GumQuickAsyncCancel * out_cancel);
G_GNUC_INTERNAL gboolean _gum_quick_cancel_options_validate_sync (
    JSContext * ctx, JSValueConst options_val, GumQuickCore * core,
    JSValue * out_signal, JSValueConst * out_plain_opts);
G_GNUC_INTERNAL JSValueConst _gum_quick_cancel_options_plain_object (
    JSContext * ctx, JSValueConst options_val,
    const GumQuickAsyncCancel * cancel);
G_GNUC_INTERNAL void _gum_quick_cancel_options_clear (JSContext * ctx,
    GumQuickCore * core, GumQuickAsyncCancel * cancel);
G_GNUC_INTERNAL gboolean _gum_quick_signal_get_abort_reason (JSContext * ctx,
    GumQuickCore * core, JSValueConst signal_val, JSValue * out_reason);
G_GNUC_INTERNAL void _gum_quick_signal_dispose (JSContext * ctx,
    GumQuickCore * core, JSValueConst signal_val);

G_GNUC_INTERNAL void _gum_quick_scope_enter (GumQuickScope * self,
    GumQuickCore * core);
G_GNUC_INTERNAL JSValue _gum_quick_scope_call (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL gboolean _gum_quick_scope_call_void (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL void _gum_quick_scope_catch_and_emit (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_perform_pending_io (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_leave (GumQuickScope * self);

G_GNUC_INTERNAL gchar ** _gum_quick_vm_dup_args (GumQuickVm * self);
G_GNUC_INTERNAL gchar * _gum_quick_vm_dup_script_path (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_set_exit_code (GumQuickVm * self, gint code);
G_GNUC_INTERNAL void _gum_quick_vm_request_exit (GumQuickVm * self, gint code);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_exit_requested (GumQuickVm * self);

G_END_DECLS

#endif
