/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm.h"

#include "gumquickvm-priv.h"
#include "gumquickchecksum.h"
#include "gumquickcore.h"
#include "gumquickdbus.h"
#include "gumquickesm.h"
#include "gumquickfile.h"
#include "gumquickfilemonitor.h"
#include "gumquickfs.h"
#include "gumquickglib.h"
#include "gumquicksocket.h"
#include "gumquickstream.h"
#include "gumquicksubprocess.h"
#include "gumquickvalue.h"
#include "gumquickvariant.h"
#ifdef HAVE_SQLITE
# include "gumquickdatabase.h"
#endif

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

GQuark
gum_error_quark (void)
{
  return g_quark_from_static_string ("gum-error-quark");
}

typedef struct _GumQuickUserDataBox GumQuickUserDataBox;
typedef struct _GumQuickHostEntry GumQuickHostEntry;
typedef struct _GumQuickBindingEntry GumQuickBindingEntry;
typedef struct _GumQuickAsyncCallBox GumQuickAsyncCallBox;
typedef struct _GumQuickAsyncCallDispatch GumQuickAsyncCallDispatch;
typedef struct _GumLogHandlerBox GumLogHandlerBox;
typedef struct _GumErrorHandlerBox GumErrorHandlerBox;
typedef struct _GumLogDispatch GumLogDispatch;
typedef struct _GumErrorDispatch GumErrorDispatch;

enum
{
  GUM_INTERRUPT_NONE    = 0,
  GUM_INTERRUPT_ONCE    = 1,
  GUM_INTERRUPT_FOREVER = 2,
};

#define GUM_INTERRUPT_STATE_MASK 0x03
#define GUM_INTERRUPT_EXECUTING  0x04

struct _GumLogHandlerBox
{
  gint ref_count;
  GumQuickLogHandler handler;
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumErrorHandlerBox
{
  gint ref_count;
  GumQuickErrorHandler handler;
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumLogDispatch
{
  GumQuickVm * vm;
  GumQuickLogLevel level;
  gchar * text;
};

struct _GumErrorDispatch
{
  GumQuickVm * vm;
  gchar * message;
  gchar * stack;
  gchar * file_name;
  gint line_number;
  gint column_number;
};

struct _GumQuickVm
{
  GObject parent;

  GMainContext * js_context;      /* reffed for VM lifetime; safe for quit() */
  GMainContext * creator_context;
  gpointer owner_thread;          /* atomic GThread* for non-threaded VMs */
  gboolean threaded;

  GMutex thread_mutex;
  GThread * js_thread;            /* atomic GThread* for threaded VMs */
  GMainLoop * js_loop;            /* protected by thread_mutex */
  gboolean thread_stopped;        /* protected by thread_mutex */

  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  GRecMutex scope_mutex;
  GumQuickCore core;
  GumQuickFile file;
  GumQuickFs fs;
  GumQuickFileMonitorModule file_monitor;
  GumQuickChecksum checksum;
  GumQuickStream stream;
  GumQuickSocket socket;
#ifdef HAVE_SQLITE
  GumQuickDatabase database;
#endif
  GumQuickGlib glib;
  GumQuickSubprocess subprocess;
  GumQuickDBus dbus;

  gint loaded;                    /* atomic: JS context initialized & active */
  gint unloading;                 /* atomic: flush/unload started */
  gint unloaded;                  /* atomic: JS context destroyed */
  gint closing;                   /* atomic: teardown started */
  gint closed;                    /* atomic: teardown complete */
  gint quit_requested;            /* atomic flag for gum_quick_vm_run / quit */
  gint interrupt_state;           /* atomic: low 2 bits = kind, bit 2 = executing */

  GMutex unload_mutex;
  GCond unload_cond;

  GMutex handler_mutex;
  GumLogHandlerBox * log_box;
  GumErrorHandlerBox * error_box;

  GMutex process_mutex;
  gchar ** script_args;
  gchar * script_path;
  gint exit_code;                 /* atomic */
  gint exit_requested;            /* atomic boolean */

  GMutex state_mutex;
  gboolean flushed;               /* protected by state_mutex */
  GPtrArray * user_data_boxes;
  GPtrArray * bindings;
  GHashTable * callbacks;
  GHashTable * promises;
  GArray * deferred_free_vals;          /* JSValue handles awaiting JS-thread free */
  GArray * deferred_abandoned_promises; /* GumAbandonedPromiseEntry awaiting drain */
  GPtrArray * pending_sync_sources;     /* reffed GSource* for cross-thread run_sync */

  JSClassID async_call_box_class;
  JSClassID host_entry_box_class;
  JSClassID host_ctor_class;
};

struct _GumQuickUserDataBox
{
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumQuickHostEntry
{
  GumQuickVm * vm;
  gchar * name;
  GumQuickFunc func;
  gint length;
  gpointer user_data;
};

struct _GumQuickBindingEntry
{
  GumQuickBindingDef def;
  gpointer user_data;
  gboolean flushed;
  gboolean disposed;
};

struct _GumQuickCallback
{
  gint ref_count;
  GWeakRef vm_ref;
  JSValue func;
};

struct _GumQuickPromise
{
  gint ref_count;
  GWeakRef vm_ref;
  JSValue resolve_fn;
  JSValue reject_fn;
};

struct _GumQuickAsyncCallBox
{
  GWeakRef vm_ref;
  GMainContext * reply_context;
  gboolean dispatch_reply_async;
  GumQuickAsyncCallReady callback;
  gpointer user_data;
  GDestroyNotify destroy;
};

struct _GumQuickAsyncCallDispatch
{
  GumQuickAsyncCallReady callback;
  GVariant * result;
  GError * error;
  gpointer user_data;
  GDestroyNotify destroy;
};

G_DEFINE_TYPE (GumQuickVm, gum_quick_vm, G_TYPE_OBJECT)

static void gum_quick_vm_dispose (GObject * object);
static void gum_quick_vm_finalize (GObject * object);
static void gum_quick_vm_flush_host_state (GumQuickVm * self);
static void gum_quick_vm_dispose_host_bindings (GumQuickVm * self);
static void gum_quick_vm_destroy_js_context (GumQuickVm * self);
static void gum_quick_vm_do_start_unload (GumQuickVm * self, gpointer unused);
static void gum_quick_vm_try_unload (GumQuickVm * self);
static void gum_quick_vm_close_internal (GumQuickVm * self);
static void gum_quick_vm_emit_log (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
static void gum_quick_vm_emit_error (const GumQuickErrorInfo * info,
    gpointer user_data);
static int gum_quick_vm_interrupt_handler (JSRuntime * runtime, void * opaque);

static void gum_quick_user_data_box_free (GumQuickUserDataBox * box);
static void gum_quick_host_entry_free (GumQuickHostEntry * entry);
static void gum_quick_binding_entry_free (GumQuickBindingEntry * entry);

static void gum_quick_async_call_box_finalize (JSRuntime * rt, JSValue val);
static const JSClassDef gum_quick_async_call_box_def =
{
  .class_name = "GumQuickAsyncCallBox",
  .finalizer = gum_quick_async_call_box_finalize,
};

static void gum_quick_host_entry_finalize (JSRuntime * rt, JSValue val);
static const JSClassDef gum_quick_host_entry_box_def =
{
  .class_name = "GumQuickHostEntryBox",
  .finalizer = gum_quick_host_entry_finalize,
};

static JSValue gum_quick_vm_host_ctor_call (JSContext * ctx,
    JSValueConst func_obj, JSValueConst this_val, int argc,
    JSValueConst * argv, int flags);
static const JSClassDef gum_quick_host_ctor_def =
{
  .class_name = "GumQuickHostCtor",
  .finalizer = gum_quick_host_entry_finalize,
  .call = gum_quick_vm_host_ctor_call,
};

typedef struct
{
  JSValue resolve_fn;
  JSValue reject_fn;
} GumAbandonedPromiseEntry;

static void gum_quick_drain_deferred_op (GumQuickVm * vm, gpointer data);

/* ── Thread-affinity & cross-thread dispatch onto VM's bound GMainContext ── */

typedef void (* GumVmOpFunc) (GumQuickVm * vm, gpointer data);

typedef struct
{
  GumQuickVm * vm;
  GMainContext * js_ctx;
  GumVmOpFunc func;
  gpointer data;
  GDestroyNotify destroy;
} GumVmAsyncJob;

typedef struct
{
  gint ref_count;
  GumQuickVm * vm;
  GMainContext * js_ctx;
  GSource * source;
  GumVmOpFunc func;
  gpointer data;
  GMutex mutex;
  GCond cond;
  gboolean executed;
  gboolean done;
} GumVmSyncJob;

typedef struct
{
  GumQuickVm * vm;
  GMainContext * js_context;
  GMainLoop * js_loop;
} GumBgLoopStartData;

static gpointer
gum_quick_vm_run_bg_loop (gpointer user_data)
{
  GumBgLoopStartData * d = user_data;
  GumQuickVm * self = d->vm;
  GMainContext * ctx = d->js_context;
  GMainLoop * loop = d->js_loop;

  g_slice_free (GumBgLoopStartData, d);

  /* Publication barrier: ensure start_bg_thread() published self->js_thread. */
  g_mutex_lock (&self->thread_mutex);
  g_mutex_unlock (&self->thread_mutex);

  g_main_context_push_thread_default (ctx);
  g_main_loop_run (loop);
  g_main_context_pop_thread_default (ctx);

  g_main_loop_unref (loop);
  g_main_context_unref (ctx);
  return NULL;
}

static gboolean
gum_quick_vm_quit_bg_loop (GMainLoop * loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

static void
gum_quick_vm_start_bg_thread (GumQuickVm * self)
{
  if (!self->threaded || g_atomic_pointer_get (&self->js_thread) != NULL)
    return;

  g_mutex_lock (&self->thread_mutex);
  if (!self->thread_stopped && self->js_thread == NULL)
  {
    GumBgLoopStartData * d = g_slice_new (GumBgLoopStartData);
    self->js_loop = g_main_loop_new (self->js_context, TRUE);
    d->vm = self;
    d->js_context = g_main_context_ref (self->js_context);
    d->js_loop = g_main_loop_ref (self->js_loop);
    g_atomic_pointer_set (&self->js_thread,
        g_thread_new ("gum-js-loop", gum_quick_vm_run_bg_loop, d));
  }
  g_mutex_unlock (&self->thread_mutex);
}

static void
gum_quick_vm_stop_bg_thread (GumQuickVm * self)
{
  GThread * js_thread;
  GMainLoop * loop;

  g_mutex_lock (&self->thread_mutex);
  self->thread_stopped = TRUE;
  js_thread = g_atomic_pointer_get (&self->js_thread);
  loop = g_steal_pointer (&self->js_loop);
  g_atomic_pointer_set (&self->js_thread, NULL);
  g_mutex_unlock (&self->thread_mutex);

  if (js_thread == NULL)
    return;

  if (g_thread_self () == js_thread)
  {
    /* Avoid EDEADLK self-join when teardown runs on the background thread itself. */
    g_main_loop_quit (loop);
    g_main_loop_unref (loop);
    g_thread_unref (js_thread);
  }
  else
  {
    GSource * src = g_idle_source_new ();
    g_source_set_priority (src, G_PRIORITY_LOW);
    g_source_set_callback (src, (GSourceFunc) gum_quick_vm_quit_bg_loop,
        g_main_loop_ref (loop), (GDestroyNotify) g_main_loop_unref);
    g_source_attach (src, self->js_context);
    g_source_unref (src);
    g_main_context_wakeup (self->js_context);

    g_thread_join (js_thread);
    g_main_loop_unref (loop);
  }
}

static gboolean
gum_quick_vm_is_live (GumQuickVm * self)
{
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return FALSE;

  return g_atomic_int_get (&self->loaded) &&
      !g_atomic_int_get (&self->unloading) &&
      !g_atomic_int_get (&self->unloaded);
}

static gboolean
gum_quick_vm_is_on_js_thread (GumQuickVm * self)
{
  if (g_atomic_int_get (&self->closed))
    return FALSE;

  if (self->threaded)
  {
    GThread * js_thread = g_atomic_pointer_get (&self->js_thread);
    return js_thread != NULL && js_thread == g_thread_self ();
  }

  return g_atomic_pointer_get (&self->owner_thread) == g_thread_self ();
}

static gboolean
gum_quick_vm_is_live_in_scope (GumQuickVm * self)
{
  if (!gum_quick_vm_is_live (self) || !gum_quick_vm_is_on_js_thread (self))
    return FALSE;
  return self->core.current_scope != NULL && self->ctx != NULL;
}

static gboolean
gum_quick_vm_run_async_job (GumVmAsyncJob * job)
{
  g_main_context_push_thread_default (job->js_ctx);
  job->func (job->vm, job->data);
  g_main_context_pop_thread_default (job->js_ctx);

  return G_SOURCE_REMOVE;
}

static void
gum_quick_vm_async_job_free (GumVmAsyncJob * job)
{
  if (job->destroy != NULL)
    job->destroy (job->data);
  g_clear_pointer (&job->js_ctx, g_main_context_unref);
  g_object_unref (job->vm);
  g_free (job);
}

static void
gum_quick_vm_post_job_ex (GumQuickVm * self,
                        GumVmOpFunc func,
                        gpointer data,
                        GDestroyNotify destroy,
                        gboolean allow_during_closing)
{
  GMainContext * js_ctx;
  GumVmAsyncJob * job;
  GSource * src;

  g_mutex_lock (&self->state_mutex);
  if (g_atomic_int_get (&self->closed) || self->js_context == NULL)
  {
    g_mutex_unlock (&self->state_mutex);
    if (destroy != NULL)
      destroy (data);
    return;
  }

  js_ctx = g_main_context_ref (self->js_context);
  job = g_new (GumVmAsyncJob, 1);
  job->vm = g_object_ref (self);
  job->js_ctx = js_ctx;
  job->func = func;
  job->data = data;
  job->destroy = destroy;

  src = g_idle_source_new ();
  g_source_set_callback (src, (GSourceFunc) gum_quick_vm_run_async_job, job,
      (GDestroyNotify) gum_quick_vm_async_job_free);
  g_source_attach (src, js_ctx);
  g_mutex_unlock (&self->state_mutex);

  g_source_unref (src);
  g_main_context_wakeup (self->js_context);

  if (self->threaded && (allow_during_closing || !g_atomic_int_get (&self->closing)))
    gum_quick_vm_start_bg_thread (self);
}

static void
gum_quick_vm_post_job (GumQuickVm * self,
                     GumVmOpFunc func,
                     gpointer data,
                     GDestroyNotify destroy)
{
  gum_quick_vm_post_job_ex (self, func, data, destroy, FALSE);
}

static void
gum_quick_vm_sync_job_unref (GumVmSyncJob * job)
{
  if (!g_atomic_int_dec_and_test (&job->ref_count))
    return;
  g_cond_clear (&job->cond);
  g_mutex_clear (&job->mutex);
  g_clear_pointer (&job->js_ctx, g_main_context_unref);
  g_object_unref (job->vm);
  g_free (job);
}

static void
gum_quick_vm_sync_job_source_destroy (GumVmSyncJob * job)
{
  g_mutex_lock (&job->vm->state_mutex);
  if (job->source != NULL)
  {
    g_ptr_array_remove_fast (job->vm->pending_sync_sources, job->source);
    job->source = NULL;
  }
  g_mutex_unlock (&job->vm->state_mutex);

  /* If js_ctx tears down before dispatch, wake waiting caller so it never hangs. */
  g_mutex_lock (&job->mutex);
  if (!job->done)
  {
    job->done = TRUE;
    g_cond_signal (&job->cond);
  }
  g_mutex_unlock (&job->mutex);
  gum_quick_vm_sync_job_unref (job);
}

static gboolean
gum_quick_vm_run_sync_job (GumVmSyncJob * job)
{
  g_main_context_push_thread_default (job->js_ctx);
  job->func (job->vm, job->data);
  g_main_context_pop_thread_default (job->js_ctx);

  g_mutex_lock (&job->mutex);
  job->executed = TRUE;
  job->done = TRUE;
  g_cond_signal (&job->cond);
  g_mutex_unlock (&job->mutex);

  return G_SOURCE_REMOVE;
}

static gboolean
gum_quick_vm_run_sync (GumQuickVm * self,
                     GumVmOpFunc func,
                     gpointer data)
{
  GMainContext * js_ctx;
  GumVmSyncJob * job;
  GSource * src;
  gboolean executed;

  if (g_atomic_int_get (&self->closed) || self->js_context == NULL)
    return FALSE;

  js_ctx = g_main_context_ref (self->js_context);

  if (gum_quick_vm_is_on_js_thread (self))
  {
    g_main_context_push_thread_default (js_ctx);
    func (self, data);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
    return TRUE;
  }

  /* Cross-thread sync call: execute strictly on the VM's bound GMainContext thread. */
  g_mutex_lock (&self->state_mutex);
  if (g_atomic_int_get (&self->closed))
  {
    g_mutex_unlock (&self->state_mutex);
    g_main_context_unref (js_ctx);
    return FALSE;
  }

  job = g_new0 (GumVmSyncJob, 1);
  job->ref_count = 2; /* caller + GSource destroy notify */
  job->vm = g_object_ref (self);
  job->js_ctx = js_ctx;
  job->func = func;
  job->data = data;
  g_mutex_init (&job->mutex);
  g_cond_init (&job->cond);

  src = g_idle_source_new ();
  job->source = src;
  g_source_set_callback (src, (GSourceFunc) gum_quick_vm_run_sync_job, job,
      (GDestroyNotify) gum_quick_vm_sync_job_source_destroy);
  g_ptr_array_add (self->pending_sync_sources, g_source_ref (src));
  g_source_attach (src, js_ctx);
  g_mutex_unlock (&self->state_mutex);

  g_source_unref (src);
  g_main_context_wakeup (self->js_context);

  if (self->threaded && !g_atomic_int_get (&self->closing))
    gum_quick_vm_start_bg_thread (self);

  g_mutex_lock (&job->mutex);
  while (!job->done)
    g_cond_wait (&job->cond, &job->mutex);
  executed = job->executed;
  g_mutex_unlock (&job->mutex);

  gum_quick_vm_sync_job_unref (job);
  return executed;
}

/* ── Internal exception formatting & path traversal ──────────────────────── */

static void
gum_quick_set_error_from_exception (JSContext * ctx,
                                  JSValueConst exception,
                                  GError ** error)
{
  JSValue stack_val;
  const char * stack_str = NULL;
  const char * msg_str = NULL;

  if (error == NULL)
    return;

  stack_val = JS_GetPropertyStr (ctx, exception, "stack");
  if (!JS_IsException (stack_val) && JS_IsString (stack_val))
  {
    stack_str = JS_ToCString (ctx, stack_val);
    if (stack_str == NULL && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  else if (JS_IsException (stack_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }

  if (stack_str != NULL && stack_str[0] != '\0')
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, stack_str);
  }
  else
  {
    msg_str = JS_ToCString (ctx, exception);
    if (msg_str == NULL && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg_str != NULL ? msg_str : "JavaScript exception");
  }

  if (stack_str != NULL)
    JS_FreeCString (ctx, stack_str);
  if (msg_str != NULL)
    JS_FreeCString (ctx, msg_str);
  JS_FreeValue (ctx, stack_val);
}

static gboolean
gum_quick_resolve_path (JSContext * ctx,
                      const gchar * path,
                      JSValue * out_parent,
                      JSValue * out_value,
                      gboolean * out_had_parent,
                      GError ** error)
{
  gchar ** parts;
  guint count, i;
  JSValue cur;
  JSValue parent = JS_UNDEFINED;

  if (path == NULL || path[0] == '\0')
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "empty JS path");
    return FALSE;
  }

  parts = g_strsplit (path, ".", -1);
  count = g_strv_length (parts);
  cur = JS_GetGlobalObject (ctx);

  for (i = 0; i < count; i++)
  {
    JSValue next;

    if (parts[i][0] == '\0')
    {
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid JS path '%s'", path);
      return FALSE;
    }

    if (JS_IsNull (cur) || JS_IsUndefined (cur))
    {
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      g_set_error (error, GUM_ERROR, GUM_ERROR_NOT_FOUND,
          "JS path '%s' is undefined", path);
      return FALSE;
    }

    next = JS_GetPropertyStr (ctx, cur, parts[i]);
    if (JS_IsException (next))
    {
      JSValue exc = JS_GetException (ctx);
      gum_quick_set_error_from_exception (ctx, exc, error);
      JS_FreeValue (ctx, exc);
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      return FALSE;
    }

    JS_FreeValue (ctx, parent);
    parent = cur;
    cur = next;
  }

  g_strfreev (parts);

  if (out_had_parent != NULL)
    *out_had_parent = (count > 1);

  if (out_parent != NULL)
    *out_parent = parent;
  else
    JS_FreeValue (ctx, parent);

  *out_value = cur;
  return TRUE;
}

static JSValue *
gum_quick_unpack_call_args (JSContext * ctx,
                          GVariant * args,
                          int * out_argc)
{
  if (args == NULL)
  {
    *out_argc = 0;
    return NULL;
  }

  if (g_variant_is_of_type (args, G_VARIANT_TYPE_TUPLE))
  {
    gsize n = g_variant_n_children (args);
    JSValue * argv = (n > 0) ? g_new (JSValue, n) : NULL;
    for (gsize i = 0; i < n; i++)
    {
      GVariant * child = g_variant_get_child_value (args, i);
      argv[i] = gum_quick_variant_to_js (ctx, child);
      g_variant_unref (child);
    }
    *out_argc = (int) n;
    return argv;
  }

  JSValue * argv = g_new (JSValue, 1);
  argv[0] = gum_quick_variant_to_js (ctx, args);
  *out_argc = 1;
  return argv;
}

static void
gum_quick_free_call_args (JSContext * ctx,
                        JSValue * argv,
                        int argc)
{
  for (int i = 0; i < argc; i++)
    JS_FreeValue (ctx, argv[i]);
  g_free (argv);
}

/* ── GumQuickVm GObject lifecycle ──────────────────────────────────────────── */

static void
gum_quick_vm_class_init (GumQuickVmClass * klass)
{
  GObjectClass * object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = gum_quick_vm_dispose;
  object_class->finalize = gum_quick_vm_finalize;
}

static void
gum_quick_vm_init (GumQuickVm * self)
{
  g_mutex_init (&self->thread_mutex);
  g_rec_mutex_init (&self->scope_mutex);
  g_mutex_init (&self->unload_mutex);
  g_cond_init (&self->unload_cond);
  g_mutex_init (&self->handler_mutex);
  g_mutex_init (&self->process_mutex);
  g_mutex_init (&self->state_mutex);
  self->user_data_boxes = g_ptr_array_new_with_free_func (
      (GDestroyNotify) gum_quick_user_data_box_free);
  self->bindings = g_ptr_array_new_with_free_func (
      (GDestroyNotify) gum_quick_binding_entry_free);
  self->callbacks = g_hash_table_new (NULL, NULL);
  self->promises = g_hash_table_new (NULL, NULL);
  self->deferred_free_vals = g_array_new (FALSE, FALSE, sizeof (JSValue));
  self->deferred_abandoned_promises =
      g_array_new (FALSE, FALSE, sizeof (GumAbandonedPromiseEntry));
  self->pending_sync_sources = g_ptr_array_new_with_free_func (
      (GDestroyNotify) g_source_unref);
}

static GumLogHandlerBox *
gum_log_handler_box_ref (GumLogHandlerBox * box)
{
  if (box != NULL)
    g_atomic_int_inc (&box->ref_count);
  return box;
}

static void
gum_log_handler_box_unref (GumLogHandlerBox * box)
{
  if (box == NULL || !g_atomic_int_dec_and_test (&box->ref_count))
    return;
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_slice_free (GumLogHandlerBox, box);
}

static GumErrorHandlerBox *
gum_error_handler_box_ref (GumErrorHandlerBox * box)
{
  if (box != NULL)
    g_atomic_int_inc (&box->ref_count);
  return box;
}

static void
gum_error_handler_box_unref (GumErrorHandlerBox * box)
{
  if (box == NULL || !g_atomic_int_dec_and_test (&box->ref_count))
    return;
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_slice_free (GumErrorHandlerBox, box);
}

static gboolean
gum_quick_vm_do_emit_log (GumLogDispatch * d)
{
  GumQuickVm * self = d->vm;
  GumLogHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_log_handler_box_ref (self->log_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    box->handler (d->level, d->text, box->data);
    gum_log_handler_box_unref (box);
  }
  return G_SOURCE_REMOVE;
}

static void
gum_quick_log_dispatch_free (GumLogDispatch * d)
{
  g_free (d->text);
  g_object_unref (d->vm);
  g_slice_free (GumLogDispatch, d);
}

static void
gum_quick_vm_emit_log (GumQuickLogLevel level,
                     const gchar * text,
                     gpointer user_data)
{
  GumQuickVm * self = user_data;

  if (!self->threaded)
  {
    GumLogHandlerBox * box;

    g_mutex_lock (&self->handler_mutex);
    box = gum_log_handler_box_ref (self->log_box);
    g_mutex_unlock (&self->handler_mutex);

    if (box != NULL)
    {
      box->handler (level, text, box->data);
      gum_log_handler_box_unref (box);
    }
    return;
  }

  GMainContext * target_ctx = NULL;
  g_mutex_lock (&self->state_mutex);
  if (self->creator_context != NULL)
    target_ctx = g_main_context_ref (self->creator_context);
  g_mutex_unlock (&self->state_mutex);
  if (target_ctx == NULL)
    return;

  GumLogDispatch * d = g_slice_new (GumLogDispatch);
  d->vm = g_object_ref (self);
  d->level = level;
  d->text = g_strdup (text);

  GSource * source = g_idle_source_new ();
  g_source_set_callback (source, (GSourceFunc) gum_quick_vm_do_emit_log,
      d, (GDestroyNotify) gum_quick_log_dispatch_free);
  g_source_attach (source, target_ctx);
  g_source_unref (source);
  g_main_context_unref (target_ctx);
}

static gboolean
gum_quick_vm_do_emit_error (GumErrorDispatch * d)
{
  GumQuickVm * self = d->vm;
  GumErrorHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_error_handler_box_ref (self->error_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    GumQuickErrorInfo info = {
      .message = d->message,
      .stack = d->stack,
      .file_name = d->file_name,
      .line_number = d->line_number,
      .column_number = d->column_number,
    };
    box->handler (&info, box->data);
    gum_error_handler_box_unref (box);
  }
  return G_SOURCE_REMOVE;
}

static void
gum_quick_error_dispatch_free (GumErrorDispatch * d)
{
  g_free (d->message);
  g_free (d->stack);
  g_free (d->file_name);
  g_object_unref (d->vm);
  g_slice_free (GumErrorDispatch, d);
}

static void
gum_quick_vm_emit_error (const GumQuickErrorInfo * info,
                       gpointer user_data)
{
  GumQuickVm * self = user_data;

  if (!self->threaded)
  {
    GumErrorHandlerBox * box;

    g_mutex_lock (&self->handler_mutex);
    box = gum_error_handler_box_ref (self->error_box);
    g_mutex_unlock (&self->handler_mutex);

    if (box != NULL)
    {
      box->handler (info, box->data);
      gum_error_handler_box_unref (box);
    }
    return;
  }

  GMainContext * target_ctx = NULL;
  g_mutex_lock (&self->state_mutex);
  if (self->creator_context != NULL)
    target_ctx = g_main_context_ref (self->creator_context);
  g_mutex_unlock (&self->state_mutex);
  if (target_ctx == NULL)
    return;

  GumErrorDispatch * d = g_slice_new (GumErrorDispatch);
  d->vm = g_object_ref (self);
  d->message = g_strdup (info->message);
  d->stack = g_strdup (info->stack);
  d->file_name = g_strdup (info->file_name);
  d->line_number = info->line_number;
  d->column_number = info->column_number;

  GSource * source = g_idle_source_new ();
  g_source_set_callback (source, (GSourceFunc) gum_quick_vm_do_emit_error,
      d, (GDestroyNotify) gum_quick_error_dispatch_free);
  g_source_attach (source, target_ctx);
  g_source_unref (source);
  g_main_context_unref (target_ctx);
}

static void
gum_quick_vm_set_interrupt_forever (GumQuickVm * self)
{
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_FOREVER;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

static int
gum_quick_vm_interrupt_handler (JSRuntime * runtime,
                              void * opaque)
{
  GumQuickVm * self = opaque;
  gint old_val;

  (void) runtime;

  do
  {
    gint kind;

    old_val = g_atomic_int_get (&self->interrupt_state);
    kind = old_val & GUM_INTERRUPT_STATE_MASK;
    if (kind == GUM_INTERRUPT_NONE)
      return 0;
    if (kind == GUM_INTERRUPT_FOREVER)
      return 1;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE));

  return 1;
}

void
_gum_quick_vm_on_scope_entered (GumQuickVm * self)
{
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val | GUM_INTERRUPT_EXECUTING;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

void
_gum_quick_vm_on_scope_left (GumQuickVm * self)
{
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val & ~GUM_INTERRUPT_EXECUTING;
    if ((new_val & GUM_INTERRUPT_STATE_MASK) == GUM_INTERRUPT_ONCE)
      new_val = (new_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

static void
gum_quick_vm_flush_host_state (GumQuickVm * self)
{
  JSContext * ctx = self->ctx;
  GumQuickCore * core = &self->core;
  GArray * cb_vals = NULL;
  GArray * promise_vals = NULL;
  guint promise_count = 0;
  GHashTableIter iter;
  gpointer key;

  /* Phase 2 (flush): cancel pending work on all external bindings in reverse order. */
  for (gint i = (gint) self->bindings->len - 1; i >= 0; i--)
  {
    void (* flush_fn) (GumQuickVm *, JSContext *, gpointer) = NULL;
    gpointer ud = NULL;

    g_mutex_lock (&self->state_mutex);
    if ((guint) i < self->bindings->len)
    {
      GumQuickBindingEntry * b = g_ptr_array_index (self->bindings, (guint) i);
      if (!b->flushed)
      {
        b->flushed = TRUE;
        flush_fn = b->def.flush;
        ud = b->user_data;
      }
    }
    g_mutex_unlock (&self->state_mutex);

    if (flush_fn != NULL)
      flush_fn (self, ctx, ud);
  }

  /* Copy JSValue handles by value under lock so unlocking never races worker unrefs or GC. */
  g_mutex_lock (&self->state_mutex);
  self->flushed = TRUE;

  if (g_hash_table_size (self->callbacks) > 0 ||
      self->deferred_free_vals->len > 0)
  {
    cb_vals = g_array_sized_new (FALSE, FALSE, sizeof (JSValue),
        g_hash_table_size (self->callbacks) + self->deferred_free_vals->len);
    g_hash_table_iter_init (&iter, self->callbacks);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      GumQuickCallback * cb = key;
      JSValue fn = cb->func;
      cb->func = JS_UNDEFINED;
      if (!JS_IsUndefined (fn))
        g_array_append_val (cb_vals, fn);
    }
    g_hash_table_remove_all (self->callbacks);

    if (self->deferred_free_vals->len > 0)
    {
      g_array_append_vals (cb_vals, self->deferred_free_vals->data,
          self->deferred_free_vals->len);
      g_array_set_size (self->deferred_free_vals, 0);
    }
  }

  promise_count = g_hash_table_size (self->promises) +
      self->deferred_abandoned_promises->len;
  if (promise_count > 0)
  {
    promise_vals = g_array_sized_new (FALSE, FALSE, sizeof (JSValue),
        promise_count * 2);
    g_hash_table_iter_init (&iter, self->promises);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      GumQuickPromise * p = key;
      JSValue rf = p->resolve_fn;
      JSValue jf = p->reject_fn;
      p->resolve_fn = JS_UNDEFINED;
      p->reject_fn = JS_UNDEFINED;
      g_array_append_val (promise_vals, rf);
      g_array_append_val (promise_vals, jf);
    }
    g_hash_table_remove_all (self->promises);

    for (guint i = 0; i < self->deferred_abandoned_promises->len; i++)
    {
      GumAbandonedPromiseEntry * e = &g_array_index (
          self->deferred_abandoned_promises, GumAbandonedPromiseEntry, i);
      g_array_append_val (promise_vals, e->resolve_fn);
      g_array_append_val (promise_vals, e->reject_fn);
    }
    g_array_set_size (self->deferred_abandoned_promises, 0);
  }

  g_mutex_unlock (&self->state_mutex);

  if (cb_vals != NULL)
  {
    for (guint i = 0; i < cb_vals->len; i++)
      JS_FreeValue (ctx, g_array_index (cb_vals, JSValue, i));
    g_array_unref (cb_vals);
  }

  if (promise_vals != NULL)
  {
    for (guint i = 0; i < promise_vals->len; i++)
      JS_FreeValue (ctx, g_array_index (promise_vals, JSValue, i));
    g_array_unref (promise_vals);

    for (guint i = 0; i < promise_count; i++)
      _gum_quick_core_unpin (core);
  }
}

static void
gum_quick_vm_dispose_host_bindings (GumQuickVm * self)
{
  JSContext * ctx = self->ctx;

  /* Phase 3 (dispose): runs right before JS_FreeContext(). */
  for (gint i = (gint) self->bindings->len - 1; i >= 0; i--)
  {
    void (* dispose_fn) (GumQuickVm *, JSContext *, gpointer) = NULL;
    gpointer ud = NULL;

    g_mutex_lock (&self->state_mutex);
    if ((guint) i < self->bindings->len)
    {
      GumQuickBindingEntry * b = g_ptr_array_index (self->bindings, (guint) i);
      if (!b->disposed)
      {
        b->disposed = TRUE;
        dispose_fn = b->def.dispose;
        ud = b->user_data;
      }
    }
    g_mutex_unlock (&self->state_mutex);

    if (dispose_fn != NULL)
      dispose_fn (self, ctx, ud);
  }
}

static void
gum_quick_vm_destroy_js_context (GumQuickVm * self)
{
  GumQuickCore * core = &self->core;

  if (self->ctx == NULL)
    return;

  {
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);

    gum_quick_vm_flush_host_state (self);
    gum_quick_vm_dispose_host_bindings (self);

    _gum_quick_dbus_dispose (&self->dbus);
    _gum_quick_subprocess_dispose (&self->subprocess);
    _gum_quick_file_monitor_dispose (&self->file_monitor);
    _gum_quick_fs_dispose (&self->fs);
    _gum_quick_glib_dispose (&self->glib);
#ifdef HAVE_SQLITE
    _gum_quick_database_dispose (&self->database);
#endif
    _gum_quick_socket_dispose (&self->socket);
    _gum_quick_stream_dispose (&self->stream);
    _gum_quick_checksum_dispose (&self->checksum);
    _gum_quick_file_dispose (&self->file);
    _gum_quick_core_dispose (core);

    _gum_quick_scope_leave (&scope);
  }

  {
    GumQuickScope scope = GUM_QUICK_SCOPE_INIT (core);

    core->current_scope = &scope;

    gum_es_program_free (self->program, self->ctx);
    self->program = NULL;

    JS_FreeContext (self->ctx);
    self->ctx = NULL;

    JS_SetInterruptHandler (self->rt, NULL, NULL);
    g_atomic_int_set (&self->interrupt_state, GUM_INTERRUPT_NONE);

    JS_FreeRuntime (self->rt);
    self->rt = NULL;

    core->current_scope = NULL;
  }

  _gum_quick_dbus_finalize (&self->dbus);
  _gum_quick_subprocess_finalize (&self->subprocess);
  _gum_quick_file_monitor_finalize (&self->file_monitor);
  _gum_quick_fs_finalize (&self->fs);
  _gum_quick_glib_finalize (&self->glib);
#ifdef HAVE_SQLITE
  _gum_quick_database_finalize (&self->database);
#endif
  _gum_quick_socket_finalize (&self->socket);
  _gum_quick_stream_finalize (&self->stream);
  _gum_quick_checksum_finalize (&self->checksum);
  _gum_quick_file_finalize (&self->file);
  _gum_quick_core_finalize (core);
}

static void
gum_quick_vm_try_unload (GumQuickVm * self)
{
  GumQuickScope scope;
  gboolean success;

  if (g_atomic_int_get (&self->unloaded))
    return;

  if (self->ctx == NULL)
  {
    g_mutex_lock (&self->unload_mutex);
    g_atomic_int_set (&self->loaded, FALSE);
    g_atomic_int_set (&self->unloaded, TRUE);
    g_cond_broadcast (&self->unload_cond);
    g_mutex_unlock (&self->unload_mutex);
    return;
  }

  _gum_quick_scope_enter (&scope, &self->core);

  gum_quick_vm_flush_host_state (self);

  _gum_quick_dbus_flush (&self->dbus);
  _gum_quick_subprocess_flush (&self->subprocess);
  _gum_quick_file_monitor_flush (&self->file_monitor);
  _gum_quick_glib_flush (&self->glib);
  _gum_quick_file_flush (&self->file);
  _gum_quick_socket_flush (&self->socket);
  _gum_quick_stream_flush (&self->stream);
  success = _gum_quick_core_flush (&self->core,
      (GumQuickFlushNotify) gum_quick_vm_try_unload,
      g_object_ref (self), g_object_unref);

  _gum_quick_scope_leave (&scope);

  if (success)
  {
    gum_quick_vm_destroy_js_context (self);

    g_mutex_lock (&self->unload_mutex);
    g_atomic_int_set (&self->loaded, FALSE);
    g_atomic_int_set (&self->unloaded, TRUE);
    g_cond_broadcast (&self->unload_cond);
    g_mutex_unlock (&self->unload_mutex);
  }
}

static void
gum_quick_vm_do_start_unload (GumQuickVm * self,
                            gpointer unused)
{
  (void) unused;

  if (!g_atomic_int_compare_and_exchange (&self->unloading, FALSE, TRUE))
    return;

  g_atomic_int_set (&self->interrupt_state, GUM_INTERRUPT_NONE);
  gum_quick_vm_try_unload (self);
}

static void
gum_quick_vm_close_internal (GumQuickVm * self)
{
  GMainContext * js_ctx;
  gboolean on_js;
  GPtrArray * sync_sources_to_cancel = NULL;
  GPtrArray * bindings_to_free;
  GPtrArray * user_data_to_free;

  /* Leave self->closed FALSE during unload so a concurrent owner-thread
   * gum_quick_vm_run() keeps pumping js_context until teardown completes. */
  if (!g_atomic_int_compare_and_exchange (&self->closing, FALSE, TRUE))
    return;

  js_ctx = (self->js_context != NULL)
      ? g_main_context_ref (self->js_context) : NULL;
  on_js = gum_quick_vm_is_on_js_thread (self);

  if (g_atomic_int_get (&self->loaded) || g_atomic_int_get (&self->unloading))
  {
    if (on_js && js_ctx != NULL)
    {
      g_main_context_push_thread_default (js_ctx);
      gum_quick_vm_do_start_unload (self, NULL);
      while (!g_atomic_int_get (&self->unloaded))
        g_main_context_iteration (js_ctx, TRUE);
      g_main_context_pop_thread_default (js_ctx);
    }
    else if (js_ctx != NULL)
    {
      gum_quick_vm_post_job_ex (self, gum_quick_vm_do_start_unload, NULL, NULL,
          TRUE);
      g_mutex_lock (&self->unload_mutex);
      while (!g_atomic_int_get (&self->unloaded))
        g_cond_wait (&self->unload_cond, &self->unload_mutex);
      g_mutex_unlock (&self->unload_mutex);
    }
  }
  else
  {
    g_atomic_int_set (&self->unloaded, TRUE);
  }

  /* Clear handlers so queued threaded log/error dispatches never fire post-close. */
  {
    GumLogHandlerBox * prev_log;
    GumErrorHandlerBox * prev_err;

    g_mutex_lock (&self->handler_mutex);
    prev_log = g_steal_pointer (&self->log_box);
    prev_err = g_steal_pointer (&self->error_box);
    g_mutex_unlock (&self->handler_mutex);

    gum_log_handler_box_unref (prev_log);
    gum_error_handler_box_unref (prev_err);
  }

  g_mutex_lock (&self->state_mutex);
  g_atomic_int_set (&self->closed, TRUE);
  g_atomic_int_set (&self->quit_requested, TRUE);
  self->flushed = TRUE;

  if (self->pending_sync_sources->len > 0)
  {
    sync_sources_to_cancel = self->pending_sync_sources;
    self->pending_sync_sources = g_ptr_array_new_with_free_func (
        (GDestroyNotify) g_source_unref);
  }
  g_mutex_unlock (&self->state_mutex);

  if (js_ctx != NULL)
    g_main_context_wakeup (js_ctx);

  if (sync_sources_to_cancel != NULL)
  {
    for (guint i = 0; i < sync_sources_to_cancel->len; i++)
      g_source_destroy (g_ptr_array_index (sync_sources_to_cancel, i));
    g_ptr_array_unref (sync_sources_to_cancel);
  }

  gum_quick_vm_stop_bg_thread (self);

  if (on_js && !self->threaded && js_ctx != NULL)
  {
    g_main_context_push_thread_default (js_ctx);
    while (g_main_context_iteration (js_ctx, FALSE))
    {
    }
    g_main_context_pop_thread_default (js_ctx);
  }

  g_clear_pointer (&js_ctx, g_main_context_unref);

  g_mutex_lock (&self->state_mutex);
  bindings_to_free = self->bindings;
  self->bindings = g_ptr_array_new_with_free_func (
      (GDestroyNotify) gum_quick_binding_entry_free);
  user_data_to_free = self->user_data_boxes;
  self->user_data_boxes = g_ptr_array_new_with_free_func (
      (GDestroyNotify) gum_quick_user_data_box_free);
  g_mutex_unlock (&self->state_mutex);

  /* Phase 4 (finalize): run binding finalizers & module destructors after JSRuntime teardown. */
  while (bindings_to_free->len > 0)
    g_ptr_array_remove_index (bindings_to_free, bindings_to_free->len - 1);
  g_ptr_array_unref (bindings_to_free);
  g_ptr_array_unref (user_data_to_free);
}

static void
gum_quick_vm_dispose (GObject * object)
{
  GumQuickVm * self = GUM_QUICK_VM (object);
  GMainContext * creator_ctx;

  gum_quick_vm_close_internal (self);

  g_mutex_lock (&self->state_mutex);
  creator_ctx = g_steal_pointer (&self->creator_context);
  g_mutex_unlock (&self->state_mutex);
  g_clear_pointer (&creator_ctx, g_main_context_unref);

  G_OBJECT_CLASS (gum_quick_vm_parent_class)->dispose (object);
}

static void
gum_quick_vm_finalize (GObject * object)
{
  GumQuickVm * self = GUM_QUICK_VM (object);

  g_clear_pointer (&self->deferred_free_vals, g_array_unref);
  g_clear_pointer (&self->deferred_abandoned_promises, g_array_unref);
  g_clear_pointer (&self->pending_sync_sources, g_ptr_array_unref);
  g_clear_pointer (&self->callbacks, g_hash_table_unref);
  g_clear_pointer (&self->promises, g_hash_table_unref);
  g_clear_pointer (&self->bindings, g_ptr_array_unref);
  g_clear_pointer (&self->user_data_boxes, g_ptr_array_unref);
  g_clear_pointer (&self->js_context, g_main_context_unref);
  g_strfreev (self->script_args);
  g_free (self->script_path);
  g_mutex_clear (&self->state_mutex);
  g_mutex_clear (&self->process_mutex);
  g_mutex_clear (&self->handler_mutex);
  g_cond_clear (&self->unload_cond);
  g_mutex_clear (&self->unload_mutex);
  g_rec_mutex_clear (&self->scope_mutex);
  g_mutex_clear (&self->thread_mutex);

  G_OBJECT_CLASS (gum_quick_vm_parent_class)->finalize (object);
}

typedef struct
{
  gboolean ok;
  GError * error;
} GumInitContextOp;

static void
gum_quick_vm_do_init_context (GumQuickVm * self,
                            gpointer data)
{
  GumInitContextOp * op = data;
  GumQuickCore * core = &self->core;
  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  JSValue global_obj, func_ctor, func_proto;
  GumQuickScope init_scope = GUM_QUICK_SCOPE_INIT (core);
  GumQuickScope scope;

  rt = JS_NewRuntime ();
  JS_SetRuntimeOpaque (rt, core);

  ctx = JS_NewContext (rt);
  JS_SetContextOpaque (ctx, core);

  program = gum_es_program_new_runtime (ctx);

  self->rt = rt;
  self->ctx = ctx;
  self->program = program;

  global_obj = JS_GetGlobalObject (ctx);

  _gum_quick_core_init (core, self, ctx, global_obj, &self->scope_mutex,
      program, gum_quick_vm_emit_log, gum_quick_vm_emit_error, self,
      self->js_context);

  core->current_scope = &init_scope;

  _gum_quick_file_init (&self->file, global_obj, core);
  _gum_quick_checksum_init (&self->checksum, global_obj, core);
  _gum_quick_stream_init (&self->stream, global_obj, core);
  _gum_quick_socket_init (&self->socket, global_obj, &self->stream, core);
#ifdef HAVE_SQLITE
  _gum_quick_database_init (&self->database, global_obj, core);
#endif
  _gum_quick_glib_init (&self->glib, global_obj, core);
  _gum_quick_fs_init (&self->fs, global_obj, core);
  _gum_quick_file_monitor_init (&self->file_monitor, global_obj, core);
  _gum_quick_subprocess_init (&self->subprocess, global_obj, core);
  _gum_quick_dbus_init (&self->dbus, global_obj, core);

  _gum_quick_core_store_module_data (core, "vm", self);

  JS_NewClassID (rt, &self->async_call_box_class);
  JS_NewClass (rt, self->async_call_box_class, &gum_quick_async_call_box_def);

  JS_NewClassID (rt, &self->host_entry_box_class);
  JS_NewClass (rt, self->host_entry_box_class, &gum_quick_host_entry_box_def);

  JS_NewClassID (rt, &self->host_ctor_class);
  JS_NewClass (rt, self->host_ctor_class, &gum_quick_host_ctor_def);
  func_ctor = JS_GetPropertyStr (ctx, global_obj, "Function");
  func_proto = JS_GetPropertyStr (ctx, func_ctor, "prototype");
  if (JS_IsObject (func_proto))
    JS_SetClassProto (ctx, self->host_ctor_class, func_proto);
  else
    JS_FreeValue (ctx, func_proto);
  JS_FreeValue (ctx, func_ctor);
  JS_FreeValue (ctx, global_obj);

  core->current_scope = NULL;

  JS_SetInterruptHandler (rt, gum_quick_vm_interrupt_handler, self);

  _gum_quick_scope_enter (&scope, core);
  op->ok = gum_es_program_load_runtime (program, ctx, &op->error);
  _gum_quick_scope_leave (&scope);

  if (op->ok)
  {
    g_atomic_int_set (&self->loaded, TRUE);
  }
  else
  {
    gum_quick_vm_destroy_js_context (self);
    g_atomic_int_set (&self->unloaded, TRUE);
  }
}

static GumQuickVm *
gum_quick_vm_new_internal (GMainContext * js_context,
                         gboolean threaded,
                         GError ** error)
{
  GumQuickVm * self;
  GumInitContextOp init_op = { 0 };

  self = g_object_new (GUM_TYPE_QUICK_VM, NULL);
  self->threaded = threaded;
  self->creator_context = g_main_context_ref_thread_default ();
  g_atomic_pointer_set (&self->owner_thread, g_thread_self ());

  if (threaded || js_context == NULL)
    self->js_context = g_main_context_new ();
  else
    self->js_context = g_main_context_ref (js_context);

  if (!gum_quick_vm_run_sync (self, gum_quick_vm_do_init_context, &init_op) ||
      !init_op.ok)
  {
    if (init_op.error != NULL)
      g_propagate_error (error, init_op.error);
    else
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Failed to initialize GumQuickVm");
    g_object_unref (self);
    return NULL;
  }

  return self;
}

GumQuickVm *
gum_quick_vm_new (GError ** error)
{
  return gum_quick_vm_new_internal (NULL, FALSE, error);
}

GumQuickVm *
gum_quick_vm_new_for_context (GMainContext * js_context,
                            GError ** error)
{
  if (js_context == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "js_context must not be NULL; use gum_quick_vm_new() for a private "
        "context or gum_quick_vm_new_for_default_context() explicitly");
    return NULL;
  }

  return gum_quick_vm_new_internal (js_context, FALSE, error);
}

GumQuickVm *
gum_quick_vm_new_for_default_context (GError ** error)
{
  return gum_quick_vm_new_internal (g_main_context_default (), FALSE, error);
}

GumQuickVm *
gum_quick_vm_new_for_loop (GMainLoop * loop,
                         GError ** error)
{
  if (loop == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "loop must not be NULL");
    return NULL;
  }

  return gum_quick_vm_new_internal (g_main_loop_get_context (loop), FALSE, error);
}

GumQuickVm *
gum_quick_vm_new_threaded (GError ** error)
{
  return gum_quick_vm_new_internal (NULL, TRUE, error);
}

void
gum_quick_vm_close (GumQuickVm * self)
{
  if (self == NULL)
    return;

  gum_quick_vm_close_internal (self);
  g_object_unref (self);
}

GMainContext *
gum_quick_vm_get_context (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  return g_atomic_int_get (&self->closed) ? NULL : self->js_context;
}

gboolean
gum_quick_vm_is_threaded (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  return self->threaded;
}

gboolean
gum_quick_vm_is_owner_thread (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (g_atomic_int_get (&self->closed) || self->js_context == NULL)
    return FALSE;
  return gum_quick_vm_is_on_js_thread (self);
}

void
gum_quick_vm_bind_current_thread (GumQuickVm * self)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (!self->threaded)
    g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
}

gboolean
gum_quick_vm_has_pending_activity (GumQuickVm * self)
{
  gboolean active = FALSE;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (g_atomic_int_get (&self->closed))
    return FALSE;

  g_rec_mutex_lock (&self->scope_mutex);
  if (self->ctx != NULL && g_atomic_int_get (&self->loaded) &&
      !g_atomic_int_get (&self->unloading))
  {
    GumQuickCore * core = &self->core;

    if (core->usage_count > 0 ||
        core->active_keepalive_timers > 0 ||
        (self->dbus.exports != NULL && self->dbus.exports->len > 0) ||
        (self->dbus.subscriptions != NULL && self->dbus.subscriptions->len > 0) ||
        (self->dbus.owned_names != NULL && self->dbus.owned_names->len > 0) ||
        (self->file_monitor.monitors != NULL &&
            g_hash_table_size (self->file_monitor.monitors) > 0) ||
        (self->glib.signal_sources != NULL &&
            g_hash_table_size (self->glib.signal_sources) > 0) ||
        (self->rt != NULL && JS_IsJobPending (self->rt)) ||
        !g_queue_is_empty (&core->deferred_tick_callbacks))
    {
      active = TRUE;
    }
  }
  g_rec_mutex_unlock (&self->scope_mutex);

  if (active)
    return TRUE;

  g_mutex_lock (&self->state_mutex);
  if (!g_atomic_int_get (&self->closed))
  {
    for (guint i = 0; i < self->bindings->len; i++)
    {
      GumQuickBindingEntry * b = g_ptr_array_index (self->bindings, i);
      if (!b->flushed && !b->disposed &&
          b->def.has_pending_activity != NULL &&
          b->def.has_pending_activity (b->user_data))
      {
        active = TRUE;
        break;
      }
    }
  }
  g_mutex_unlock (&self->state_mutex);

  return active;
}

gboolean
gum_quick_vm_pump (GumQuickVm * self,
                 gboolean may_block)
{
  GMainContext * ctx = NULL;
  gboolean dispatched;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);

  g_mutex_lock (&self->state_mutex);
  if (!g_atomic_int_get (&self->closed))
  {
    GMainContext * target = self->threaded
        ? self->creator_context
        : self->js_context;
    if (target != NULL)
      ctx = g_main_context_ref (target);
  }
  g_mutex_unlock (&self->state_mutex);

  if (ctx == NULL)
    return FALSE;

  g_main_context_push_thread_default (ctx);
  dispatched = g_main_context_iteration (ctx, may_block);
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);

  return dispatched;
}

void
gum_quick_vm_run (GumQuickVm * self,
                gboolean exit_when_idle)
{
  GMainContext * ctx;
  gboolean exited_by_quit = FALSE;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closed) || self->js_context == NULL ||
      self->threaded)
    return;

  g_object_ref (self);
  g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
  ctx = g_main_context_ref (self->js_context);

  g_main_context_push_thread_default (ctx);
  while (!g_atomic_int_get (&self->closed))
  {
    if (g_atomic_int_get (&self->closing))
    {
      g_main_context_iteration (ctx, TRUE);
      continue;
    }
    if (g_atomic_int_get (&self->quit_requested) ||
        _gum_quick_vm_is_exit_requested (self))
    {
      exited_by_quit = TRUE;
      break;
    }
    gboolean active = gum_quick_vm_has_pending_activity (self);
    if (exit_when_idle && !active && !g_main_context_pending (ctx))
      break;
    g_main_context_iteration (ctx, exit_when_idle ? active : TRUE);
  }
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);

  /* Clear quit_requested only when this run() consumed it (never lose a racing quit). */
  if (exited_by_quit && !g_atomic_int_get (&self->closed))
    g_atomic_int_compare_and_exchange (&self->quit_requested, TRUE, FALSE);
  g_object_unref (self);
}

void
gum_quick_vm_quit (GumQuickVm * self)
{
  GMainContext * ctx;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  /* Ref ctx BEFORE setting quit_requested so worker closing VM cannot UAF self. */
  ctx = (self->js_context != NULL) ? g_main_context_ref (self->js_context) : NULL;
  g_atomic_int_set (&self->quit_requested, TRUE);
  if (ctx != NULL)
  {
    g_main_context_wakeup (ctx);
    g_main_context_unref (ctx);
  }
}

void
gum_quick_vm_interrupt (GumQuickVm * self)
{
  gint old_val, new_val;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  /* Single-word atomic CAS: sets ONCE only while executing bit is held. */
  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    if ((old_val & GUM_INTERRUPT_EXECUTING) == 0 ||
        (old_val & GUM_INTERRUPT_STATE_MASK) != GUM_INTERRUPT_NONE)
      return;
    new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_ONCE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

void
gum_quick_vm_terminate (GumQuickVm * self)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  gum_quick_vm_set_interrupt_forever (self);
  if (g_atomic_int_get (&self->loaded))
    gum_quick_vm_post_job_ex (self, gum_quick_vm_do_start_unload, NULL, NULL, TRUE);
}

void
gum_quick_vm_set_log_handler (GumQuickVm * self,
                            GumQuickLogHandler handler,
                            gpointer user_data,
                            GDestroyNotify destroy)
{
  GumLogHandlerBox * next = NULL;
  GumLogHandlerBox * prev;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }

  if (handler != NULL)
  {
    next = g_slice_new (GumLogHandlerBox);
    next->ref_count = 1;
    next->handler = handler;
    next->data = user_data;
    next->destroy = destroy;
  }
  else if (destroy != NULL)
  {
    destroy (user_data);
  }

  g_mutex_lock (&self->handler_mutex);
  prev = self->log_box;
  self->log_box = next;
  g_mutex_unlock (&self->handler_mutex);

  gum_log_handler_box_unref (prev);
}

void
gum_quick_vm_set_error_handler (GumQuickVm * self,
                              GumQuickErrorHandler handler,
                              gpointer user_data,
                              GDestroyNotify destroy)
{
  GumErrorHandlerBox * next = NULL;
  GumErrorHandlerBox * prev;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }

  if (handler != NULL)
  {
    next = g_slice_new (GumErrorHandlerBox);
    next->ref_count = 1;
    next->handler = handler;
    next->data = user_data;
    next->destroy = destroy;
  }
  else if (destroy != NULL)
  {
    destroy (user_data);
  }

  g_mutex_lock (&self->handler_mutex);
  prev = self->error_box;
  self->error_box = next;
  g_mutex_unlock (&self->handler_mutex);

  gum_error_handler_box_unref (prev);
}

void
gum_quick_vm_set_args (GumQuickVm * self,
                     gint argc,
                     const gchar * const * argv)
{
  gchar ** copy = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  if (argv != NULL)
  {
    if (argc < 0)
    {
      copy = g_strdupv ((gchar **) argv);
    }
    else if (argc > 0)
    {
      copy = g_new0 (gchar *, (gsize) argc + 1);
      for (gint i = 0; i < argc; i++)
        copy[i] = g_strdup (argv[i] != NULL ? argv[i] : "");
    }
  }

  g_mutex_lock (&self->process_mutex);
  g_strfreev (self->script_args);
  self->script_args = copy;
  g_mutex_unlock (&self->process_mutex);
}

gchar **
_gum_quick_vm_dup_args (GumQuickVm * self)
{
  gchar ** copy;

  g_mutex_lock (&self->process_mutex);
  copy = (self->script_args != NULL) ? g_strdupv (self->script_args) : NULL;
  g_mutex_unlock (&self->process_mutex);
  return copy;
}

void
gum_quick_vm_set_script_path (GumQuickVm * self,
                            const gchar * path)
{
  gchar * copy;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  copy = g_strdup (path);
  g_mutex_lock (&self->process_mutex);
  g_free (self->script_path);
  self->script_path = copy;
  g_mutex_unlock (&self->process_mutex);
}

gchar *
_gum_quick_vm_dup_script_path (GumQuickVm * self)
{
  gchar * copy;

  g_mutex_lock (&self->process_mutex);
  copy = g_strdup (self->script_path);
  g_mutex_unlock (&self->process_mutex);
  return copy;
}

void
_gum_quick_vm_set_exit_code (GumQuickVm * self,
                           gint code)
{
  g_atomic_int_set (&self->exit_code, code);
}

void
_gum_quick_vm_request_exit (GumQuickVm * self,
                          gint code)
{
  g_atomic_int_set (&self->exit_code, code);
  g_atomic_int_set (&self->exit_requested, TRUE);
  gum_quick_vm_set_interrupt_forever (self);
  gum_quick_vm_quit (self);
}

gboolean
_gum_quick_vm_is_exit_requested (GumQuickVm * self)
{
  return g_atomic_int_get (&self->exit_requested);
}

gint
gum_quick_vm_get_exit_code (GumQuickVm * self,
                          gboolean * out_has_exited)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), 0);
  if (out_has_exited != NULL)
    *out_has_exited = g_atomic_int_get (&self->exit_requested);
  return g_atomic_int_get (&self->exit_code);
}

/* ── Unified Host Function, Module & Binding Registration ────────────────── */

static void
gum_quick_user_data_box_free (GumQuickUserDataBox * box)
{
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_free (box);
}

static void
gum_quick_host_entry_free (GumQuickHostEntry * entry)
{
  g_free (entry->name);
  g_free (entry);
}

static void
gum_quick_binding_entry_free (GumQuickBindingEntry * entry)
{
  if (entry->def.finalize != NULL)
    entry->def.finalize (entry->user_data);
  g_free (entry);
}

static JSValue
gum_quick_vm_invoke_entry (GumQuickHostEntry * entry,
                         JSContext * ctx,
                         JSValueConst this_val,
                         int argc,
                         JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs qargs;
  GumQuickCall call;
  JSValue result;

  _gum_quick_args_init (&qargs, ctx, argc, argv, core);

  call.vm = entry->vm;
  call.ctx = ctx;
  call.this_val = this_val;
  call.argc = argc;
  call.argv = argv;
  call._args = &qargs;

  result = entry->func (&call, entry->user_data);

  _gum_quick_args_destroy (&qargs);
  return result;
}

static void
gum_quick_host_entry_finalize (JSRuntime * rt,
                             JSValue val)
{
  GumQuickHostEntry * entry = JS_GetOpaque (val, JS_GetClassID (val));
  (void) rt;
  if (entry != NULL)
    gum_quick_host_entry_free (entry);
}

static JSValue
gum_quick_vm_trampoline (JSContext * ctx,
                       JSValueConst this_val,
                       int argc,
                       JSValueConst * argv,
                       int magic,
                       JSValue * func_data)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickVm * vm;
  GumQuickHostEntry * entry;

  (void) magic;

  vm = _gum_quick_core_load_module_data (core, "vm");
  if (vm == NULL)
    return _gum_quick_throw_literal (ctx, "VM is no longer active");

  entry = JS_GetOpaque (func_data[0], vm->host_entry_box_class);
  if (entry == NULL)
    return _gum_quick_throw_literal (ctx, "host function is no longer active");
  return gum_quick_vm_invoke_entry (entry, ctx, this_val, argc, argv);
}

static JSValue
gum_quick_vm_host_ctor_call (JSContext * ctx,
                           JSValueConst func_obj,
                           JSValueConst this_val,
                           int argc,
                           JSValueConst * argv,
                           int flags)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickVm * vm = _gum_quick_core_load_module_data (core, "vm");
  GumQuickHostEntry * entry;

  if (vm == NULL)
    return _gum_quick_throw_literal (ctx, "VM is no longer active");

  entry = JS_GetOpaque (func_obj, vm->host_ctor_class);
  if (entry == NULL)
    return JS_ThrowTypeError (ctx, "invalid constructor");

  if (!(flags & JS_CALL_FLAG_CONSTRUCTOR))
  {
    return JS_ThrowTypeError (ctx, "constructor '%s' must be called with 'new'",
        entry->name);
  }

  return gum_quick_vm_invoke_entry (entry, ctx, this_val, argc, argv);
}

typedef struct
{
  const gchar * module_name;
  const GumQuickFuncDef * funcs;
  gpointer user_data;
  GDestroyNotify destroy;
} GumRegisterModuleOp;

static JSValue
gum_quick_get_or_create_target_obj (JSContext * ctx,
                                  const gchar * module_name)
{
  JSValue global_obj = JS_GetGlobalObject (ctx);
  JSValue target;

  if (module_name == NULL || module_name[0] == '\0')
    return global_obj;

  target = JS_GetPropertyStr (ctx, global_obj, module_name);
  if (JS_IsUndefined (target) || JS_IsNull (target))
  {
    JS_FreeValue (ctx, target);
    target = JS_NewObject (ctx);
    JS_DefinePropertyValueStr (ctx, global_obj, module_name,
        JS_DupValue (ctx, target), JS_PROP_C_W_E);
  }
  JS_FreeValue (ctx, global_obj);
  return target;
}

static JSValue
gum_quick_vm_make_func_val (GumQuickVm * self,
                          JSContext * ctx,
                          const gchar * name,
                          GumQuickFunc func,
                          gint length,
                          gpointer user_data)
{
  GumQuickHostEntry * e;
  JSValue box, wrapper;

  box = JS_NewObjectClass (ctx, self->host_entry_box_class);
  if (JS_IsException (box))
    return JS_EXCEPTION;

  e = g_new0 (GumQuickHostEntry, 1);
  e->vm = self;
  e->name = g_strdup (name);
  e->func = func;
  e->length = length;
  e->user_data = user_data;
  JS_SetOpaque (box, e);

  wrapper = JS_NewCFunctionData (ctx, gum_quick_vm_trampoline, e->length,
      0, 1, &box);
  JS_FreeValue (ctx, box);

  return wrapper;
}

static void
gum_quick_vm_define_funcs_locked (GumQuickVm * self,
                                JSContext * ctx,
                                JSValue target,
                                const GumQuickFuncDef * funcs,
                                gpointer user_data,
                                GDestroyNotify destroy)
{
  if (destroy != NULL)
  {
    GumQuickUserDataBox * box = g_new (GumQuickUserDataBox, 1);
    box->data = user_data;
    box->destroy = destroy;
    g_mutex_lock (&self->state_mutex);
    g_ptr_array_add (self->user_data_boxes, box);
    g_mutex_unlock (&self->state_mutex);
  }

  for (const GumQuickFuncDef * f = funcs; f->name != NULL; f++)
  {
    JSValue wrapper = gum_quick_vm_make_func_val (self, ctx, f->name, f->func,
        f->length, user_data);
    if (!JS_IsException (wrapper))
      JS_DefinePropertyValueStr (ctx, target, f->name, wrapper, JS_PROP_C_W_E);
  }
}

static void
gum_quick_vm_do_register_module (GumQuickVm * self,
                               gpointer data)
{
  GumRegisterModuleOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue target;

  if (!gum_quick_vm_is_live (self))
  {
    if (op->destroy != NULL)
      op->destroy (op->user_data);
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  target = gum_quick_get_or_create_target_obj (ctx, op->module_name);
  gum_quick_vm_define_funcs_locked (self, ctx, target, op->funcs, op->user_data,
      op->destroy);
  JS_FreeValue (ctx, target);

  _gum_quick_scope_leave (&scope);
}

void
gum_quick_vm_register_module (GumQuickVm * self,
                            const gchar * module_name,
                            const GumQuickFuncDef * funcs,
                            gpointer user_data,
                            GDestroyNotify destroy)
{
  GumRegisterModuleOp op = {
    .module_name = module_name,
    .funcs = funcs,
    .user_data = user_data,
    .destroy = destroy,
  };

  if (!GUM_IS_QUICK_VM (self) || funcs == NULL || !gum_quick_vm_is_live (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }
  if (!gum_quick_vm_run_sync (self, gum_quick_vm_do_register_module, &op) &&
      destroy != NULL)
  {
    destroy (user_data);
  }
}

void
gum_quick_vm_register_func (GumQuickVm * self,
                          const gchar * name,
                          GumQuickFunc func,
                          gint length,
                          gpointer user_data,
                          GDestroyNotify destroy)
{
  GumQuickFuncDef defs[2] = {
    { name, func, length },
    { NULL, NULL, 0 },
  };
  gum_quick_vm_register_module (self, NULL, defs, user_data, destroy);
}

typedef struct
{
  const GumQuickBindingDef * def;
  gpointer user_data;
  gboolean ok;
  GError * error;
} GumRegisterBindingOp;

static void
gum_quick_vm_do_register_binding (GumQuickVm * self,
                                gpointer data)
{
  GumRegisterBindingOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue global_obj;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;
  global_obj = JS_GetGlobalObject (ctx);

  op->ok = (op->def->init == NULL) ||
      op->def->init (self, ctx, global_obj, op->user_data, &op->error);

  JS_FreeValue (ctx, global_obj);

  if (op->ok)
  {
    GumQuickBindingEntry * entry = g_new0 (GumQuickBindingEntry, 1);
    entry->def = *op->def;
    entry->user_data = op->user_data;

    g_mutex_lock (&self->state_mutex);
    g_ptr_array_add (self->bindings, entry);
    g_mutex_unlock (&self->state_mutex);
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_register_binding (GumQuickVm * self,
                             const GumQuickBindingDef * def,
                             gpointer user_data,
                             GError ** error)
{
  GumRegisterBindingOp op = { .def = def, .user_data = user_data };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && def != NULL, FALSE);
  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!gum_quick_vm_run_sync (self, gum_quick_vm_do_register_binding, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }
  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

void
gum_quick_vm_create_class (GumQuickVm * self,
                         const JSClassDef * def,
                         JSClassID * out_class_id,
                         JSValue * out_proto)
{
  GumQuickCore * core;

  g_return_if_fail (GUM_IS_QUICK_VM (self) && gum_quick_vm_is_live_in_scope (self));
  core = &self->core;
  _gum_quick_create_class (core->ctx, def, core, out_class_id, out_proto);
}

void
gum_quick_vm_create_subclass (GumQuickVm * self,
                            const JSClassDef * def,
                            JSClassID parent_class,
                            JSValue parent_proto,
                            JSClassID * out_class_id,
                            JSValue * out_proto)
{
  GumQuickCore * core;

  g_return_if_fail (GUM_IS_QUICK_VM (self) && gum_quick_vm_is_live_in_scope (self));
  core = &self->core;
  _gum_quick_create_subclass (core->ctx, def, parent_class, parent_proto,
      core, out_class_id, out_proto);
}

void
gum_quick_vm_define_funcs (GumQuickVm * self,
                         JSValue target,
                         const GumQuickFuncDef * funcs,
                         gpointer user_data,
                         GDestroyNotify destroy)
{
  GumQuickCore * core;

  if (!GUM_IS_QUICK_VM (self) || funcs == NULL ||
      !gum_quick_vm_is_live_in_scope (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }
  core = &self->core;
  gum_quick_vm_define_funcs_locked (self, core->ctx, target, funcs, user_data,
      destroy);
}

JSValue
gum_quick_vm_new_constructor (GumQuickVm * self,
                            const gchar * name,
                            GumQuickFunc ctor,
                            gint length,
                            JSValue proto,
                            gpointer user_data)
{
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickHostEntry * e;
  JSValue fn;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) &&
      gum_quick_vm_is_live_in_scope (self) && name != NULL && ctor != NULL,
      JS_EXCEPTION);
  core = &self->core;
  ctx = core->ctx;

  fn = JS_NewObjectClass (ctx, self->host_ctor_class);
  if (JS_IsException (fn))
    return fn;

  e = g_new0 (GumQuickHostEntry, 1);
  e->vm = self;
  e->name = g_strdup (name);
  e->func = ctor;
  e->length = length;
  e->user_data = user_data;

  JS_SetOpaque (fn, e);
  JS_SetConstructorBit (ctx, fn, true);
  JS_SetConstructor (ctx, fn, proto);
  JS_DefinePropertyValueStr (ctx, fn, "name", JS_NewString (ctx, name),
      JS_PROP_CONFIGURABLE);
  JS_DefinePropertyValueStr (ctx, fn, "length", JS_NewInt32 (ctx, length),
      JS_PROP_CONFIGURABLE);
  return fn;
}

JSValue
gum_quick_call_new_instance (GumQuickCall * call,
                           JSClassID class_id)
{
  JSContext * ctx;
  JSValue proto, obj;

  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);
  ctx = call->ctx;

  proto = JS_IsObject (call->this_val)
      ? JS_GetPropertyStr (ctx, call->this_val, "prototype")
      : JS_UNDEFINED;
  if (JS_IsException (proto))
    return JS_EXCEPTION;
  if (!JS_IsObject (proto))
  {
    JS_FreeValue (ctx, proto);
    proto = JS_GetClassProto (ctx, class_id);
  }

  obj = JS_NewObjectProtoClass (ctx, proto, class_id);
  JS_FreeValue (ctx, proto);
  return obj;
}

gboolean
gum_quick_vm_unwrap (GumQuickVm * self,
                   JSValueConst val,
                   JSClassID class_id,
                   gpointer * out_instance)
{
  GumQuickCore * core;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) &&
      gum_quick_vm_is_live_in_scope (self), FALSE);
  core = &self->core;
  return _gum_quick_unwrap (core->ctx, (JSValue) val, class_id, core,
      out_instance);
}

/* ── Eval / Exec / Dofile / Compile / LoadBytes ──────────────────────────── */

typedef struct
{
  const gchar * source;
  const gchar * filename;
  gboolean want_result;
  gboolean ok;
  GVariant * result;
  GError * error;
} GumEvalOp;

static gboolean
gum_quick_check_module_eval_result (GumQuickCore * core,
                                  JSContext * ctx,
                                  JSValue val,
                                  GError ** error)
{
  JSRuntime * rt;
  JSContext * pctx;

  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    if (!clean_exit)
      gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    return clean_exit;
  }

  /* QuickJS-NG TLA modules may return a pending promise with a pending uncatchable exception. */
  if (JS_HasException (ctx))
  {
    JSValue exc = JS_GetException (ctx);
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    if (!clean_exit)
      gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    JS_FreeValue (ctx, val);
    return clean_exit;
  }

  /* Drain microtasks (bounded) so TLA rejections settle without starving the loop. */
  rt = JS_GetRuntime (ctx);
  {
    int job_rc = 0;
    guint jobs_run = 0;
    while (jobs_run < GUM_QUICK_MAX_JOBS_PER_TURN &&
        (job_rc = JS_ExecutePendingJob (rt, &pctx)) > 0)
    {
      jobs_run++;
    }
    if (job_rc < 0)
    {
      JSContext * err_ctx = (pctx != NULL) ? pctx : ctx;
      JSValue exc = JS_GetException (err_ctx);
      gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
      if (!clean_exit)
        gum_quick_set_error_from_exception (err_ctx, exc, error);
      JS_FreeValue (err_ctx, exc);
      JS_FreeValue (ctx, val);
      return clean_exit;
    }
  }

  if (JS_PromiseState (ctx, val) == JS_PROMISE_REJECTED)
  {
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    JSValue reason = JS_PromiseResult (ctx, val);
    if (!clean_exit)
      gum_quick_set_error_from_exception (ctx, reason, error);
    JS_FreeValue (ctx, reason);

    if (core->unhandled_rejections != NULL)
    {
      gpointer key = JS_VALUE_GET_PTR (val);
      JSValue * stored = g_hash_table_lookup (core->unhandled_rejections, key);
      if (stored != NULL)
      {
        g_hash_table_remove (core->unhandled_rejections, key);
        JS_FreeValue (ctx, *stored);
        g_slice_free (JSValue, stored);
      }
    }

    JS_FreeValue (ctx, val);
    return clean_exit;
  }

  JS_FreeValue (ctx, val);
  return TRUE;
}

static gboolean
gum_quick_word_allows_regex (const gchar * start,
                           gsize len)
{
  static const gchar * const k_words[] = {
    "return", "throw", "case", "typeof", "void", "delete",
    "in", "instanceof", "new", "of", "await", "yield", "else", "do",
  };
  for (guint i = 0; i < G_N_ELEMENTS (k_words); i++)
  {
    if (strlen (k_words[i]) == len && strncmp (start, k_words[i], len) == 0)
      return TRUE;
  }
  return FALSE;
}

static const gchar *
gum_quick_skip_regex_literal (const gchar * p)
{
  gboolean in_class = FALSE;

  p++; /* skip opening '/' */
  while (*p != '\0' && *p != '\n' && *p != '\r')
  {
    if (*p == '\\' && p[1] != '\0')
    {
      p += 2;
      continue;
    }
    if (*p == '[')
      in_class = TRUE;
    else if (*p == ']' && in_class)
      in_class = FALSE;
    else if (*p == '/' && !in_class)
    {
      p++;
      while (g_ascii_isalpha (*p))
        p++;
      return p;
    }
    p++;
  }
  return p;
}

static const gchar *
gum_quick_skip_template_literal (const gchar * p)
{
  p++; /* skip opening '`' */
  while (*p != '\0')
  {
    if (*p == '\\' && p[1] != '\0')
    {
      p += 2;
      continue;
    }
    if (*p == '`')
      return p + 1;
    if (*p == '$' && p[1] == '{')
    {
      gint depth = 1;
      p += 2;
      while (*p != '\0' && depth > 0)
      {
        if (*p == '/' && p[1] == '/')
        {
          p += 2;
          while (*p != '\0' && *p != '\n')
            p++;
        }
        else if (*p == '/' && p[1] == '*')
        {
          p += 2;
          while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
            p++;
          if (*p != '\0')
            p += 2;
        }
        else if (*p == '\'' || *p == '"')
        {
          gchar q = *p++;
          while (*p != '\0' && *p != q)
            p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
          if (*p == q)
            p++;
        }
        else if (*p == '`')
        {
          p = gum_quick_skip_template_literal (p);
        }
        else
        {
          if (*p == '{')
            depth++;
          else if (*p == '}')
            depth--;
          p++;
        }
      }
      continue;
    }
    p++;
  }
  return p;
}

static gboolean
gum_quick_source_is_module (const gchar * source,
                          const gchar * filename)
{
  const gchar * p = source;
  gboolean stmt_start = TRUE;
  gboolean allow_regex = TRUE;
  gboolean after_dot = FALSE;
  gint brace_depth = 0;

  if (filename != NULL && g_str_has_suffix (filename, ".mjs"))
    return TRUE;

  while (*p != '\0')
  {
    gchar ch = *p;

    if (ch == ' ' || ch == '\t' || ch == '\r')
    {
      p++;
      continue;
    }
    if (ch == '\n')
    {
      p++;
      if (brace_depth == 0)
        stmt_start = TRUE;
      continue;
    }
    if (ch == ';')
    {
      p++;
      if (brace_depth == 0)
        stmt_start = TRUE;
      allow_regex = TRUE;
      after_dot = FALSE;
      continue;
    }
    if (ch == '/' && p[1] == '/')
    {
      p += 2;
      while (*p != '\0' && *p != '\n')
        p++;
      continue;
    }
    if (ch == '/' && p[1] == '*')
    {
      p += 2;
      while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
        p++;
      if (*p != '\0')
        p += 2;
      continue;
    }
    if (ch == '/' && allow_regex)
    {
      p = gum_quick_skip_regex_literal (p);
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      continue;
    }
    if (ch == '\'' || ch == '"')
    {
      gchar quote = ch;
      p++;
      while (*p != '\0' && *p != quote)
      {
        if (*p == '\\' && p[1] != '\0')
          p += 2;
        else
          p++;
      }
      if (*p == quote)
        p++;
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      continue;
    }
    if (ch == '`')
    {
      p = gum_quick_skip_template_literal (p);
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      continue;
    }
    if (ch == '{')
    {
      brace_depth++;
      stmt_start = FALSE;
      allow_regex = TRUE;
      after_dot = FALSE;
      p++;
      continue;
    }
    if (ch == '}')
    {
      if (brace_depth > 0)
        brace_depth--;
      stmt_start = (brace_depth == 0);
      allow_regex = TRUE;
      after_dot = FALSE;
      p++;
      continue;
    }

    if (brace_depth == 0 && stmt_start)
    {
      if (g_str_has_prefix (p, "export"))
      {
        const gchar * q = p + 6;
        while (*q == ' ' || *q == '\t')
          q++;
        if (*q != '(' && *q != ':' && !g_ascii_isalnum (p[6]) &&
            p[6] != '_' && p[6] != '$')
          return TRUE;
      }
      else if (g_str_has_prefix (p, "import"))
      {
        const gchar * q = p + 6;
        if (!g_ascii_isalnum (*q) && *q != '_' && *q != '$')
        {
          while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
            q++;
          if (*q == '.' && g_str_has_prefix (q + 1, "meta"))
            return TRUE;
          if (*q != '(' && *q != ':')
            return TRUE;
        }
      }
    }

    if (!after_dot && g_str_has_prefix (p, "import"))
    {
      const gchar * q = p + 6;
      if (!g_ascii_isalnum (*q) && *q != '_' && *q != '$')
      {
        while (*q == ' ' || *q == '\t')
          q++;
        if (*q == '.' && g_str_has_prefix (q + 1, "meta") &&
            !g_ascii_isalnum (q[5]) && q[5] != '_' && q[5] != '$')
          return TRUE;
      }
    }

    if (g_ascii_isalpha (ch) || ch == '_' || ch == '$')
    {
      const gchar * word_start = p;
      p++;
      while (g_ascii_isalnum (*p) || *p == '_' || *p == '$')
        p++;
      allow_regex = gum_quick_word_allows_regex (word_start,
          (gsize) (p - word_start));
      after_dot = FALSE;
    }
    else if (g_ascii_isdigit (ch))
    {
      p++;
      while (g_ascii_isalnum (*p) || *p == '.' || *p == '_')
        p++;
      allow_regex = FALSE;
      after_dot = FALSE;
    }
    else
    {
      allow_regex = (ch != ')' && ch != ']');
      after_dot = (ch == '.');
      p++;
    }
    stmt_start = FALSE;
  }

  return FALSE;
}

static void
gum_quick_vm_do_eval (GumQuickVm * self,
                    gpointer data)
{
  GumEvalOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  const gchar * fname = (op->filename != NULL) ? op->filename : "<eval>";
  gchar * stripped = NULL;
  const gchar * src;
  gsize len;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (g_str_has_prefix (op->source, "📦\n"))
  {
    GumESProgram * pkg = gum_es_compile_program (ctx, fname, op->source,
        &op->error);
    if (pkg == NULL)
    {
      gum_es_restore_module_loader (ctx, core->program);
      op->ok = FALSE;
      _gum_quick_scope_leave (&scope);
      return;
    }

    if (pkg->es_assets != NULL)
    {
      GHashTableIter iter;
      gpointer k, v;
      if (core->program->es_assets == NULL)
      {
        core->program->es_assets = g_hash_table_new_full (g_str_hash,
            g_str_equal, g_free, (GDestroyNotify) gum_es_asset_unref);
      }
      g_hash_table_iter_init (&iter, pkg->es_assets);
      while (g_hash_table_iter_next (&iter, &k, &v))
      {
        g_hash_table_replace (core->program->es_assets, g_strdup (k),
            gum_es_asset_ref (v));
      }
    }
    gum_es_restore_module_loader (ctx, core->program);

    op->ok = TRUE;
    for (guint i = 0; i < pkg->entrypoints->len; i++)
    {
      JSValue ep = g_array_index (pkg->entrypoints, JSValue, i);
      JSValue res = JS_EvalFunction (ctx, ep);
      g_array_index (pkg->entrypoints, JSValue, i) = JS_UNDEFINED;
      if (!gum_quick_check_module_eval_result (core, ctx, res, &op->error))
      {
        op->ok = FALSE;
        break;
      }
      if (_gum_quick_vm_is_exit_requested (self))
        break;
    }
    /* Remaining unevaluated entrypoints are freed by gum_es_program_free(). */
    gum_es_program_free (pkg, ctx);
    _gum_quick_scope_leave (&scope);
    return;
  }

  stripped = _gum_quick_strip_shebang (op->source);
  src = (stripped != NULL) ? stripped : op->source;
  len = strlen (src);

  if (!op->want_result && gum_quick_source_is_module (src, op->filename))
  {
    JSValue compiled = JS_Eval (ctx, src, len, fname,
        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException (compiled))
    {
      JSValue exc = JS_GetException (ctx);
      gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      JSModuleDef * mod = JS_VALUE_GET_PTR (compiled);
      _gum_quick_populate_import_meta (ctx, mod, fname);

      JSValue res = JS_EvalFunction (ctx, compiled);
      op->ok = gum_quick_check_module_eval_result (core, ctx, res, &op->error);
    }
  }
  else
  {
    JSValue res = JS_Eval (ctx, src, len, fname,
        JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT);
    if (JS_IsException (res))
    {
      JSValue exc = JS_GetException (ctx);
      if (_gum_quick_vm_is_exit_requested (self))
      {
        op->ok = TRUE;
      }
      else
      {
        gum_quick_set_error_from_exception (ctx, exc, &op->error);
        op->ok = FALSE;
      }
      JS_FreeValue (ctx, exc);
    }
    else
    {
      op->ok = TRUE;
      if (op->want_result)
      {
        op->result = gum_quick_js_to_variant (ctx, res, &op->error);
        if (op->error != NULL)
          op->ok = FALSE;
      }
      JS_FreeValue (ctx, res);
    }
  }

  g_free (stripped);
  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_exec (GumQuickVm * self,
                 const gchar * source,
                 const gchar * filename,
                 GError ** error)
{
  GumEvalOp op = { .source = source, .filename = filename, .want_result = FALSE };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, FALSE);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !gum_quick_vm_run_sync (self, gum_quick_vm_do_eval, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

GVariant *
gum_quick_vm_eval (GumQuickVm * self,
                 const gchar * source,
                 const gchar * filename,
                 GError ** error)
{
  GumEvalOp op = { .source = source, .filename = filename, .want_result = TRUE };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, NULL);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !gum_quick_vm_run_sync (self, gum_quick_vm_do_eval, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  if (!op.ok)
  {
    g_clear_pointer (&op.result, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.result;
}

GBytes *
gum_quick_vm_compile (GumQuickVm * self,
                    const gchar * source,
                    const gchar * filename,
                    GError ** error)
{
  const gchar * fname = (filename != NULL) ? filename : "<compile>";

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, NULL);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  /* Compiles directly on an isolated temporary JSRuntime: safe on any thread, no re-entrancy. */
  return gum_es_compile_bytecode (fname, source, error);
}

typedef struct
{
  GBytes * bytecode;
  gboolean ok;
  GError * error;
} GumLoadBytesOp;

static void
gum_quick_vm_do_load_bytes (GumQuickVm * self,
                          gpointer data)
{
  GumLoadBytesOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  gsize size = 0;
  gconstpointer raw = g_bytes_get_data (op->bytecode, &size);
  JSValue val;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  val = JS_ReadObject (ctx, raw, size, JS_READ_OBJ_BYTECODE);
  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    gum_quick_set_error_from_exception (ctx, exc, &op->error);
    JS_FreeValue (ctx, exc);
    op->ok = FALSE;
  }
  else
  {
    gboolean is_mod = (JS_VALUE_GET_TAG (val) == JS_TAG_MODULE);
    if (is_mod && JS_ResolveModule (ctx, val) < 0)
    {
      /* JS_ResolveModule() already frees @val on failure via js_free_modules(). */
      JSValue exc = JS_GetException (ctx);
      gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      JSValue res = JS_EvalFunction (ctx, val);
      if (is_mod)
      {
        op->ok = gum_quick_check_module_eval_result (core, ctx, res, &op->error);
      }
      else if (JS_IsException (res))
      {
        JSValue exc = JS_GetException (ctx);
        if (_gum_quick_vm_is_exit_requested (self))
        {
          op->ok = TRUE;
        }
        else
        {
          gum_quick_set_error_from_exception (ctx, exc, &op->error);
          op->ok = FALSE;
        }
        JS_FreeValue (ctx, exc);
      }
      else
      {
        JS_FreeValue (ctx, res);
        op->ok = TRUE;
      }
    }
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_load_bytes (GumQuickVm * self,
                       GBytes * bytecode,
                       GError ** error)
{
  GumLoadBytesOp op = { .bytecode = bytecode };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && bytecode != NULL, FALSE);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !gum_quick_vm_run_sync (self, gum_quick_vm_do_load_bytes, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

gboolean
gum_quick_vm_dofile (GumQuickVm * self,
                   const gchar * path,
                   GError ** error)
{
  gchar * contents = NULL;
  gsize len = 0;
  char * resolved;
  gchar * abs_path;
  gboolean ok;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && path != NULL, FALSE);

  if (!g_file_get_contents (path, &contents, &len, error))
    return FALSE;

  resolved = realpath (path, NULL);
  abs_path = (resolved != NULL)
      ? g_strdup (resolved)
      : g_canonicalize_filename (path, NULL);
  free (resolved);
  gum_quick_vm_set_script_path (self, abs_path);

  if (g_str_has_suffix (path, ".qjs") || g_str_has_suffix (path, ".qjsc"))
  {
    GBytes * b = g_bytes_new_take (contents, len);
    ok = gum_quick_vm_load_bytes (self, b, error);
    g_bytes_unref (b);
  }
  else
  {
    ok = gum_quick_vm_exec (self, contents, abs_path, error);
    g_free (contents);
  }

  g_free (abs_path);
  return ok;
}

/* ── C -> JS Sync/Async Calls & Globals ──────────────────────────────────── */

typedef struct
{
  const gchar * func_path;
  GumQuickCallback * cb_handle;
  GVariant * args;
  gboolean ok;
  GVariant * result;
  GError * error;
} GumCallOp;

static void
gum_quick_vm_do_call (GumQuickVm * self,
                    gpointer data)
{
  GumCallOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue fn = JS_UNDEFINED;
  JSValue this_val = JS_UNDEFINED;
  JSValue * argv = NULL;
  int argc = 0;
  JSValue res;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (op->cb_handle != NULL)
  {
    g_mutex_lock (&self->state_mutex);
    if (g_hash_table_contains (self->callbacks, op->cb_handle))
      fn = JS_DupValue (ctx, op->cb_handle->func);
    g_mutex_unlock (&self->state_mutex);

    if (JS_IsUndefined (fn))
    {
      g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
          "JS callback is no longer valid");
      _gum_quick_scope_leave (&scope);
      return;
    }
  }
  else
  {
    JSValue parent = JS_UNDEFINED;
    gboolean had_parent = FALSE;

    if (!gum_quick_resolve_path (ctx, op->func_path, &parent, &fn, &had_parent,
        &op->error))
    {
      _gum_quick_scope_leave (&scope);
      return;
    }

    if (!JS_IsFunction (ctx, fn))
    {
      g_set_error (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "'%s' is not a function", op->func_path);
      JS_FreeValue (ctx, fn);
      JS_FreeValue (ctx, parent);
      _gum_quick_scope_leave (&scope);
      return;
    }

    if (had_parent)
      this_val = parent;
    else
      JS_FreeValue (ctx, parent);
  }

  argv = gum_quick_unpack_call_args (ctx, op->args, &argc);
  res = JS_Call (ctx, fn, this_val, argc, argv);
  gum_quick_free_call_args (ctx, argv, argc);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, this_val);

  if (JS_IsException (res))
  {
    JSValue exc = JS_GetException (ctx);
    if (_gum_quick_vm_is_exit_requested (self))
    {
      op->ok = TRUE;
    }
    else
    {
      gum_quick_set_error_from_exception (ctx, exc, &op->error);
      op->ok = FALSE;
    }
    JS_FreeValue (ctx, exc);
  }
  else
  {
    op->result = gum_quick_js_to_variant (ctx, res, &op->error);
    op->ok = (op->error == NULL);
    JS_FreeValue (ctx, res);
  }

  _gum_quick_scope_leave (&scope);
}

GVariant *
gum_quick_vm_call (GumQuickVm * self,
                 const gchar * func_path,
                 GVariant * args,
                 GError ** error)
{
  GumCallOp op = { .func_path = func_path };

  if (args != NULL)
    g_variant_ref_sink (args);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  op.args = args;
  if (!gum_quick_vm_run_sync (self, gum_quick_vm_do_call, &op))
  {
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }
  g_clear_pointer (&args, g_variant_unref);

  if (!op.ok)
  {
    g_clear_pointer (&op.result, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.result;
}

GVariant *
gum_quick_vm_call_va (GumQuickVm * self,
                    const gchar * func_path,
                    GError ** error,
                    const gchar * format,
                    ...)
{
  GVariant * args = NULL;

  if (format != NULL && format[0] != '\0')
  {
    va_list ap;
    va_start (ap, format);
    args = g_variant_new_va (format, NULL, &ap);
    va_end (ap);
  }

  return gum_quick_vm_call (self, func_path, args, error);
}

static void
gum_quick_async_call_dispatch_free (GumQuickAsyncCallDispatch * d)
{
  if (d->destroy != NULL)
    d->destroy (d->user_data);
  g_clear_pointer (&d->result, g_variant_unref);
  g_clear_error (&d->error);
  g_slice_free (GumQuickAsyncCallDispatch, d);
}

static gboolean
gum_quick_async_call_dispatch_run (GumQuickAsyncCallDispatch * d)
{
  if (d->callback != NULL)
    d->callback (d->result, d->error, d->user_data);
  return FALSE;
}

static void
gum_quick_deliver_async_call (GumQuickAsyncCallBox * box,
                            GVariant * result,
                            GError * error)
{
  GumQuickAsyncCallReady cb = box->callback;
  gpointer ud = box->user_data;
  GDestroyNotify destroy = box->destroy;
  GMainContext * reply_ctx = g_steal_pointer (&box->reply_context);
  gboolean dispatch_async = box->dispatch_reply_async;

  box->callback = NULL;
  box->user_data = NULL;
  box->destroy = NULL;

  if (!dispatch_async)
  {
    if (cb != NULL)
      cb (result, error, ud);
    if (destroy != NULL)
      destroy (ud);
    g_clear_pointer (&result, g_variant_unref);
    g_clear_error (&error);
    g_clear_pointer (&reply_ctx, g_main_context_unref);
    return;
  }

  GumQuickAsyncCallDispatch * d = g_slice_new (GumQuickAsyncCallDispatch);
  d->callback = cb;
  d->result = result;
  d->error = error;
  d->user_data = ud;
  d->destroy = destroy;

  GSource * src = g_idle_source_new ();
  g_source_set_callback (src, (GSourceFunc) gum_quick_async_call_dispatch_run,
      d, (GDestroyNotify) gum_quick_async_call_dispatch_free);
  g_source_attach (src, reply_ctx);
  g_source_unref (src);
  g_main_context_wakeup (reply_ctx);
  g_clear_pointer (&reply_ctx, g_main_context_unref);
}

static void
gum_quick_async_call_box_finalize (JSRuntime * rt,
                                 JSValue val)
{
  GumQuickAsyncCallBox * box = JS_GetOpaque (val, JS_GetClassID (val));
  (void) rt;
  if (box == NULL)
    return;

  if (box->destroy != NULL)
  {
    if (box->dispatch_reply_async && box->reply_context != NULL)
    {
      GumQuickAsyncCallDispatch * d = g_slice_new0 (GumQuickAsyncCallDispatch);
      d->user_data = box->user_data;
      d->destroy = box->destroy;
      GSource * src = g_idle_source_new ();
      g_source_set_callback (src, (GSourceFunc) gum_quick_async_call_dispatch_run,
          d, (GDestroyNotify) gum_quick_async_call_dispatch_free);
      g_source_attach (src, box->reply_context);
      g_source_unref (src);
      g_main_context_wakeup (box->reply_context);
    }
    else
    {
      box->destroy (box->user_data);
    }
  }
  g_clear_pointer (&box->reply_context, g_main_context_unref);
  g_weak_ref_clear (&box->vm_ref);
  g_free (box);
}

static JSValue
gum_quick_async_call_on_settled (JSContext * ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst * argv,
                               int magic,
                               JSValue * func_data)
{
  GumQuickAsyncCallBox * box =
      JS_GetOpaque (func_data[0], JS_GetClassID (func_data[0]));
  (void) this_val;

  if (box == NULL || (box->callback == NULL && box->destroy == NULL))
    return JS_UNDEFINED;

  if (magic == 0)
  {
    GError * err = NULL;
    GVariant * res = (argc > 0)
        ? gum_quick_js_to_variant (ctx, argv[0], &err) : NULL;
    gum_quick_deliver_async_call (box, res, err);
  }
  else
  {
    GError * err = NULL;
    if (argc > 0)
      gum_quick_set_error_from_exception (ctx, argv[0], &err);
    else
      g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED,
          "Promise rejected");
    gum_quick_deliver_async_call (box, NULL, err);
  }

  return JS_UNDEFINED;
}

typedef struct
{
  gchar * func_path;
  GumQuickCallback * cb_handle;
  GVariant * args;
  GMainContext * reply_context;
  gboolean dispatch_reply_async;
  GumQuickAsyncCallReady callback;
  gpointer user_data;
  GDestroyNotify destroy;
} GumAsyncCallJob;

static void
gum_quick_async_call_job_free (GumAsyncCallJob * job)
{
  g_free (job->func_path);
  g_clear_pointer (&job->cb_handle, gum_quick_callback_unref);
  g_clear_pointer (&job->args, g_variant_unref);
  g_clear_pointer (&job->reply_context, g_main_context_unref);
  if (job->destroy != NULL)
    job->destroy (job->user_data);
  g_free (job);
}

static void
gum_quick_vm_do_call_async_job (GumQuickVm * self,
                              gpointer data)
{
  GumAsyncCallJob * job = data;
  GumQuickAsyncCallBox * box;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue fn = JS_UNDEFINED;
  JSValue this_val = JS_UNDEFINED;
  JSValue * argv = NULL;
  int argc = 0;
  JSValue res;
  GError * err = NULL;

  box = g_new0 (GumQuickAsyncCallBox, 1);
  g_weak_ref_init (&box->vm_ref, self);
  box->reply_context = g_steal_pointer (&job->reply_context);
  box->dispatch_reply_async = job->dispatch_reply_async;
  box->callback = job->callback;
  box->user_data = job->user_data;
  box->destroy = job->destroy;
  job->destroy = NULL;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    gum_quick_deliver_async_call (box, NULL, err);
    g_weak_ref_clear (&box->vm_ref);
    g_free (box);
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (job->cb_handle != NULL)
  {
    g_mutex_lock (&self->state_mutex);
    if (g_hash_table_contains (self->callbacks, job->cb_handle))
      fn = JS_DupValue (ctx, job->cb_handle->func);
    g_mutex_unlock (&self->state_mutex);

    if (JS_IsUndefined (fn))
    {
      g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED,
          "JS callback is no longer valid");
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, NULL, err);
      g_weak_ref_clear (&box->vm_ref);
      g_free (box);
      return;
    }
  }
  else
  {
    JSValue parent = JS_UNDEFINED;
    gboolean had_parent = FALSE;

    if (!gum_quick_resolve_path (ctx, job->func_path, &parent, &fn, &had_parent,
        &err))
    {
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, NULL, err);
      g_weak_ref_clear (&box->vm_ref);
      g_free (box);
      return;
    }

    if (!JS_IsFunction (ctx, fn))
    {
      g_set_error (&err, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "'%s' is not a function", job->func_path);
      JS_FreeValue (ctx, fn);
      JS_FreeValue (ctx, parent);
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, NULL, err);
      g_weak_ref_clear (&box->vm_ref);
      g_free (box);
      return;
    }

    if (had_parent)
      this_val = parent;
    else
      JS_FreeValue (ctx, parent);
  }

  argv = gum_quick_unpack_call_args (ctx, job->args, &argc);
  res = JS_Call (ctx, fn, this_val, argc, argv);
  gum_quick_free_call_args (ctx, argv, argc);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, this_val);

  if (JS_IsException (res))
  {
    JSValue exc = JS_GetException (ctx);
    if (!_gum_quick_vm_is_exit_requested (self))
      gum_quick_set_error_from_exception (ctx, exc, &err);
    JS_FreeValue (ctx, exc);
    _gum_quick_scope_leave (&scope);
    gum_quick_deliver_async_call (box, NULL, err);
    g_weak_ref_clear (&box->vm_ref);
    g_free (box);
    return;
  }

  if (JS_IsObject (res))
  {
    JSValue then_fn = JS_GetPropertyStr (ctx, res, "then");
    if (!JS_IsException (then_fn) && JS_IsFunction (ctx, then_fn))
    {
      JSValue box_obj = JS_NewObjectClass (ctx, self->async_call_box_class);
      JS_SetOpaque (box_obj, box);

      JSValue handlers[2];
      handlers[0] = JS_NewCFunctionData (ctx, gum_quick_async_call_on_settled,
          1, 0, 1, &box_obj);
      handlers[1] = JS_NewCFunctionData (ctx, gum_quick_async_call_on_settled,
          1, 1, 1, &box_obj);

      JSValue chained = JS_Call (ctx, then_fn, res, 2, handlers);
      if (JS_IsException (chained))
      {
        JSValue exc = JS_GetException (ctx);
        gum_quick_set_error_from_exception (ctx, exc, &err);
        JS_FreeValue (ctx, exc);
        if (box->callback != NULL || box->destroy != NULL)
          gum_quick_deliver_async_call (box, NULL, err);
        else
          g_clear_error (&err);
      }
      else
      {
        JS_FreeValue (ctx, chained);
      }

      JS_FreeValue (ctx, handlers[0]);
      JS_FreeValue (ctx, handlers[1]);
      JS_FreeValue (ctx, box_obj);
      JS_FreeValue (ctx, then_fn);
      JS_FreeValue (ctx, res);
      _gum_quick_scope_leave (&scope);
      return;
    }
    if (JS_IsException (then_fn))
      JS_FreeValue (ctx, JS_GetException (ctx));
    else
      JS_FreeValue (ctx, then_fn);
  }

  GVariant * out = gum_quick_js_to_variant (ctx, res, &err);
  JS_FreeValue (ctx, res);
  _gum_quick_scope_leave (&scope);

  gum_quick_deliver_async_call (box, out, err);
  g_weak_ref_clear (&box->vm_ref);
  g_free (box);
}

static void
gum_quick_vm_call_async_internal (GumQuickVm * self,
                                const gchar * func_path,
                                GumQuickCallback * cb_handle,
                                GVariant * args,
                                GumQuickAsyncCallReady callback,
                                gpointer user_data,
                                GDestroyNotify destroy)
{
  gboolean on_js_thread;

  if (args != NULL)
    g_variant_ref_sink (args);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed) || self->js_context == NULL)
  {
    GError * err = g_error_new_literal (GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    g_clear_pointer (&args, g_variant_unref);
    if (callback != NULL)
      callback (NULL, err, user_data);
    g_error_free (err);
    if (destroy != NULL)
      destroy (user_data);
    return;
  }

  on_js_thread = gum_quick_vm_is_on_js_thread (self);

  GumAsyncCallJob * job = g_new0 (GumAsyncCallJob, 1);
  job->func_path = g_strdup (func_path);
  job->cb_handle = (cb_handle != NULL) ? gum_quick_callback_ref (cb_handle) : NULL;
  job->args = args;
  job->reply_context = g_main_context_ref_thread_default ();
  job->dispatch_reply_async = !on_js_thread;
  job->callback = callback;
  job->user_data = user_data;
  job->destroy = destroy;

  if (on_js_thread)
  {
    GMainContext * js_ctx = g_main_context_ref (self->js_context);
    g_main_context_push_thread_default (js_ctx);
    gum_quick_vm_do_call_async_job (self, job);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
    gum_quick_async_call_job_free (job);
  }
  else
  {
    gum_quick_vm_post_job (self, gum_quick_vm_do_call_async_job, job,
        (GDestroyNotify) gum_quick_async_call_job_free);
  }
}

void
gum_quick_vm_call_async (GumQuickVm * self,
                       const gchar * func_path,
                       GVariant * args,
                       GumQuickAsyncCallReady callback,
                       gpointer user_data,
                       GDestroyNotify destroy)
{
  gum_quick_vm_call_async_internal (self, func_path, NULL, args, callback,
      user_data, destroy);
}

typedef struct
{
  const gchar * path;
  GVariant * value;
  gboolean is_set;
  gboolean ok;
  GVariant * out;
  GError * error;
} GumGlobalOp;

static void
gum_quick_vm_do_global (GumQuickVm * self,
                      gpointer data)
{
  GumGlobalOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;

  if (!gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (op->is_set)
  {
    gchar ** parts;
    guint count;
    JSValue cur;

    if (op->path == NULL || op->path[0] == '\0')
    {
      g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid empty global path");
      _gum_quick_scope_leave (&scope);
      return;
    }

    parts = g_strsplit (op->path, ".", -1);
    count = g_strv_length (parts);
    for (guint i = 0; i < count; i++)
    {
      if (parts[i][0] == '\0')
      {
        g_set_error (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "invalid global path '%s'", op->path);
        g_strfreev (parts);
        _gum_quick_scope_leave (&scope);
        return;
      }
    }

    cur = JS_GetGlobalObject (ctx);
    for (guint i = 0; i + 1 < count; i++)
    {
      JSValue next = JS_GetPropertyStr (ctx, cur, parts[i]);
      if (JS_IsException (next))
      {
        JSValue exc = JS_GetException (ctx);
        gum_quick_set_error_from_exception (ctx, exc, &op->error);
        JS_FreeValue (ctx, exc);
        JS_FreeValue (ctx, cur);
        g_strfreev (parts);
        _gum_quick_scope_leave (&scope);
        return;
      }
      if (JS_IsUndefined (next) || JS_IsNull (next))
      {
        JS_FreeValue (ctx, next);
        next = JS_NewObject (ctx);
        if (JS_DefinePropertyValueStr (ctx, cur, parts[i],
            JS_DupValue (ctx, next), JS_PROP_C_W_E) < 0)
        {
          JSValue exc = JS_GetException (ctx);
          gum_quick_set_error_from_exception (ctx, exc, &op->error);
          JS_FreeValue (ctx, exc);
          JS_FreeValue (ctx, next);
          JS_FreeValue (ctx, cur);
          g_strfreev (parts);
          _gum_quick_scope_leave (&scope);
          return;
        }
      }
      JS_FreeValue (ctx, cur);
      cur = next;
    }

    JSValue jv = gum_quick_variant_to_js (ctx, op->value);
    if (JS_SetPropertyStr (ctx, cur, parts[count - 1], jv) < 0)
    {
      JSValue exc = JS_GetException (ctx);
      gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      op->ok = TRUE;
    }

    JS_FreeValue (ctx, cur);
    g_strfreev (parts);
  }
  else
  {
    JSValue val = JS_UNDEFINED;
    if (gum_quick_resolve_path (ctx, op->path, NULL, &val, NULL, &op->error))
    {
      op->out = gum_quick_js_to_variant (ctx, val, &op->error);
      op->ok = (op->error == NULL);
      JS_FreeValue (ctx, val);
    }
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_set_global (GumQuickVm * self,
                       const gchar * path,
                       GVariant * value,
                       GError ** error)
{
  GumGlobalOp op = { .path = path, .is_set = TRUE };

  if (value != NULL)
    g_variant_ref_sink (value);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    g_clear_pointer (&value, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  op.value = value;
  if (!gum_quick_vm_run_sync (self, gum_quick_vm_do_global, &op))
  {
    g_clear_pointer (&value, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }
  g_clear_pointer (&value, g_variant_unref);

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

GVariant *
gum_quick_vm_get_global (GumQuickVm * self,
                       const gchar * path,
                       GError ** error)
{
  GumGlobalOp op = { .path = path, .is_set = FALSE };

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed) ||
      !gum_quick_vm_run_sync (self, gum_quick_vm_do_global, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  if (!op.ok)
  {
    g_clear_pointer (&op.out, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.out;
}

/* ── Unified GumJS Call Primitives (backed by gumquickvalue.c) ───────────── */

gboolean
gum_quick_call_parse_args (GumQuickCall * call,
                         const gchar * format,
                         ...)
{
  va_list ap;
  gboolean ok;

  g_return_val_if_fail (call != NULL && call->_args != NULL, FALSE);

  va_start (ap, format);
  ok = _gum_quick_args_parse_va ((GumQuickArgs *) call->_args, format, ap);
  va_end (ap);

  return ok;
}

GBytes *
gum_quick_call_steal_bytes (GumQuickCall * call,
                          GBytes * bytes)
{
  g_return_val_if_fail (call != NULL && call->_args != NULL, bytes);
  return _gum_quick_args_steal_bytes ((GumQuickArgs *) call->_args, bytes);
}

GVariant *
gum_quick_call_steal_variant (GumQuickCall * call,
                            GVariant * variant)
{
  g_return_val_if_fail (call != NULL && call->_args != NULL, variant);
  return _gum_quick_args_steal_variant ((GumQuickArgs *) call->_args, variant);
}

GumQuickCallback *
gum_quick_call_dup_callback (GumQuickCall * call,
                           JSValueConst func)
{
  GumQuickCallback * cb;

  g_return_val_if_fail (call != NULL && call->vm != NULL, NULL);
  if (!gum_quick_vm_is_live (call->vm) || !JS_IsFunction (call->ctx, func))
    return NULL;

  cb = g_new0 (GumQuickCallback, 1);
  cb->ref_count = 1;
  g_weak_ref_init (&cb->vm_ref, call->vm);
  cb->func = JS_DupValue (call->ctx, func);

  g_mutex_lock (&call->vm->state_mutex);
  g_hash_table_add (call->vm->callbacks, cb);
  g_mutex_unlock (&call->vm->state_mutex);

  return cb;
}

JSValue
gum_quick_call_new_promise (GumQuickCall * call,
                          GumQuickPromise ** out_promise)
{
  GumQuickVm * vm;
  GumQuickCore * core;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue js_promise;
  GumQuickPromise * p;

  g_return_val_if_fail (call != NULL && call->vm != NULL && out_promise != NULL,
      JS_EXCEPTION);

  vm = call->vm;
  if (!gum_quick_vm_is_live (vm))
  {
    *out_promise = NULL;
    return _gum_quick_throw_literal (call->ctx, "VM is unloading");
  }
  core = &vm->core;

  js_promise = JS_NewPromiseCapability (call->ctx, funcs);
  if (JS_IsException (js_promise))
  {
    *out_promise = NULL;
    return JS_EXCEPTION;
  }

  p = g_new0 (GumQuickPromise, 1);
  p->ref_count = 1;
  g_weak_ref_init (&p->vm_ref, vm);
  p->resolve_fn = funcs[0];
  p->reject_fn = funcs[1];

  _gum_quick_core_pin (core);

  g_mutex_lock (&vm->state_mutex);
  g_hash_table_add (vm->promises, p);
  g_mutex_unlock (&vm->state_mutex);

  *out_promise = p;
  return js_promise;
}

JSValue
gum_quick_call_throw (GumQuickCall * call,
                    const gchar * format,
                    ...)
{
  va_list ap;
  gchar * msg;
  JSValue res;

  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);

  va_start (ap, format);
  msg = g_strdup_vprintf (format, ap);
  va_end (ap);

  res = _gum_quick_throw_literal (call->ctx, msg);
  g_free (msg);
  return res;
}

JSValue
gum_quick_call_throw_error (GumQuickCall * call,
                          GError ** error)
{
  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);
  return _gum_quick_throw_error (call->ctx, error);
}

JSValue
gum_quick_bytes_to_js (JSContext * ctx,
                     GBytes * bytes)
{
  gsize len = 0;
  gconstpointer data;

  if (bytes == NULL)
    return JS_NULL;

  data = g_bytes_get_data (bytes, &len);
  return JS_NewArrayBufferCopy (ctx, data, (size_t) len);
}

JSValue
gum_quick_bytes_take_to_js (JSContext * ctx,
                          GBytes * bytes)
{
  JSValue res = gum_quick_bytes_to_js (ctx, bytes);
  g_clear_pointer (&bytes, g_bytes_unref);
  return res;
}

JSValue
gum_quick_string_take_to_js (JSContext * ctx,
                           gchar * str)
{
  JSValue res = (str != NULL) ? JS_NewString (ctx, str) : JS_NULL;
  g_free (str);
  return res;
}

/* ── GumQuickCallback (lifecycle-safe JS function ref) ─────────────────────── */

static void
gum_quick_drain_deferred_op (GumQuickVm * vm,
                           gpointer data)
{
  GArray * vals_to_free = NULL;
  GArray * abandoned_to_free = NULL;

  (void) data;

  g_mutex_lock (&vm->state_mutex);
  if (vm->deferred_free_vals->len > 0)
  {
    vals_to_free = vm->deferred_free_vals;
    vm->deferred_free_vals = g_array_new (FALSE, FALSE, sizeof (JSValue));
  }
  if (vm->deferred_abandoned_promises->len > 0)
  {
    abandoned_to_free = vm->deferred_abandoned_promises;
    vm->deferred_abandoned_promises =
        g_array_new (FALSE, FALSE, sizeof (GumAbandonedPromiseEntry));
  }
  g_mutex_unlock (&vm->state_mutex);

  if (vals_to_free == NULL && abandoned_to_free == NULL)
    return;

  if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);
    if (vals_to_free != NULL)
    {
      for (guint i = 0; i < vals_to_free->len; i++)
        JS_FreeValue (core->ctx, g_array_index (vals_to_free, JSValue, i));
    }
    if (abandoned_to_free != NULL)
    {
      gboolean live = gum_quick_vm_is_live (vm);
      for (guint i = 0; i < abandoned_to_free->len; i++)
      {
        GumAbandonedPromiseEntry * e = &g_array_index (abandoned_to_free,
            GumAbandonedPromiseEntry, i);
        if (live)
        {
          JSValue err = _gum_quick_error_new (core->ctx,
              "async host function abandoned Promise without resolving", core);
          _gum_quick_scope_call_void (&scope, e->reject_fn, JS_UNDEFINED, 1,
              &err);
          JS_FreeValue (core->ctx, err);
        }
        JS_FreeValue (core->ctx, e->resolve_fn);
        JS_FreeValue (core->ctx, e->reject_fn);
        _gum_quick_core_unpin (core);
      }
    }
    _gum_quick_scope_leave (&scope);
  }

  g_clear_pointer (&vals_to_free, g_array_unref);
  g_clear_pointer (&abandoned_to_free, g_array_unref);
}

GumQuickCallback *
gum_quick_callback_ref (GumQuickCallback * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->ref_count);
  return self;
}

void
gum_quick_callback_unref (GumQuickCallback * self)
{
  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->ref_count))
    return;

  GumQuickVm * vm = g_weak_ref_get (&self->vm_ref);
  if (vm != NULL)
  {
    gboolean need_drain = FALSE;

    g_mutex_lock (&vm->state_mutex);
    if (g_hash_table_remove (vm->callbacks, self))
    {
      JSValue fn = self->func;
      self->func = JS_UNDEFINED;
      if (!JS_IsUndefined (fn) && !vm->flushed)
      {
        g_array_append_val (vm->deferred_free_vals, fn);
        need_drain = TRUE;
      }
    }
    g_mutex_unlock (&vm->state_mutex);

    if (need_drain)
    {
      if (gum_quick_vm_is_on_js_thread (vm))
        gum_quick_drain_deferred_op (vm, NULL);
      else
        gum_quick_vm_post_job (vm, gum_quick_drain_deferred_op, NULL, NULL);
    }

    g_object_unref (vm);
  }

  g_weak_ref_clear (&self->vm_ref);
  g_free (self);
}

gboolean
gum_quick_callback_is_valid (GumQuickCallback * self)
{
  GumQuickVm * vm;
  gboolean valid = FALSE;

  if (self == NULL)
    return FALSE;

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm != NULL)
  {
    g_mutex_lock (&vm->state_mutex);
    valid = !g_atomic_int_get (&vm->closed) &&
        g_hash_table_contains (vm->callbacks, self);
    g_mutex_unlock (&vm->state_mutex);
    g_object_unref (vm);
  }
  return valid;
}

GVariant *
gum_quick_callback_call (GumQuickCallback * self,
                       GVariant * args,
                       GError ** error)
{
  GumQuickVm * vm;
  GumCallOp op = { .cb_handle = self };

  if (args != NULL)
    g_variant_ref_sink (args);

  if (self == NULL)
  {
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "callback is NULL");
    return NULL;
  }

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL || g_atomic_int_get (&vm->closing) ||
      g_atomic_int_get (&vm->closed))
  {
    g_clear_object (&vm);
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "JS callback VM has been closed");
    return NULL;
  }

  op.args = args;
  if (!gum_quick_vm_run_sync (vm, gum_quick_vm_do_call, &op))
  {
    g_object_unref (vm);
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "JS callback VM has been closed");
    return NULL;
  }
  g_object_unref (vm);
  g_clear_pointer (&args, g_variant_unref);

  if (!op.ok)
  {
    g_clear_pointer (&op.result, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.result;
}

GVariant *
gum_quick_callback_call_va (GumQuickCallback * self,
                          GError ** error,
                          const gchar * format,
                          ...)
{
  GVariant * args = NULL;

  if (format != NULL && format[0] != '\0')
  {
    va_list ap;
    va_start (ap, format);
    args = g_variant_new_va (format, NULL, &ap);
    va_end (ap);
  }

  return gum_quick_callback_call (self, args, error);
}

void
gum_quick_callback_call_async (GumQuickCallback * self,
                             GVariant * args,
                             GumQuickAsyncCallReady callback,
                             gpointer user_data,
                             GDestroyNotify destroy)
{
  GumQuickVm * vm = (self != NULL) ? g_weak_ref_get (&self->vm_ref) : NULL;

  gum_quick_vm_call_async_internal (vm, NULL, self, args, callback, user_data,
      destroy);
  g_clear_object (&vm);
}

/* ── GumQuickPromise (thread-safe async host Promise) ──────────────────────── */

typedef struct
{
  GumQuickPromise * promise;
  gboolean is_resolve;
  GVariant * value;
  GBytes * bytes;
  gchar * error_message;
} GumPromiseSettleJob;

static void
gum_quick_promise_settle_job_free (GumPromiseSettleJob * job)
{
  g_clear_pointer (&job->value, g_variant_unref);
  g_clear_pointer (&job->bytes, g_bytes_unref);
  g_free (job->error_message);
  gum_quick_promise_unref (job->promise);
  g_free (job);
}

static void
gum_quick_promise_do_settle (GumQuickVm * vm,
                           gpointer data)
{
  GumPromiseSettleJob * job = data;
  GumQuickPromise * p = job->promise;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue resolve_fn = JS_UNDEFINED;
  JSValue reject_fn = JS_UNDEFINED;
  gboolean active;

  if (!gum_quick_vm_is_live (vm))
    return;

  core = &vm->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  g_mutex_lock (&vm->state_mutex);
  active = g_hash_table_remove (vm->promises, p);
  if (active)
  {
    resolve_fn = p->resolve_fn;
    reject_fn = p->reject_fn;
    p->resolve_fn = JS_UNDEFINED;
    p->reject_fn = JS_UNDEFINED;
  }
  g_mutex_unlock (&vm->state_mutex);

  if (active)
  {
    JSValue arg;

    if (job->is_resolve)
    {
      if (job->bytes != NULL)
        arg = gum_quick_bytes_to_js (ctx, job->bytes);
      else if (job->value != NULL)
        arg = gum_quick_variant_to_js (ctx, job->value);
      else
        arg = JS_UNDEFINED;

      _gum_quick_scope_call_void (&scope, resolve_fn, JS_UNDEFINED, 1, &arg);
    }
    else
    {
      arg = _gum_quick_error_new (ctx,
          job->error_message != NULL ? job->error_message : "operation failed",
          core);
      _gum_quick_scope_call_void (&scope, reject_fn, JS_UNDEFINED, 1, &arg);
    }

    JS_FreeValue (ctx, arg);
    JS_FreeValue (ctx, resolve_fn);
    JS_FreeValue (ctx, reject_fn);
    _gum_quick_core_unpin (core);
  }

  _gum_quick_scope_leave (&scope);
}

static void
gum_quick_promise_schedule_settle (GumQuickPromise * self,
                                 gboolean is_resolve,
                                 GVariant * value,
                                 GBytes * bytes,
                                 const gchar * error_message)
{
  GumQuickVm * vm;

  if (value != NULL)
    g_variant_ref_sink (value);

  if (self == NULL)
  {
    g_clear_pointer (&value, g_variant_unref);
    return;
  }

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL || g_atomic_int_get (&vm->closed) || vm->js_context == NULL)
  {
    g_clear_object (&vm);
    g_clear_pointer (&value, g_variant_unref);
    return;
  }

  GumPromiseSettleJob * job = g_new0 (GumPromiseSettleJob, 1);
  job->promise = gum_quick_promise_ref (self);
  job->is_resolve = is_resolve;
  job->value = value;
  job->bytes = (bytes != NULL) ? g_bytes_ref (bytes) : NULL;
  job->error_message = g_strdup (error_message);

  if (gum_quick_vm_is_on_js_thread (vm))
  {
    GMainContext * js_ctx = g_main_context_ref (vm->js_context);
    g_main_context_push_thread_default (js_ctx);
    gum_quick_promise_do_settle (vm, job);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
    gum_quick_promise_settle_job_free (job);
  }
  else
  {
    gum_quick_vm_post_job (vm, gum_quick_promise_do_settle, job,
        (GDestroyNotify) gum_quick_promise_settle_job_free);
  }

  g_object_unref (vm);
}

GumQuickPromise *
gum_quick_promise_ref (GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->ref_count);
  return self;
}

void
gum_quick_promise_unref (GumQuickPromise * self)
{
  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->ref_count))
    return;

  GumQuickVm * vm = g_weak_ref_get (&self->vm_ref);
  if (vm != NULL)
  {
    gboolean need_drain = FALSE;

    g_mutex_lock (&vm->state_mutex);
    if (g_hash_table_remove (vm->promises, self))
    {
      GumAbandonedPromiseEntry entry = { self->resolve_fn, self->reject_fn };
      self->resolve_fn = JS_UNDEFINED;
      self->reject_fn = JS_UNDEFINED;
      if (!vm->flushed)
      {
        g_array_append_val (vm->deferred_abandoned_promises, entry);
        need_drain = TRUE;
      }
    }
    g_mutex_unlock (&vm->state_mutex);

    if (need_drain)
    {
      if (gum_quick_vm_is_on_js_thread (vm))
        gum_quick_drain_deferred_op (vm, NULL);
      else
        gum_quick_vm_post_job (vm, gum_quick_drain_deferred_op, NULL, NULL);
    }

    g_object_unref (vm);
  }

  g_weak_ref_clear (&self->vm_ref);
  g_free (self);
}

void
gum_quick_promise_resolve (GumQuickPromise * self,
                         GVariant * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, value, NULL, NULL);
}

void
gum_quick_promise_resolve_bytes (GumQuickPromise * self,
                               GBytes * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, NULL, value, NULL);
}

void
gum_quick_promise_reject (GumQuickPromise * self,
                        const GError * error)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL,
      (error != NULL && error->message != NULL)
          ? error->message : "operation failed");
}

void
gum_quick_promise_reject_literal (GumQuickPromise * self,
                                const gchar * message)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL, message);
}

/* ── Direct QuickJS Context & Scope Access ───────────────────────────────── */

JSContext *
gum_quick_vm_get_js_context (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  if (g_atomic_int_get (&self->unloaded) || g_atomic_int_get (&self->closed))
    return NULL;
  return self->ctx;
}

JSRuntime *
gum_quick_vm_get_js_runtime (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  if (g_atomic_int_get (&self->unloaded) || g_atomic_int_get (&self->closed))
    return NULL;
  return self->rt;
}

gpointer
gum_quick_vm_enter_scope (GumQuickVm * self)
{
  GumQuickScope * scope;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && gum_quick_vm_is_live (self), NULL);
  scope = g_new0 (GumQuickScope, 1);
  _gum_quick_scope_enter (scope, &self->core);
  return scope;
}

void
gum_quick_vm_leave_scope (GumQuickVm * self,
                        gpointer scope_handle)
{
  GumQuickScope * scope = (GumQuickScope *) scope_handle;

  g_return_if_fail (GUM_IS_QUICK_VM (self) && scope != NULL);
  _gum_quick_scope_leave (scope);
  g_free (scope);
}
