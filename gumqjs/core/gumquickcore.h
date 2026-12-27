/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020-2021 Francesco Tamagni <mrmacete@protonmail.ch>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_CORE_H__
#define __GUM_QUICK_CORE_H__

#include "gumqjsscript.h"
#include "gumqjsbackend-priv.h"
#include "gumqjsvm.h"

#include <ffi.h>

#define GUM_QUICK_CORE_ATOM(core, name) \
    core->G_PASTE (atom_for_, name)

#define GUM_QUICK_SCOPE_INIT(core) { core, NULL, }

/* Per-turn microtask + nextTick cap before yielding back to GMainContext. */
#define GUM_QUICK_MAX_JOBS_PER_TURN 10000

G_BEGIN_DECLS

typedef struct _GumQuickCore GumQuickCore;
typedef struct _GumQuickScope GumQuickScope;
typedef struct _GumQuickWeakRef GumQuickWeakRef;

typedef struct _GumQuickScheduledCallback GumQuickScheduledCallback;
typedef struct _GumQuickExceptionSink GumQuickExceptionSink;

typedef struct _GumQuickInt64 GumQuickInt64;
typedef struct _GumQuickUInt64 GumQuickUInt64;
typedef struct _GumQuickNativePointer GumQuickNativePointer;
typedef struct _GumQuickNativeResource GumQuickNativeResource;
typedef struct _GumQuickNativeCallback GumQuickNativeCallback;

typedef void (* GumQuickWeakNotify) (gpointer data);
typedef void (* GumQuickFlushNotify) (gpointer data);
typedef void (* GumQuickLogEmitter) (GumQjsLogLevel level, const gchar * text,
    gpointer user_data);
typedef void (* GumQuickErrorEmitter) (const GumQjsErrorInfo * info,
    gpointer user_data);

struct _GumQuickCore
{
  GumQjsScript * script;
  GumQjsBackend * backend;
  GumESProgram * program;
  GumQuickLogEmitter log_emitter;
  GumQuickErrorEmitter error_emitter;
  gpointer emitter_data;
  GumScriptScheduler * scheduler;
  JSRuntime * rt;
  JSContext * ctx;
  GHashTable * module_data;
  GumQuickScope * current_scope;

  GRecMutex * mutex;
  guint usage_count;
  guint mutex_depth;
  GumQuickFlushNotify flush_notify;
  gpointer flush_data;
  GDestroyNotify flush_data_destroy;

  GumQuickExceptionSink * unhandled_exception_sink;
  GHashTable * unhandled_rejections;

  GHashTable * weak_callbacks;
  guint next_weak_callback_id;
  JSValue weak_objects;
  JSValue weak_map_ctor;
  JSValue weak_map_get_method;
  JSValue weak_map_set_method;
  JSValue weak_map_delete_method;
  GQueue pending_weak_refs;
  GSource * pending_weak_source;

  GHashTable * scheduled_callbacks;
  guint next_callback_id;
  guint active_keepalive_timers;

  GQueue deferred_tick_callbacks;
  GSource * pending_jobs_source;

  GHashTable * subclasses;

  JSClassID cancellable_class;
  JSClassID weak_ref_class;
  JSClassID int64_class;
  JSClassID uint64_class;
  JSClassID native_pointer_class;
  JSValue native_pointer_proto;
  JSClassID native_resource_class;
  JSClassID native_function_class;
  JSClassID system_function_class;
  JSClassID native_callback_class;
  JSClassID callback_context_class;
  JSClassID source_map_class;
  JSValue source_map_ctor;

#define GUM_DECLARE_ATOM(id) \
    JSAtom G_PASTE (atom_for_, id)

  GUM_DECLARE_ATOM (abi);
  GUM_DECLARE_ATOM (autoClose);
  GUM_DECLARE_ATOM (cachedInput);
  GUM_DECLARE_ATOM (cachedOutput);
  GUM_DECLARE_ATOM (handle);
  GUM_DECLARE_ATOM (ip);
  GUM_DECLARE_ATOM (length);
  GUM_DECLARE_ATOM (path);
  GUM_DECLARE_ATOM (port);
  GUM_DECLARE_ATOM (prototype);
  GUM_DECLARE_ATOM (resource);
  GUM_DECLARE_ATOM (scheduling);
  GUM_DECLARE_ATOM (system_error);
  GUM_DECLARE_ATOM (value);

#undef GUM_DECLARE_ATOM
};

struct _GumQuickScope
{
  GumQuickCore * core;
  GumQuickScope * previous_scope;
  guint previous_mutex_depth;

  GQueue tick_callbacks;
  GQueue scheduled_sources;
};

struct _GumQuickInt64
{
  gint64 value;
};

struct _GumQuickUInt64
{
  guint64 value;
};

struct _GumQuickNativePointer
{
  gpointer value;
};

struct _GumQuickNativeResource
{
  GumQuickNativePointer native_pointer;

  gint ref_count;
  GDestroyNotify notify;
};

struct _GumQuickNativeCallback
{
  GumQuickNativePointer native_pointer;

  JSValue wrapper;
  JSValue func;
  ffi_closure * closure;
  ffi_cif cif;
  ffi_type ** atypes;
  GSList * data;

  GumQuickCore * core;
};

G_GNUC_INTERNAL void _gum_quick_core_init (GumQuickCore * self,
    GumQjsScript * script, JSContext * ctx, JSValue ns, GRecMutex * mutex,
    GumESProgram * program, GumQuickLogEmitter log_emitter,
    GumQuickErrorEmitter error_emitter, gpointer emitter_data,
    GumScriptScheduler * scheduler);

G_GNUC_INTERNAL gboolean _gum_quick_core_flush (GumQuickCore * self,
    GumQuickFlushNotify flush_notify, gpointer flush_data,
    GDestroyNotify flush_data_destroy);
G_GNUC_INTERNAL void _gum_quick_core_dispose (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_finalize (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_pin (GumQuickCore * self);
G_GNUC_INTERNAL void _gum_quick_core_unpin (GumQuickCore * self);

G_GNUC_INTERNAL void _gum_quick_core_on_unhandled_exception (
    GumQuickCore * self, JSValue exception);

G_GNUC_INTERNAL void _gum_quick_core_store_module_data (GumQuickCore * self,
    const gchar * key, gpointer value);
G_GNUC_INTERNAL gpointer _gum_quick_core_load_module_data (GumQuickCore * self,
    const gchar * key);

G_GNUC_INTERNAL gboolean _gum_quick_cancellable_unwrap (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GCancellable ** out_cancellable);

G_GNUC_INTERNAL void _gum_quick_scope_enter (GumQuickScope * self,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_scope_suspend (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_resume (GumQuickScope * self);
G_GNUC_INTERNAL JSValue _gum_quick_scope_call (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL gboolean _gum_quick_scope_call_void (GumQuickScope * self,
    JSValueConst func_obj, JSValueConst this_obj, int argc,
    JSValueConst * argv);
G_GNUC_INTERNAL void _gum_quick_scope_catch_and_emit (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_perform_pending_io (GumQuickScope * self);
G_GNUC_INTERNAL void _gum_quick_scope_leave (GumQuickScope * self);

G_END_DECLS

#endif
