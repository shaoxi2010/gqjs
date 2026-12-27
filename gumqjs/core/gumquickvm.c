/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — VM lifecycle, event-loop ownership & cross-thread dispatch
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
#ifdef HAVE_SQLITE
# include "gumquickdatabase.h"
#endif

#include <stdlib.h>
#include <string.h>

GQuark
gum_error_quark (void)
{
  return g_quark_from_static_string ("gum-error-quark");
}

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

struct _GumQuickVmBuiltins
{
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
};

G_DEFINE_TYPE (GumQuickVm, gum_quick_vm, G_TYPE_OBJECT)

static void gum_quick_vm_dispose (GObject * object);
static void gum_quick_vm_finalize (GObject * object);
static void gum_quick_vm_destroy_js_context (GumQuickVm * self);
static void gum_quick_vm_do_start_unload (GumQuickVm * self, gpointer unused);
static void gum_quick_vm_try_unload (GumQuickVm * self);
static void gum_quick_vm_close_internal (GumQuickVm * self);
static void gum_quick_vm_emit_log (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
static void gum_quick_vm_emit_error (const GumQuickErrorInfo * info,
    gpointer user_data);
static int gum_quick_vm_interrupt_handler (JSRuntime * runtime, void * opaque);

/* ── Thread-affinity & cross-thread dispatch onto VM's bound GMainContext ── */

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

gboolean
_gum_quick_vm_is_live (GumQuickVm * self)
{
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return FALSE;

  return g_atomic_int_get (&self->loaded) &&
      !g_atomic_int_get (&self->unloading) &&
      !g_atomic_int_get (&self->unloaded);
}

gboolean
_gum_quick_vm_is_on_js_thread (GumQuickVm * self)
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

gboolean
_gum_quick_vm_is_live_in_scope (GumQuickVm * self)
{
  if (!_gum_quick_vm_is_live (self) || !_gum_quick_vm_is_on_js_thread (self))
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

void
_gum_quick_vm_post_job (GumQuickVm * self,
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

gboolean
_gum_quick_vm_run_sync (GumQuickVm * self,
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

  if (_gum_quick_vm_is_on_js_thread (self))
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
  self->builtins = g_new0 (GumQuickVmBuiltins, 1);
  self->user_data_boxes = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_user_data_box_free);
  self->bindings = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_binding_entry_free);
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
gum_quick_vm_destroy_js_context (GumQuickVm * self)
{
  GumQuickCore * core = &self->core;

  if (self->ctx == NULL)
    return;

  {
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);

    _gum_quick_host_flush_state (self);
    _gum_quick_host_dispose_bindings (self);

    _gum_quick_dbus_dispose (&self->builtins->dbus);
    _gum_quick_subprocess_dispose (&self->builtins->subprocess);
    _gum_quick_file_monitor_dispose (&self->builtins->file_monitor);
    _gum_quick_fs_dispose (&self->builtins->fs);
    _gum_quick_glib_dispose (&self->builtins->glib);
#ifdef HAVE_SQLITE
    _gum_quick_database_dispose (&self->builtins->database);
#endif
    _gum_quick_socket_dispose (&self->builtins->socket);
    _gum_quick_stream_dispose (&self->builtins->stream);
    _gum_quick_checksum_dispose (&self->builtins->checksum);
    _gum_quick_file_dispose (&self->builtins->file);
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

  _gum_quick_dbus_finalize (&self->builtins->dbus);
  _gum_quick_subprocess_finalize (&self->builtins->subprocess);
  _gum_quick_file_monitor_finalize (&self->builtins->file_monitor);
  _gum_quick_fs_finalize (&self->builtins->fs);
  _gum_quick_glib_finalize (&self->builtins->glib);
#ifdef HAVE_SQLITE
  _gum_quick_database_finalize (&self->builtins->database);
#endif
  _gum_quick_socket_finalize (&self->builtins->socket);
  _gum_quick_stream_finalize (&self->builtins->stream);
  _gum_quick_checksum_finalize (&self->builtins->checksum);
  _gum_quick_file_finalize (&self->builtins->file);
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

  _gum_quick_host_flush_state (self);

  _gum_quick_dbus_flush (&self->builtins->dbus);
  _gum_quick_subprocess_flush (&self->builtins->subprocess);
  _gum_quick_file_monitor_flush (&self->builtins->file_monitor);
  _gum_quick_glib_flush (&self->builtins->glib);
  _gum_quick_file_flush (&self->builtins->file);
  _gum_quick_socket_flush (&self->builtins->socket);
  _gum_quick_stream_flush (&self->builtins->stream);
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
  on_js = _gum_quick_vm_is_on_js_thread (self);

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
      (GDestroyNotify) _gum_quick_binding_entry_free);
  user_data_to_free = self->user_data_boxes;
  self->builtins = g_new0 (GumQuickVmBuiltins, 1);
  self->user_data_boxes = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_user_data_box_free);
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
  g_clear_pointer (&self->builtins, g_free);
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
  JSValue global_obj;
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

  _gum_quick_file_init (&self->builtins->file, global_obj, core);
  _gum_quick_checksum_init (&self->builtins->checksum, global_obj, core);
  _gum_quick_stream_init (&self->builtins->stream, global_obj, core);
  _gum_quick_socket_init (&self->builtins->socket, global_obj, &self->builtins->stream, core);
#ifdef HAVE_SQLITE
  _gum_quick_database_init (&self->builtins->database, global_obj, core);
#endif
  _gum_quick_glib_init (&self->builtins->glib, global_obj, core);
  _gum_quick_fs_init (&self->builtins->fs, global_obj, core);
  _gum_quick_file_monitor_init (&self->builtins->file_monitor, global_obj, core);
  _gum_quick_subprocess_init (&self->builtins->subprocess, global_obj, core);
  _gum_quick_dbus_init (&self->builtins->dbus, global_obj, core);

  _gum_quick_core_store_module_data (core, "vm", self);

  _gum_quick_eval_register_classes (rt, self);
  _gum_quick_host_register_classes (rt, ctx, global_obj, self);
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

  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_init_context, &init_op) ||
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
  return _gum_quick_vm_is_on_js_thread (self);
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
        (self->builtins->dbus.exports != NULL && self->builtins->dbus.exports->len > 0) ||
        (self->builtins->dbus.subscriptions != NULL && self->builtins->dbus.subscriptions->len > 0) ||
        (self->builtins->dbus.owned_names != NULL && self->builtins->dbus.owned_names->len > 0) ||
        (self->builtins->file_monitor.monitors != NULL &&
            g_hash_table_size (self->builtins->file_monitor.monitors) > 0) ||
        (self->builtins->glib.signal_sources != NULL &&
            g_hash_table_size (self->builtins->glib.signal_sources) > 0) ||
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

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && _gum_quick_vm_is_live (self), NULL);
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
