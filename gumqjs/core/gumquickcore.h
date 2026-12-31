/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020-2021 Francesco Tamagni <mrmacete@protonmail.ch>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_CORE_H__
#define __GUM_QUICK_CORE_H__

#include "gumquick.h"

#define GUM_QUICK_SCOPE_INIT(core) { (core), NULL }

G_BEGIN_DECLS

typedef struct _GumQuickCore GumQuickCore;
typedef struct _GumQuickVmAnchor GumQuickVmAnchor;

/* Forward-declared opaque pointers to fixed Layer-2 runtime services
 * (entities live inline inside GumQuickVm; zero upward #includes in Core). */
typedef struct _GumQuickMemState GumQuickMemState;
typedef struct _GumQuickValueState GumQuickValueState;
typedef struct _GumQuickVariantState GumQuickVariantState;
typedef struct _GumQuickEsmState GumQuickEsmState;
typedef struct _GumQuickLoopState GumQuickLoopState;
typedef struct _GumQuickResourceRegistry GumQuickResourceRegistry;
typedef struct _GumQuickAsyncState GumQuickAsyncState;

typedef void (* GumQuickFlushNotify) (gpointer data);
typedef void (* GumQuickDrainIoHook) (GumQuickCore * core);
typedef void (* GumQuickLogEmitter) (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
typedef void (* GumQuickErrorEmitter) (const GumQuickErrorInfo * info,
    gpointer user_data);

struct _GumQuickScope
{
  GumQuickCore * core;
  GumQuickVm * hold_vm;
};

struct _GumQuickCore
{
  GumQuickVm * vm;
  GumQuickVmAnchor * vm_anchor;
  JSRuntime * rt;
  JSContext * ctx;
  GMainContext * js_context;
  GRecMutex * mutex;

  /* Layer-2 fixed service pointers (O(1), zero upward header coupling). */
  GumQuickMemState * mem;
  GumQuickValueState * value;
  GumQuickVariantState * variant;
  GumQuickEsmState * esm;
  GumQuickLoopState * loop;
  GumQuickResourceRegistry * resources;
  GumQuickAsyncState * async;

  /* Layer-3 bindings & dynamic module state table. */
  GHashTable * module_data;

  /* Host log/error emitters. */
  GumQuickLogEmitter log_emitter;
  GumQuickErrorEmitter error_emitter;
  gpointer emitter_data;

  /* Scope, flush drain lock (usage_count) & idle-exit lock (keepalive_count). */
  GumQuickScope * current_scope;
  guint scope_depth;
  guint usage_count;
  guint keepalive_count;
  guint user_pin_count;
  gboolean flushing;
  GumQuickDrainIoHook drain_io_hook;
  GumQuickFlushNotify flush_notify;
  gpointer flush_data;
  GDestroyNotify flush_data_destroy;

  /* Unhandled exceptions & Promise rejection tracking. */
  gboolean in_exception_handler;
  GHashTable * unhandled_rejections;

  /* Cached fundamental JS intrinsics & standard dispose symbols. */
  JSValue error_ctor;
  JSValue type_error_ctor;
  JSValue range_error_ctor;
  JSAtom sym_dispose_atom;
  JSAtom sym_async_dispose_atom;
};

static inline void
_gum_quick_runtime_apply_debug_flags (JSRuntime * rt)
{
  if (rt != NULL && g_strcmp0 (g_getenv ("GUM_QUICK_DEBUG_LEAKS"), "1") == 0)
    JS_SetDumpFlags (rt, JS_ABORT_ON_LEAKS);
}

static inline void
_gum_quick_core_set_module_data (GumQuickCore * self,
                                 const gchar * key,
                                 gpointer data)
{
  g_hash_table_insert (self->module_data, (gpointer) key, data);
}

static inline gpointer
_gum_quick_core_get_module_data (GumQuickCore * self,
                                 const gchar * key)
{
  return (self->module_data != NULL)
      ? g_hash_table_lookup (self->module_data, key)
      : NULL;
}

static inline void
_gum_quick_core_keepalive_inc (GumQuickCore * self)
{
  self->keepalive_count++;
}

static inline void
_gum_quick_core_keepalive_dec (GumQuickCore * self)
{
  g_warn_if_fail (self->keepalive_count > 0);
  if (self->keepalive_count > 0)
    self->keepalive_count--;
}

G_GNUC_INTERNAL JSContext * _gum_quick_context_new (JSRuntime * rt);

G_GNUC_INTERNAL void _gum_quick_core_init (GumQuickCore * self,
    GumQuickVm * vm, GumQuickVmAnchor * vm_anchor, JSContext * ctx,
    JSValue global_obj, GRecMutex * mutex, GumQuickLogEmitter log_emitter,
    GumQuickErrorEmitter error_emitter, gpointer emitter_data,
    GMainContext * js_context);
G_GNUC_INTERNAL void _gum_quick_core_populate_bootstrap (GumQuickCore * self,
    JSContext * ctx, JSValue prim);
G_GNUC_INTERNAL gboolean _gum_quick_core_flush_finish (GumQuickCore * self,
    GumQuickFlushNotify flush_notify, gpointer flush_data,
    GDestroyNotify flush_data_destroy);
G_GNUC_INTERNAL void _gum_quick_core_dispose (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_finalize (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_pin (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_unpin (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_on_unhandled_exception (
    GumQuickCore * self, JSValueConst exception);
G_GNUC_INTERNAL void _gum_quick_core_clear_unhandled_rejection (
    GumQuickCore * self, JSValueConst promise);
G_GNUC_INTERNAL gboolean _gum_quick_core_flush_unhandled_rejections (
    GumQuickCore * self);

G_GNUC_INTERNAL JSValue _gum_quick_new_c_closure (JSContext * ctx,
    JSCClosure * func, const char * name,
    JSCClosureFinalizerFunc * finalize, int length, int magic, void * opaque);
G_GNUC_INTERNAL JSValue _gum_quick_rethrow_parse_error (JSContext * ctx,
    const gchar * name);
G_GNUC_INTERNAL JSValue _gum_quick_promise_resolve (JSContext * ctx,
    JSValue val);
G_GNUC_INTERNAL JSValue _gum_quick_promise_reject_current_exception (
    JSContext * ctx);

G_GNUC_INTERNAL void _gum_quick_scope_enter (GumQuickScope * self,
    GumQuickCore * core);
G_GNUC_INTERNAL JSValue _gum_quick_scope_call (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL gboolean _gum_quick_scope_call_void (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL void _gum_quick_scope_catch_and_emit (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_leave (GumQuickScope * self);

/* VM hooks consumed by Core & Process binding (zero upward header include) */
G_GNUC_INTERNAL GumQuickVm * _gum_quick_vm_try_ref_for_scope (
    GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_on_scope_entered (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_on_scope_left (GumQuickVm * self);
G_GNUC_INTERNAL gboolean _gum_quick_vm_take_pending_exit (GumQuickVm * self,
    gint * out_code);
G_GNUC_INTERNAL void _gum_quick_vm_emit_exit (GumQuickVm * self, gint code);
G_GNUC_INTERNAL gchar ** _gum_quick_vm_dup_args (GumQuickVm * self);
G_GNUC_INTERNAL gchar * _gum_quick_vm_dup_script_path (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_set_exit_code (GumQuickVm * self, gint code);
G_GNUC_INTERNAL void _gum_quick_vm_request_exit (GumQuickVm * self, gint code);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_exit_requested (GumQuickVm * self);

G_END_DECLS

#endif
