/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — VM lifecycle, event-loop ownership & cross-thread dispatch
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquick.h"

#include "gumquickvm-priv.h"
#include "gumquickchecksum.h"
#include "gumquickcore.h"
#include "gumquickdbus.h"
#include "gumquickesm.h"
#include "gumquickfile.h"
#include "gumquickfilemonitor.h"
#include "gumquickfs.h"
#include "gumquickglib.h"
#include "gumquickos.h"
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

enum
{
  GUM_INTERRUPT_NONE    = 0,
  GUM_INTERRUPT_ONCE    = 1,
  GUM_INTERRUPT_FOREVER = 2,
};

#define GUM_INTERRUPT_STATE_MASK 0x03
#define GUM_INTERRUPT_EXECUTING  0x04

struct _GumHandlerBox
{
  gint ref_count;
  union
  {
    GumQuickLogHandler log;
    GumQuickErrorHandler error;
    GumQuickExitHandler exit;
    GumQuickUnhandledSignalHandler signal;
    GumQuickSubprocessHook subprocess;
  } fn;
  gpointer data;
  GDestroyNotify destroy;
};

_Static_assert (GUM_QUICK_VM_SIGNAL_SLOTS == GUM_QUICK_SIGNAL_SLOT_COUNT,
    "GUM_QUICK_VM_SIGNAL_SLOTS must match GUM_QUICK_SIGNAL_SLOT_COUNT");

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
  GumQuickOs os;
};

static GumQuickVm * gum_quick_vm_alloc (void);
static void gum_quick_vm_finalize_fields (GumQuickVm * self);
static void gum_quick_vm_destroy_js_context (GumQuickVm * self);
static void gum_quick_vm_do_start_unload (GumQuickVm * self, gpointer unused);
static void gum_quick_vm_do_deferred_close (GumQuickVm * self, gpointer unused);
static void gum_quick_vm_try_unload (GumQuickVm * self);
static void gum_quick_vm_finish_close (GumQuickVm * self, gboolean on_js);
static void gum_quick_vm_close_internal (GumQuickVm * self);
static void gum_quick_vm_emit_log (GumQuickLogLevel level, const gchar * text,
    gpointer user_data);
static void gum_quick_vm_emit_error (const GumQuickErrorInfo * info,
    gpointer user_data);
static int gum_quick_vm_interrupt_handler (JSContext * ctx, void * opaque);

/* ── Thread-safe VM Weak Reference Anchor & Pure-Opaque Refcounting ──────── */

static GumQuickVmAnchor *
gum_quick_vm_anchor_new (GumQuickVm * vm)
{
  GumQuickVmAnchor * anchor = g_slice_new0 (GumQuickVmAnchor);
  anchor->weak_refs = 1;
  g_mutex_init (&anchor->lock);
  anchor->vm = vm;
  return anchor;
}

GumQuickVmAnchor *
_gum_quick_vm_anchor_ref (GumQuickVmAnchor * anchor)
{
  g_return_val_if_fail (anchor != NULL, NULL);
  g_atomic_int_inc (&anchor->weak_refs);
  return anchor;
}

void
_gum_quick_vm_anchor_unref (GumQuickVmAnchor * anchor)
{
  if (anchor == NULL)
    return;
  if (!g_atomic_int_dec_and_test (&anchor->weak_refs))
    return;
  g_mutex_clear (&anchor->lock);
  g_slice_free (GumQuickVmAnchor, anchor);
}

GumQuickVm *
_gum_quick_vm_anchor_get (GumQuickVmAnchor * anchor)
{
  GumQuickVm * vm = NULL;

  if (anchor == NULL)
    return NULL;

  g_mutex_lock (&anchor->lock);
  if (anchor->vm != NULL)
  {
    g_atomic_int_inc (&anchor->vm->ref_count);
    vm = anchor->vm;
  }
  g_mutex_unlock (&anchor->lock);

  return vm;
}

static gboolean
gum_quick_vm_dec_if_gt_one (GumQuickVm * self)
{
  gint cur;

  do
  {
    cur = g_atomic_int_get (&self->ref_count);
    if (cur <= 1)
      return FALSE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->ref_count, cur, cur - 1));

  return TRUE;
}

GumQuickVm *
_gum_quick_vm_try_ref_for_scope (GumQuickVm * self)
{
  if (self == NULL || self->anchor == NULL)
    return NULL;
  return _gum_quick_vm_anchor_get (self->anchor);
}

GumQuickVm *
gum_quick_vm_ref (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  g_atomic_int_inc (&self->ref_count);
  return self;
}

void
gum_quick_vm_unref (GumQuickVm * self)
{
  if (self == NULL)
    return;

  g_return_if_fail (GUM_IS_QUICK_VM (self));

  if (gum_quick_vm_dec_if_gt_one (self))
    return;

  /* Keep ref_count == 1 and anchor->vm != NULL while close_internal() drains
   * in-flight async/close callbacks so _gum_quick_vm_anchor_get() succeeds. */
  if (!g_atomic_int_get (&self->closed) &&
      g_atomic_int_compare_and_exchange (&self->unref_closing, FALSE, TRUE))
  {
    gum_quick_vm_close_internal (self);
  }

  /* Final 1 -> 0 transition under anchor->lock (zero-window lock-coupled). */
  g_mutex_lock (&self->anchor->lock);
  if (gum_quick_vm_dec_if_gt_one (self))
  {
    if (!g_atomic_int_get (&self->closed))
      g_atomic_int_set (&self->unref_closing, FALSE);
    g_mutex_unlock (&self->anchor->lock);
    return;
  }

  g_atomic_int_set (&self->ref_count, 0);
  self->anchor->vm = NULL;
  g_mutex_unlock (&self->anchor->lock);

  gum_quick_vm_finalize_fields (self);
}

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
  GumQuickVm * vm;
  GMainContext * js_ctx;
  GSource * source;
  GumQuickPostFunc func;
  gpointer user_data;
  GDestroyNotify destroy;
} GumVmPostJob;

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
  GMainContext * js_ctx;

  if (g_atomic_int_get (&self->closed))
    return FALSE;

  js_ctx = self->js_context;
  if (js_ctx != NULL)
  {
    if (g_main_context_is_owner (js_ctx))
      return TRUE;
    if (g_atomic_pointer_get (&self->owner_thread) == g_thread_self ())
    {
      /* Confirm another thread has not acquired js_ctx (e.g. g_main_loop_run)
       * since owner_thread was recorded. */
      if (g_main_context_acquire (js_ctx))
      {
        g_main_context_release (js_ctx);
        return TRUE;
      }
      return FALSE;
    }
    return FALSE;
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

gboolean
_gum_quick_vm_is_in_scope (GumQuickVm * self)
{
  if (g_atomic_int_get (&self->unloaded) || g_atomic_int_get (&self->closed))
    return FALSE;
  if (!_gum_quick_vm_is_on_js_thread (self))
    return FALSE;
  return self->core.current_scope != NULL && self->ctx != NULL;
}

void
_gum_quick_vm_run_on_js_context (GumQuickVm * self,
                                 GumVmOpFunc func,
                                 gpointer data)
{
  GMainContext * js_ctx = self->js_context;

  if (js_ctx == NULL)
    return;

  if (g_main_context_get_thread_default () == js_ctx)
  {
    func (self, data);
    return;
  }

  g_main_context_ref (js_ctx);
  g_main_context_push_thread_default (js_ctx);
  func (self, data);
  g_main_context_pop_thread_default (js_ctx);
  g_main_context_unref (js_ctx);
}

static gboolean
gum_quick_vm_run_async_job (GumVmAsyncJob * job)
{
  if (g_main_context_is_owner (job->js_ctx))
    g_atomic_pointer_set (&job->vm->owner_thread, g_thread_self ());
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
  gum_quick_vm_unref (job->vm);
  g_free (job);
}

void
_gum_quick_vm_post_job (GumQuickVm * self,
                        GumVmOpFunc func,
                        gpointer data,
                        GDestroyNotify destroy)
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
  job->vm = gum_quick_vm_ref (self);
  job->js_ctx = js_ctx;
  job->func = func;
  job->data = data;
  job->destroy = destroy;

  src = g_idle_source_new ();
  g_source_set_priority (src, G_PRIORITY_DEFAULT);
  g_source_set_callback (src, (GSourceFunc) gum_quick_vm_run_async_job, job,
      (GDestroyNotify) gum_quick_vm_async_job_free);
  g_source_attach (src, js_ctx);
  g_mutex_unlock (&self->state_mutex);

  g_source_unref (src);
  g_main_context_wakeup (self->js_context);
}

static gboolean
gum_quick_vm_run_post_job (GumVmPostJob * job)
{
  GumQuickVm * vm = job->vm;

  if (g_main_context_is_owner (job->js_ctx))
    g_atomic_pointer_set (&vm->owner_thread, g_thread_self ());
  g_main_context_push_thread_default (job->js_ctx);

  if (_gum_quick_vm_is_live (vm) && vm->ctx != NULL && !vm->core.flushing)
  {
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, &vm->core);
    if (_gum_quick_vm_is_live (vm) && !vm->core.flushing)
    {
      job->func (vm, vm->core.ctx, job->user_data);
      if (JS_HasException (vm->core.ctx))
        _gum_quick_scope_catch_and_emit (&scope);
    }
    _gum_quick_scope_leave (&scope);
  }

  g_main_context_pop_thread_default (job->js_ctx);
  return G_SOURCE_REMOVE;
}

static void
gum_quick_vm_post_job_free (GumVmPostJob * job)
{
  g_mutex_lock (&job->vm->state_mutex);
  if (job->source != NULL)
  {
    g_ptr_array_remove_fast (job->vm->pending_post_sources, job->source);
    job->source = NULL;
  }
  g_mutex_unlock (&job->vm->state_mutex);

  g_atomic_int_add (&job->vm->pending_posts, -1);

  if (job->destroy != NULL)
    job->destroy (job->user_data);
  g_clear_pointer (&job->js_ctx, g_main_context_unref);
  gum_quick_vm_unref (job->vm);
  g_free (job);
}

gboolean
gum_quick_vm_post (GumQuickVm * self,
                   GumQuickPostFunc func,
                   gpointer user_data,
                   GDestroyNotify destroy)
{
  GMainContext * js_ctx;
  GumVmPostJob * job;
  GSource * src;

  if (!GUM_IS_QUICK_VM (self) || func == NULL)
  {
    if (destroy != NULL)
      destroy (user_data);
    return FALSE;
  }

  g_mutex_lock (&self->state_mutex);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      self->js_context == NULL)
  {
    g_mutex_unlock (&self->state_mutex);
    if (destroy != NULL)
      destroy (user_data);
    return FALSE;
  }

  js_ctx = g_main_context_ref (self->js_context);
  job = g_new0 (GumVmPostJob, 1);
  job->vm = gum_quick_vm_ref (self);
  job->js_ctx = js_ctx;
  job->func = func;
  job->user_data = user_data;
  job->destroy = destroy;

  g_atomic_int_inc (&self->pending_posts);

  src = g_idle_source_new ();
  g_source_set_priority (src, G_PRIORITY_DEFAULT);
  job->source = src;
  g_source_set_callback (src, (GSourceFunc) gum_quick_vm_run_post_job, job,
      (GDestroyNotify) gum_quick_vm_post_job_free);
  g_ptr_array_add (self->pending_post_sources, g_source_ref (src));
  g_source_attach (src, js_ctx);
  g_main_context_wakeup (js_ctx);
  g_mutex_unlock (&self->state_mutex);

  g_source_unref (src);
  return TRUE;
}

static void
gum_quick_vm_sync_job_unref (GumVmSyncJob * job)
{
  if (!g_atomic_int_dec_and_test (&job->ref_count))
    return;
  g_cond_clear (&job->cond);
  g_mutex_clear (&job->mutex);
  g_clear_pointer (&job->js_ctx, g_main_context_unref);
  gum_quick_vm_unref (job->vm);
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
  if (g_main_context_is_owner (job->js_ctx))
    g_atomic_pointer_set (&job->vm->owner_thread, g_thread_self ());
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

  if (g_main_context_is_owner (js_ctx))
  {
    g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
    g_main_context_push_thread_default (js_ctx);
    func (self, data);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
    return TRUE;
  }

  /* If caller is the recorded owner and js_ctx is currently unowned, hold
   * js_ctx acquired across inline execution so no other thread can concurrently
   * enter g_main_loop_run() mid-call. */
  if (g_atomic_pointer_get (&self->owner_thread) == g_thread_self () &&
      g_main_context_acquire (js_ctx))
  {
    g_main_context_push_thread_default (js_ctx);
    func (self, data);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_release (js_ctx);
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
  job->vm = gum_quick_vm_ref (self);
  job->js_ctx = js_ctx;
  job->func = func;
  job->data = data;
  g_mutex_init (&job->mutex);
  g_cond_init (&job->cond);

  src = g_idle_source_new ();
  g_source_set_priority (src, G_PRIORITY_DEFAULT);
  job->source = src;
  g_source_set_callback (src, (GSourceFunc) gum_quick_vm_run_sync_job, job,
      (GDestroyNotify) gum_quick_vm_sync_job_source_destroy);
  g_ptr_array_add (self->pending_sync_sources, g_source_ref (src));
  g_source_attach (src, js_ctx);
  g_mutex_unlock (&self->state_mutex);

  g_source_unref (src);
  g_main_context_wakeup (self->js_context);

  g_mutex_lock (&job->mutex);
  while (!job->done)
    g_cond_wait (&job->cond, &job->mutex);
  executed = job->executed;
  g_mutex_unlock (&job->mutex);

  gum_quick_vm_sync_job_unref (job);
  return executed;
}

/* ── GumQuickVm allocation & initialization ──────────────────────────────── */

static GumQuickVm *
gum_quick_vm_alloc (void)
{
  GumQuickVm * self = g_new0 (GumQuickVm, 1);

  self->magic = GUM_QUICK_VM_MAGIC;
  self->ref_count = 1;
  self->anchor = gum_quick_vm_anchor_new (self);

  g_rec_mutex_init (&self->scope_mutex);
  g_mutex_init (&self->exec_mutex);
  g_mutex_init (&self->unload_mutex);
  g_cond_init (&self->unload_cond);
  g_mutex_init (&self->handler_mutex);
  g_mutex_init (&self->process_mutex);
  g_mutex_init (&self->state_mutex);
  g_cond_init (&self->activity_cond);
  self->builtins = g_new0 (GumQuickVmBuiltins, 1);
  self->user_data_boxes = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_user_data_box_free);
  self->bindings = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_binding_entry_free);
  self->callbacks = g_hash_table_new (NULL, NULL);
  self->deferred_free_vals = g_array_new (FALSE, FALSE, sizeof (JSValue));
  self->pending_sync_sources = g_ptr_array_new_with_free_func (
      (GDestroyNotify) g_source_unref);
  self->pending_post_sources = g_ptr_array_new_with_free_func (
      (GDestroyNotify) g_source_unref);
  self->env_overrides = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, g_free);
  self->native_module_policy = GUM_QUICK_NATIVE_MODULES_DISABLED;
  self->native_module_dirs = g_ptr_array_new_with_free_func (g_free);
  self->module_dir_aliases = g_ptr_array_new_with_free_func (
      _gum_quick_module_dir_alias_free);
  self->native_module_defs = g_hash_table_new_full (NULL, NULL, NULL,
      _gum_quick_native_reg_free);
  self->native_module_exports = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, NULL);
  self->native_module_aliases = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, g_free);
  self->class_defs = g_hash_table_new (NULL, NULL);
  self->classes_by_id = g_ptr_array_new ();

  return self;
}

static GumHandlerBox *
gum_handler_box_new (gpointer data,
                     GDestroyNotify destroy)
{
  GumHandlerBox * box = g_slice_new0 (GumHandlerBox);
  box->ref_count = 1;
  box->data = data;
  box->destroy = destroy;
  return box;
}

static GumHandlerBox *
gum_handler_box_ref (GumHandlerBox * box)
{
  if (box != NULL)
    g_atomic_int_inc (&box->ref_count);
  return box;
}

static void
gum_handler_box_unref (GumHandlerBox * box)
{
  if (box == NULL || !g_atomic_int_dec_and_test (&box->ref_count))
    return;
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_slice_free (GumHandlerBox, box);
}

static void
gum_quick_vm_replace_handler_box (GumQuickVm * self,
                                  GumHandlerBox ** slot,
                                  GumHandlerBox * next)
{
  GumHandlerBox * prev = NULL;

  g_mutex_lock (&self->handler_mutex);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    prev = next;
  }
  else
  {
    prev = *slot;
    *slot = next;
  }
  g_mutex_unlock (&self->handler_mutex);

  gum_handler_box_unref (prev);
}

void
_gum_quick_vm_emit_exit (GumQuickVm * self,
                         gint code)
{
  GumHandlerBox * box = NULL;

  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  g_mutex_lock (&self->handler_mutex);
  if (!g_atomic_int_get (&self->closing) && !g_atomic_int_get (&self->closed))
    box = gum_handler_box_ref (self->exit_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    box->fn.exit (self, code, box->data);
    gum_handler_box_unref (box);
  }
}

static void
gum_quick_vm_emit_log (GumQuickLogLevel level,
                       const gchar * text,
                       gpointer user_data)
{
  GumQuickVm * self = user_data;
  GumHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_handler_box_ref (self->log_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    box->fn.log (self, level, text, box->data);
    gum_handler_box_unref (box);
  }
}

static void
gum_quick_vm_emit_error (const GumQuickErrorInfo * info,
                         gpointer user_data)
{
  GumQuickVm * self = user_data;
  GumHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_handler_box_ref (self->error_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    box->fn.error (self, info, box->data);
    gum_handler_box_unref (box);
  }
}

static void
gum_quick_vm_clear_interrupt_state (GumQuickVm * self)
{
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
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
gum_quick_vm_interrupt_handler (JSContext * ctx,
                                void * opaque)
{
  GumQuickVm * self = opaque;
  gint old_val;

  (void) ctx;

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
  gboolean live;
  gint old_val, new_val;

  live = !g_atomic_int_get (&self->unloading) &&
      !g_atomic_int_get (&self->unloaded) &&
      !g_atomic_int_get (&self->closing) &&
      !g_atomic_int_get (&self->closed);

  g_mutex_lock (&self->exec_mutex);
  if (live)
  {
    self->exec_active = TRUE;
    self->exec_enter_mono_us = g_get_monotonic_time ();
    self->exec_seq = ++self->exec_seq_counter;
  }
  else
  {
    self->exec_active = FALSE;
    self->exec_enter_mono_us = 0;
    self->exec_seq = 0;
  }

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val | GUM_INTERRUPT_EXECUTING;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
  g_mutex_unlock (&self->exec_mutex);
}

void
_gum_quick_vm_on_scope_left (GumQuickVm * self)
{
  gint old_val, new_val;

  g_mutex_lock (&self->exec_mutex);
  self->exec_active = FALSE;
  self->exec_enter_mono_us = 0;
  self->exec_seq = 0;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val & ~GUM_INTERRUPT_EXECUTING;
    if ((new_val & GUM_INTERRUPT_STATE_MASK) == GUM_INTERRUPT_ONCE)
      new_val = (new_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
  g_mutex_unlock (&self->exec_mutex);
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

    _gum_quick_os_dispose (&self->builtins->os);
    _gum_quick_dbus_dispose (&self->builtins->dbus);
    _gum_quick_subprocess_dispose (&self->builtins->subprocess);
    _gum_quick_file_monitor_dispose (&self->builtins->file_monitor);
    _gum_quick_fs_dispose (&self->builtins->fs);
    _gum_quick_glib_dispose (&self->builtins->glib);
#ifdef HAVE_SQLITE
    _gum_quick_database_dispose (&self->builtins->database);
#endif
    _gum_quick_socket_dispose (&self->builtins->socket);
    _gum_quick_file_dispose (&self->builtins->file);
    _gum_quick_stream_dispose (&self->builtins->stream);
    _gum_quick_checksum_dispose (&self->builtins->checksum);

    /* Layer-2 dispose in strict DAG order: Loop -> Async (before Resource so
     * pending tickets release while res->core != NULL) -> Resource -> Value
     * -> Esm -> Mem -> Core. */
    _gum_quick_loop_dispose (&self->loop_state);
    _gum_quick_async_dispose (core);
    _gum_quick_resources_dispose (core);
    _gum_quick_value_dispose (&self->value_state, core->ctx);
    _gum_quick_esm_dispose (&self->esm_state);
    _gum_quick_mem_dispose (&self->mem_state, core->ctx);
    _gum_quick_core_dispose (core);

    _gum_quick_scope_leave (&scope);
  }

  {
    GumQuickScope scope = GUM_QUICK_SCOPE_INIT (core);

    g_rec_mutex_lock (&self->scope_mutex);
    core->current_scope = &scope;
    self->mem_state.runtime_destroying = TRUE;

    JS_FreeContext (self->ctx);
    self->ctx = NULL;
    core->ctx = NULL;

    JS_SetInterruptHandler (self->rt, NULL, NULL);
    g_atomic_int_set (&self->interrupt_state, GUM_INTERRUPT_NONE);

    JS_FreeRuntime (self->rt);
    self->rt = NULL;
    core->rt = NULL;

    core->current_scope = NULL;
    g_rec_mutex_unlock (&self->scope_mutex);
  }

  _gum_quick_os_finalize (&self->builtins->os);
  _gum_quick_dbus_finalize (&self->builtins->dbus);
  _gum_quick_subprocess_finalize (&self->builtins->subprocess);
  _gum_quick_file_monitor_finalize (&self->builtins->file_monitor);
  _gum_quick_fs_finalize (&self->builtins->fs);
  _gum_quick_glib_finalize (&self->builtins->glib);
#ifdef HAVE_SQLITE
  _gum_quick_database_finalize (&self->builtins->database);
#endif
  _gum_quick_socket_finalize (&self->builtins->socket);
  _gum_quick_file_finalize (&self->builtins->file);
  _gum_quick_stream_finalize (&self->builtins->stream);
  _gum_quick_checksum_finalize (&self->builtins->checksum);

  _gum_quick_async_finalize (&self->async_state);
  _gum_quick_resources_finalize (&self->resource_registry);
  _gum_quick_loop_finalize (&self->loop_state);
  _gum_quick_value_finalize (&self->value_state);
  _gum_quick_esm_finalize (&self->esm_state);
  _gum_quick_core_finalize (core);
}

static void
gum_quick_vm_try_unload (GumQuickVm * self)
{
  GumQuickScope scope;
  gboolean ready = FALSE;

  if (g_atomic_int_get (&self->unloaded))
    return;

  if (self->ctx == NULL)
  {
    g_mutex_lock (&self->unload_mutex);
    g_atomic_int_set (&self->loaded, FALSE);
    g_atomic_int_set (&self->unloaded, TRUE);
    g_cond_broadcast (&self->unload_cond);
    g_mutex_unlock (&self->unload_mutex);
    if (g_atomic_int_get (&self->deferred_close))
      gum_quick_vm_finish_close (self, TRUE);
    return;
  }

  _gum_quick_scope_enter (&scope, &self->core);

  /* Step 0: mark flushing BEFORE host/builtins flush so callbacks see flushing state. */
  self->core.flushing = TRUE;

  _gum_quick_host_flush_state (self);

  _gum_quick_os_flush (&self->builtins->os);
  _gum_quick_dbus_flush (&self->builtins->dbus);
  _gum_quick_subprocess_flush (&self->builtins->subprocess);
  _gum_quick_file_monitor_flush (&self->builtins->file_monitor);
  _gum_quick_glib_flush (&self->builtins->glib);
  _gum_quick_socket_flush (&self->builtins->socket);
  _gum_quick_file_flush (&self->builtins->file);
  _gum_quick_stream_flush (&self->builtins->stream);

  _gum_quick_loop_flush (&self->loop_state);
  _gum_quick_resources_flush (&self->core);
  _gum_quick_async_flush (&self->core);
  _gum_quick_esm_flush (&self->esm_state);
  _gum_quick_core_flush_finish (&self->core, NULL, NULL, NULL);

  _gum_quick_scope_leave (&scope);

  /* Latch readiness STRICTLY AFTER _gum_quick_scope_leave() drains microtasks
   * so microtask side-effects cannot leave in-flight ops when JSRuntime frees. */
  g_rec_mutex_lock (&self->scope_mutex);
  if (self->core.usage_count == 0)
  {
    ready = TRUE;
  }
  else if (self->core.flush_notify == NULL)
  {
    self->core.flush_notify = (GumQuickFlushNotify) gum_quick_vm_try_unload;
    self->core.flush_data = gum_quick_vm_ref (self);
    self->core.flush_data_destroy = (GDestroyNotify) gum_quick_vm_unref;
  }
  g_rec_mutex_unlock (&self->scope_mutex);

  if (ready)
  {
    gum_quick_vm_destroy_js_context (self);

    g_mutex_lock (&self->unload_mutex);
    g_atomic_int_set (&self->loaded, FALSE);
    g_atomic_int_set (&self->unloaded, TRUE);
    g_cond_broadcast (&self->unload_cond);
    g_mutex_unlock (&self->unload_mutex);

    if (g_atomic_int_get (&self->deferred_close))
      gum_quick_vm_finish_close (self, TRUE);
  }
}

static void
gum_quick_vm_do_start_unload (GumQuickVm * self,
                            gpointer unused)
{
  (void) unused;

  if (!g_atomic_int_compare_and_exchange (&self->unloading, FALSE, TRUE))
    return;

  gum_quick_vm_clear_interrupt_state (self);
  gum_quick_vm_try_unload (self);
}

static void
gum_quick_vm_do_deferred_close (GumQuickVm * self,
                                gpointer unused)
{
  (void) unused;

  gum_quick_vm_do_start_unload (self, NULL);
  if (g_atomic_int_get (&self->unloaded))
    gum_quick_vm_finish_close (self, TRUE);
}

static void
gum_quick_vm_do_sync_signal_source (GumQuickVm * self,
                                    gpointer data)
{
  gint signum = GPOINTER_TO_INT (data);

  if (_gum_quick_vm_is_live (self))
    _gum_quick_os_sync_signal_source (&self->builtins->os, signum);
}

static void
gum_quick_vm_do_deliver_signal (GumQuickVm * self,
                                gpointer data)
{
  gint signum = GPOINTER_TO_INT (data);
  gint idx = _gum_quick_os_signal_slot_index (signum);
  gboolean handled = FALSE;
  GumHandlerBox * box = NULL;

  if (idx < 0)
    return;

  if (_gum_quick_vm_is_live (self) && self->builtins != NULL)
    handled = _gum_quick_os_dispatch_signal (&self->builtins->os, signum);

  g_mutex_lock (&self->state_mutex);
  if (self->signal_pending_deliveries[idx] > 0)
    self->signal_pending_deliveries[idx]--;
  if (!handled && _gum_quick_vm_is_live (self) &&
      self->signal_unhandled[idx] != NULL)
  {
    box = gum_handler_box_ref (self->signal_unhandled[idx]);
  }
  g_mutex_unlock (&self->state_mutex);

  if (box != NULL)
  {
    box->fn.signal (self, signum, box->data);
    gum_handler_box_unref (box);
  }
}

static void
gum_quick_vm_finish_close (GumQuickVm * self,
                           gboolean on_js)
{
  GMainContext * js_ctx = NULL;
  GPtrArray * sync_sources_to_cancel = NULL;
  GPtrArray * post_sources_to_cancel = NULL;
  GPtrArray * bindings_to_free;
  GPtrArray * user_data_to_free;

  if (!g_atomic_int_compare_and_exchange (&self->close_finished, FALSE, TRUE))
    return;

  /* Clear handlers so queued threaded log/error/exit/subprocess/signal dispatches never fire post-close. */
  {
    GumHandlerBox * prev_log;
    GumHandlerBox * prev_err;
    GumHandlerBox * prev_exit;
    GumHandlerBox * prev_subproc;
    GumHandlerBox * prev_sig[GUM_QUICK_VM_SIGNAL_SLOTS] = { NULL };

    g_mutex_lock (&self->handler_mutex);
    prev_log = g_steal_pointer (&self->log_box);
    prev_err = g_steal_pointer (&self->error_box);
    prev_exit = g_steal_pointer (&self->exit_box);
    prev_subproc = g_steal_pointer (&self->subprocess_box);
    g_mutex_unlock (&self->handler_mutex);

    g_mutex_lock (&self->state_mutex);
    for (gint i = 0; i < GUM_QUICK_VM_SIGNAL_SLOTS; i++)
    {
      prev_sig[i] = g_steal_pointer (&self->signal_unhandled[i]);
      self->signal_pending_deliveries[i] = 0;
    }
    g_mutex_unlock (&self->state_mutex);

    gum_handler_box_unref (prev_log);
    gum_handler_box_unref (prev_err);
    gum_handler_box_unref (prev_exit);
    gum_handler_box_unref (prev_subproc);
    for (gint i = 0; i < GUM_QUICK_VM_SIGNAL_SLOTS; i++)
      gum_handler_box_unref (prev_sig[i]);
  }

  g_mutex_lock (&self->state_mutex);
  if (self->js_context != NULL)
    js_ctx = g_main_context_ref (self->js_context);
  g_atomic_int_set (&self->closed, TRUE);
  g_atomic_int_set (&self->quit_requested, TRUE);
  self->flushed = TRUE;

  if (self->pending_sync_sources->len > 0)
  {
    sync_sources_to_cancel = self->pending_sync_sources;
    self->pending_sync_sources = g_ptr_array_new_with_free_func (
        (GDestroyNotify) g_source_unref);
  }
  if (self->pending_post_sources->len > 0)
  {
    post_sources_to_cancel = self->pending_post_sources;
    self->pending_post_sources = g_ptr_array_new_with_free_func (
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
  if (post_sources_to_cancel != NULL)
  {
    for (guint i = 0; i < post_sources_to_cancel->len; i++)
      g_source_destroy (g_ptr_array_index (post_sources_to_cancel, i));
    g_ptr_array_unref (post_sources_to_cancel);
  }

  if (on_js && js_ctx != NULL)
  {
    /* Bounded drain completes VM teardown idles without livelocking shared host loops. */
    g_main_context_push_thread_default (js_ctx);
    for (guint i = 0; i < 64 && g_main_context_iteration (js_ctx, FALSE); i++)
    {
    }
    g_main_context_pop_thread_default (js_ctx);
  }

  g_clear_pointer (&js_ctx, g_main_context_unref);

  g_mutex_lock (&self->state_mutex);
  while (self->active_activity_queries > 0)
    g_cond_wait (&self->activity_cond, &self->state_mutex);
  bindings_to_free = self->bindings;
  self->bindings = g_ptr_array_new_with_free_func (
      (GDestroyNotify) _gum_quick_binding_entry_free);
  user_data_to_free = self->user_data_boxes;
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
gum_quick_vm_close_internal (GumQuickVm * self)
{
  GMainContext * js_ctx;
  gboolean on_js;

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
      if (self->core.scope_depth > 0)
      {
        /* Re-entrant close inside an active JS callback: cannot destroy
         * JSRuntime on the live QuickJS stack; defer unload & finish_close. */
        g_warning ("gum_quick_vm_close() called re-entrantly inside JS scope; deferring unload");
        g_atomic_int_set (&self->deferred_close, TRUE);
        gum_quick_vm_set_interrupt_forever (self);
        _gum_quick_vm_post_job (self, gum_quick_vm_do_deferred_close, NULL,
            NULL);
        g_clear_pointer (&js_ctx, g_main_context_unref);
        return;
      }
      g_main_context_push_thread_default (js_ctx);
      gum_quick_vm_do_start_unload (self, NULL);
      while (!g_atomic_int_get (&self->unloaded))
        g_main_context_iteration (js_ctx, TRUE);
      g_main_context_pop_thread_default (js_ctx);
    }
    else if (js_ctx != NULL)
    {
      /* If nobody currently owns/pumps js_ctx (e.g. gum_quick_vm_run returned idle),
       * acquire it and pump unload locally instead of deadlocking on unload_cond. */
      if (g_main_context_acquire (js_ctx))
      {
        g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
        on_js = TRUE;
        g_main_context_push_thread_default (js_ctx);
        gum_quick_vm_do_start_unload (self, NULL);
        while (!g_atomic_int_get (&self->unloaded))
          g_main_context_iteration (js_ctx, TRUE);
        g_main_context_pop_thread_default (js_ctx);
        g_main_context_release (js_ctx);
      }
      else
      {
        _gum_quick_vm_post_job (self, gum_quick_vm_do_start_unload, NULL, NULL);
        g_mutex_lock (&self->unload_mutex);
        while (!g_atomic_int_get (&self->unloaded))
          g_cond_wait (&self->unload_cond, &self->unload_mutex);
        g_mutex_unlock (&self->unload_mutex);
      }
    }
  }
  else
  {
    g_atomic_int_set (&self->unloaded, TRUE);
  }

  g_clear_pointer (&js_ctx, g_main_context_unref);
  gum_quick_vm_finish_close (self, on_js);
}

static void
gum_quick_vm_finalize_fields (GumQuickVm * self)
{
  g_clear_pointer (&self->deferred_free_vals, g_array_unref);
  g_clear_pointer (&self->pending_sync_sources, g_ptr_array_unref);
  g_clear_pointer (&self->pending_post_sources, g_ptr_array_unref);
  g_clear_pointer (&self->native_module_dirs, g_ptr_array_unref);
  g_clear_pointer (&self->module_dir_aliases, g_ptr_array_unref);
  g_clear_pointer (&self->native_module_defs, g_hash_table_unref);
  g_clear_pointer (&self->native_module_exports, g_hash_table_unref);
  g_clear_pointer (&self->native_module_aliases, g_hash_table_unref);
  g_clear_pointer (&self->class_defs, g_hash_table_unref);
  g_clear_pointer (&self->classes_by_id, g_ptr_array_unref);
  g_clear_pointer (&self->callbacks, g_hash_table_unref);
  g_clear_pointer (&self->bindings, g_ptr_array_unref);
  g_clear_pointer (&self->user_data_boxes, g_ptr_array_unref);
  g_clear_pointer (&self->builtins, g_free);
  g_clear_pointer (&self->js_context, g_main_context_unref);
  g_clear_pointer (&self->log_box, gum_handler_box_unref);
  g_clear_pointer (&self->error_box, gum_handler_box_unref);
  g_clear_pointer (&self->exit_box, gum_handler_box_unref);
  g_clear_pointer (&self->subprocess_box, gum_handler_box_unref);
  for (gint i = 0; i < GUM_QUICK_VM_SIGNAL_SLOTS; i++)
    g_clear_pointer (&self->signal_unhandled[i], gum_handler_box_unref);
  g_strfreev (self->script_args);
  g_free (self->script_path);
  g_clear_pointer (&self->env_overrides, g_hash_table_unref);
  g_cond_clear (&self->activity_cond);
  g_mutex_clear (&self->state_mutex);
  g_mutex_clear (&self->process_mutex);
  g_mutex_clear (&self->handler_mutex);
  g_cond_clear (&self->unload_cond);
  g_mutex_clear (&self->unload_mutex);
  g_mutex_clear (&self->exec_mutex);
  g_rec_mutex_clear (&self->scope_mutex);
  g_clear_pointer (&self->anchor, _gum_quick_vm_anchor_unref);
  self->magic = 0;
  g_free (self);
}

typedef struct
{
  const GumQuickVmOptions * options;
  gboolean ok;
  GError * error;
} GumInitContextOp;

static int
gum_quick_vm_ensure_can_compile (JSContext * ctx,
                                 const JSCompileInfo * info,
                                 void * opaque)
{
  (void) ctx;
  (void) info;
  (void) opaque;
  /* Returning -1 lets QuickJS throw tamper-proof EvalError("code generation from strings disallowed"). */
  return -1;
}

static void
gum_quick_vm_do_init_context (GumQuickVm * self,
                            gpointer data)
{
  GumInitContextOp * op = data;
  GumQuickCore * core = &self->core;
  JSRuntime * rt;
  JSContext * ctx;
  JSValue global_obj;
  GumQuickScope init_scope = GUM_QUICK_SCOPE_INIT (core);
  GumQuickScope scope;

  const GumQuickVmOptions * opts = op->options;

  if (!_gum_quick_mem_init (&self->mem_state, opts, &op->error))
  {
    op->ok = FALSE;
    return;
  }

  rt = _gum_quick_mem_new_runtime (&self->mem_state);
  if (rt == NULL)
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to allocate QuickJS runtime");
    op->ok = FALSE;
    return;
  }
  JS_SetRuntimeOpaque (rt, core);
  _gum_quick_runtime_apply_debug_flags (rt);
  if (opts != NULL)
  {
    if (opts->max_stack_size_bytes > 0)
      JS_SetMaxStackSize (rt, opts->max_stack_size_bytes);
    if (opts->gc_threshold_bytes > 0)
      JS_SetGCThreshold (rt, opts->gc_threshold_bytes);
    if (opts->disallow_code_generation)
    {
      const JSDynamicCodeHooks hooks = {
        .ensure_can_compile = gum_quick_vm_ensure_can_compile,
      };
      JS_SetDynamicCodeHooks (rt, &hooks, NULL);
    }
  }

  ctx = _gum_quick_context_new (rt);
  if (ctx == NULL)
  {
    JS_FreeRuntime (rt);
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to allocate QuickJS context");
    op->ok = FALSE;
    return;
  }
  JS_SetContextOpaque (ctx, core);

  self->rt = rt;
  self->ctx = ctx;

  /* Bind the 7 Layer-2 fixed runtime services inline inside GumQuickVm. */
  core->mem       = &self->mem_state;
  core->value     = &self->value_state;
  core->variant   = &self->variant_state;
  core->esm       = &self->esm_state;
  core->loop      = &self->loop_state;
  core->resources = &self->resource_registry;
  core->async     = &self->async_state;

  global_obj = JS_GetGlobalObject (ctx);

  /* Layer-1 Core foundation init. */
  _gum_quick_core_init (core, self, self->anchor, ctx, global_obj,
      &self->scope_mutex, gum_quick_vm_emit_log, gum_quick_vm_emit_error,
      self, self->js_context);

  core->current_scope = &init_scope;

  /* Layer-2 fixed runtime services init (bottom-up DAG order). */
  _gum_quick_mem_init_transfer_wrapper (ctx, &self->mem_state, global_obj);
  _gum_quick_value_init (&self->value_state, ctx, global_obj);
  _gum_quick_variant_init (&self->variant_state, core, global_obj);
  _gum_quick_esm_init (&self->esm_state, core, ctx);
  _gum_quick_loop_init (&self->loop_state, core, ctx, global_obj);
  _gum_quick_resources_init (&self->resource_registry);
  _gum_quick_async_init (&self->async_state, core, ctx, global_obj);

  /* Layer-3 built-in bindings init. */
  _gum_quick_checksum_init (&self->builtins->checksum, global_obj, core);
  _gum_quick_stream_init (&self->builtins->stream, global_obj, core);
  _gum_quick_file_init (&self->builtins->file, global_obj, core);
  _gum_quick_socket_init (&self->builtins->socket, global_obj, &self->builtins->stream, core);
#ifdef HAVE_SQLITE
  _gum_quick_database_init (&self->builtins->database, global_obj, core);
#endif
  _gum_quick_glib_init (&self->builtins->glib, global_obj, core);
  _gum_quick_fs_init (&self->builtins->fs, global_obj, core);
  _gum_quick_file_monitor_init (&self->builtins->file_monitor, global_obj, core);
  _gum_quick_subprocess_init (&self->builtins->subprocess, global_obj, core);
  _gum_quick_dbus_init (&self->builtins->dbus, global_obj, core);
  _gum_quick_os_init (&self->builtins->os, global_obj, &self->builtins->stream,
      &self->builtins->socket, core);

  _gum_quick_host_register_classes (rt, ctx, global_obj, self);
  JS_FreeValue (ctx, global_obj);

  core->current_scope = NULL;

  JS_SetInterruptHandler (rt, gum_quick_vm_interrupt_handler, self);

  _gum_quick_scope_enter (&scope, core);
  {
    JSValue prim = JS_NewObject (ctx);
    if (JS_IsException (prim))
    {
      JSValue exc = JS_GetException (ctx);
      const char * msg = JS_ToCString (ctx, exc);
      g_set_error (&op->error, GUM_ERROR, GUM_ERROR_FAILED, "%s",
          (msg != NULL) ? msg : "failed to allocate bootstrap object");
      if (msg != NULL)
        JS_FreeCString (ctx, msg);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      _gum_quick_core_populate_bootstrap (core, ctx, prim);
      _gum_quick_loop_populate_bootstrap (&self->loop_state, ctx, prim);
      _gum_quick_async_populate_bootstrap (&self->async_state, ctx, prim);
      _gum_quick_esm_populate_bootstrap (&self->esm_state, ctx, prim);
      op->ok = _gum_quick_esm_load_runtime (&self->esm_state, ctx, prim,
          &op->error);
      JS_FreeValue (ctx, prim);
    }
  }
  _gum_quick_scope_leave (&scope);

  if (op->ok)
  {
    g_atomic_int_set (&self->loaded, TRUE);
  }
  else
  {
    g_atomic_int_set (&self->unloading, TRUE);
    gum_quick_vm_try_unload (self);
    if (!g_atomic_int_get (&self->unloaded))
    {
      gum_quick_vm_destroy_js_context (self);
      g_atomic_int_set (&self->unloaded, TRUE);
    }
  }
}

static void
gum_quick_vm_do_gc (GumQuickVm * self,
                    gpointer unused)
{
  (void) unused;
  if (self->rt != NULL && !g_atomic_int_get (&self->unloaded))
    JS_RunGC (self->rt);
}

void
gum_quick_vm_gc (GumQuickVm * self)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;
  _gum_quick_vm_run_sync (self, gum_quick_vm_do_gc, NULL);
}

GumQuickVm *
gum_quick_vm_new (GMainContext * context,
                  GError ** error)
{
  return gum_quick_vm_new_with_options (context, NULL, error);
}

GumQuickVm *
gum_quick_vm_new_with_options (GMainContext * context,
                               const GumQuickVmOptions * options,
                               GError ** error)
{
  GumQuickVm * self;
  GumInitContextOp init_op = { .options = options };
  gboolean acquired = FALSE;

  self = gum_quick_vm_alloc ();
  self->js_context = (context != NULL)
      ? g_main_context_ref (context)
      : g_main_context_ref_thread_default ();

  /* Only bind owner_thread to caller when caller owns or can acquire js_context;
   * if another thread actively drives context, route init onto that thread. */
  if (context == NULL || g_main_context_is_owner (self->js_context))
  {
    g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
  }
  else if (g_main_context_acquire (self->js_context))
  {
    acquired = TRUE;
    g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
  }

  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_init_context, &init_op) ||
      !init_op.ok)
  {
    if (acquired)
      g_main_context_release (self->js_context);
    if (init_op.error != NULL)
      g_propagate_error (error, init_op.error);
    else
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Failed to initialize GumQuickVm");
    gum_quick_vm_unref (self);
    return NULL;
  }

  if (acquired)
    g_main_context_release (self->js_context);

  return self;
}

/* ── Thread-safe Per-VM Environment Overlay ─────────────────────────────── */

gchar *
_gum_quick_vm_getenv (GumQuickVm * self,
                      const gchar * name)
{
  gchar * out = NULL;
  gpointer val = NULL;
  gboolean found = FALSE;

  if (self != NULL)
  {
    g_mutex_lock (&self->process_mutex);
    found = g_hash_table_lookup_extended (self->env_overrides, name, NULL, &val);
    if (found)
      out = (val != NULL) ? g_strdup ((const gchar *) val) : NULL;
    g_mutex_unlock (&self->process_mutex);
    if (found)
      return out;
  }

  {
    const gchar * sys = g_getenv (name);
    return (sys != NULL) ? g_strdup (sys) : NULL;
  }
}

gboolean
_gum_quick_vm_setenv (GumQuickVm * self,
                      const gchar * name,
                      const gchar * value,
                      gboolean overwrite)
{
  if (self == NULL)
    return FALSE;

  g_mutex_lock (&self->process_mutex);
  if (!overwrite)
  {
    gpointer existing = NULL;
    gboolean found = g_hash_table_lookup_extended (self->env_overrides, name,
        NULL, &existing);
    if ((found && existing != NULL) || (!found && g_getenv (name) != NULL))
    {
      g_mutex_unlock (&self->process_mutex);
      return TRUE;
    }
  }
  g_hash_table_replace (self->env_overrides, g_strdup (name), g_strdup (value));
  g_mutex_unlock (&self->process_mutex);
  return TRUE;
}

void
_gum_quick_vm_unsetenv (GumQuickVm * self,
                        const gchar * name)
{
  if (self == NULL)
    return;

  g_mutex_lock (&self->process_mutex);
  g_hash_table_replace (self->env_overrides, g_strdup (name), NULL);
  g_mutex_unlock (&self->process_mutex);
}

gchar **
_gum_quick_vm_listenv (GumQuickVm * self)
{
  GHashTable * merged = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, NULL);
  gchar ** sys_env = g_listenv ();
  GPtrArray * out = g_ptr_array_new ();
  GHashTableIter iter;
  gpointer k, v;

  if (sys_env != NULL)
  {
    for (gchar ** p = sys_env; *p != NULL; p++)
      g_hash_table_add (merged, g_strdup (*p));
    g_strfreev (sys_env);
  }

  if (self != NULL)
  {
    g_mutex_lock (&self->process_mutex);
    if (self->env_overrides != NULL)
    {
      g_hash_table_iter_init (&iter, self->env_overrides);
      while (g_hash_table_iter_next (&iter, &k, &v))
      {
        if (v == NULL)
          g_hash_table_remove (merged, k);
        else
          g_hash_table_add (merged, g_strdup ((const gchar *) k));
      }
    }
    g_mutex_unlock (&self->process_mutex);
  }

  g_hash_table_iter_init (&iter, merged);
  while (g_hash_table_iter_next (&iter, &k, NULL))
    g_ptr_array_add (out, g_strdup ((const gchar *) k));
  g_ptr_array_add (out, NULL);

  g_hash_table_unref (merged);
  return (gchar **) g_ptr_array_free (out, FALSE);
}

void
_gum_quick_vm_apply_env_overrides (GumQuickVm * self,
                                   GSubprocessLauncher * launcher)
{
  GHashTableIter iter;
  gpointer k, v;

  if (self == NULL || launcher == NULL)
    return;

  g_mutex_lock (&self->process_mutex);
  if (self->env_overrides != NULL)
  {
    g_hash_table_iter_init (&iter, self->env_overrides);
    while (g_hash_table_iter_next (&iter, &k, &v))
    {
      if (v == NULL)
        g_subprocess_launcher_unsetenv (launcher, (const gchar *) k);
      else
        g_subprocess_launcher_setenv (launcher, (const gchar *) k,
            (const gchar *) v, TRUE);
    }
  }
  g_mutex_unlock (&self->process_mutex);
}

gboolean
_gum_quick_vm_invoke_subprocess_hook (GumQuickVm * self,
                                      GSubprocessLauncher * launcher,
                                      const gchar * const * argv,
                                      GError ** error)
{
  GumHandlerBox * box = NULL;
  gboolean ok = TRUE;

  if (self == NULL || launcher == NULL)
    return TRUE;

  g_mutex_lock (&self->handler_mutex);
  if (!g_atomic_int_get (&self->closing) && !g_atomic_int_get (&self->closed))
    box = gum_handler_box_ref (self->subprocess_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    ok = box->fn.subprocess (self, launcher, argv, box->data, error);
    gum_handler_box_unref (box);
    if (!ok && error != NULL && *error == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
          "Subprocess spawn denied by host policy");
    }
  }

  return ok;
}

void
gum_quick_vm_close (GumQuickVm * self)
{
  if (self == NULL)
    return;

  g_return_if_fail (GUM_IS_QUICK_VM (self));

  gum_quick_vm_ref (self);
  gum_quick_vm_close_internal (self);
  gum_quick_vm_unref (self);
}

GMainContext *
gum_quick_vm_get_main_context (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  return g_atomic_int_get (&self->closed) ? NULL : self->js_context;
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
  g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
}

typedef struct
{
  gboolean (* fn) (gpointer user_data);
  gpointer user_data;
} GumActivityHookSnapshot;

gboolean
gum_quick_vm_has_pending_activity (GumQuickVm * self)
{
  gboolean active = FALSE;
  GArray * hooks = NULL;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (g_atomic_int_get (&self->closed))
    return FALSE;

  g_rec_mutex_lock (&self->scope_mutex);
  if (self->ctx != NULL && g_atomic_int_get (&self->loaded) &&
      !g_atomic_int_get (&self->unloading))
  {
    GumQuickCore * core = &self->core;

    if (core->usage_count > 0 ||
        core->user_pin_count > 0 ||
        core->keepalive_count > 0 ||
        _gum_quick_resources_has_closing (&self->resource_registry) ||
        g_atomic_int_get (&self->pending_posts) > 0 ||
        (self->rt != NULL && JS_IsJobPending (self->rt)))
    {
      active = TRUE;
    }
  }
  g_rec_mutex_unlock (&self->scope_mutex);

  if (active)
    return TRUE;

  /* Snapshot external activity hooks under state_mutex, then invoke lock-free. */
  g_mutex_lock (&self->state_mutex);
  if (!g_atomic_int_get (&self->closing) && !g_atomic_int_get (&self->closed))
  {
    for (gint i = 0; i < GUM_QUICK_VM_SIGNAL_SLOTS; i++)
    {
      if (self->signal_pending_deliveries[i] > 0)
      {
        active = TRUE;
        break;
      }
    }
  }
  if (!active && !g_atomic_int_get (&self->closing) &&
      !g_atomic_int_get (&self->closed) && self->bindings->len > 0)
  {
    for (guint i = 0; i < self->bindings->len; i++)
    {
      GumQuickBindingEntry * b = g_ptr_array_index (self->bindings, i);
      if (!b->flushed && !b->disposed && b->def.has_pending_activity != NULL)
      {
        GumActivityHookSnapshot s = { b->def.has_pending_activity, b->user_data };
        if (hooks == NULL)
          hooks = g_array_sized_new (FALSE, FALSE,
              sizeof (GumActivityHookSnapshot), self->bindings->len);
        g_array_append_val (hooks, s);
      }
    }
    if (hooks != NULL)
      self->active_activity_queries++;
  }
  g_mutex_unlock (&self->state_mutex);

  if (hooks != NULL)
  {
    for (guint i = 0; i < hooks->len; i++)
    {
      GumActivityHookSnapshot * s = &g_array_index (hooks,
          GumActivityHookSnapshot, i);
      if (s->fn (s->user_data))
      {
        active = TRUE;
        break;
      }
    }
    g_array_unref (hooks);

    g_mutex_lock (&self->state_mutex);
    if (--self->active_activity_queries == 0)
      g_cond_broadcast (&self->activity_cond);
    g_mutex_unlock (&self->state_mutex);
  }

  return active;
}

gboolean
gum_quick_vm_has_signal_handler (GumQuickVm * self,
                                 gint signum,
                                 guint * out_dispatch_count)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);

  if (self->builtins == NULL ||
      !g_atomic_int_get (&self->loaded) ||
      g_atomic_int_get (&self->unloading) ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (out_dispatch_count != NULL)
      *out_dispatch_count = 0;
    return FALSE;
  }

  return _gum_quick_os_has_signal_handler (&self->builtins->os, signum,
      out_dispatch_count);
}

gboolean
gum_quick_vm_set_external_signal (GumQuickVm * self,
                                  gint signum,
                                  GumQuickUnhandledSignalHandler unhandled_handler,
                                  gpointer user_data,
                                  GDestroyNotify destroy)
{
  gint idx;
  GumHandlerBox * next = NULL;
  GumHandlerBox * prev = NULL;
  gboolean ok = FALSE;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);

  idx = _gum_quick_os_signal_slot_index (signum);
  if (idx < 0 ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    return FALSE;
  }

  if (unhandled_handler != NULL)
  {
    next = gum_handler_box_new (user_data, destroy);
    next->fn.signal = unhandled_handler;
  }
  else if (destroy != NULL)
  {
    destroy (user_data);
  }

  g_mutex_lock (&self->state_mutex);
  if (self->builtins != NULL &&
      !g_atomic_int_get (&self->closing) &&
      !g_atomic_int_get (&self->closed))
  {
    prev = self->signal_unhandled[idx];
    self->signal_unhandled[idx] = next;
    _gum_quick_os_set_external_signal (&self->builtins->os, signum,
        unhandled_handler != NULL);
    ok = TRUE;
  }
  else
  {
    prev = next;
  }
  g_mutex_unlock (&self->state_mutex);

  gum_handler_box_unref (prev);

  /* Detach or reattach internal GUnixSignalSource outside state_mutex. */
  if (ok)
  {
    if (_gum_quick_vm_is_on_js_thread (self))
    {
      if (_gum_quick_vm_is_live (self))
        _gum_quick_os_sync_signal_source (&self->builtins->os, signum);
    }
    else
    {
      _gum_quick_vm_post_job (self, gum_quick_vm_do_sync_signal_source,
          GINT_TO_POINTER (signum), NULL);
    }
  }

  return ok;
}

gboolean
gum_quick_vm_deliver_signal (GumQuickVm * self,
                             gint signum)
{
  gint idx;
  gboolean queued = FALSE;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);

  idx = _gum_quick_os_signal_slot_index (signum);
  if (idx < 0)
    return FALSE;

  g_mutex_lock (&self->state_mutex);
  if (self->builtins != NULL &&
      g_atomic_int_get (&self->loaded) &&
      !g_atomic_int_get (&self->unloading) &&
      !g_atomic_int_get (&self->closing) &&
      !g_atomic_int_get (&self->closed))
  {
    gboolean active = g_atomic_int_get (
        &self->builtins->os.signal_active_counts[idx]) > 0;
    if (active || self->signal_pending_deliveries[idx] > 0)
    {
      self->signal_pending_deliveries[idx]++;
      queued = TRUE;
    }
  }
  g_mutex_unlock (&self->state_mutex);

  if (queued)
    _gum_quick_vm_post_job (self, gum_quick_vm_do_deliver_signal,
        GINT_TO_POINTER (signum), NULL);

  return queued;
}

gboolean
gum_quick_vm_pump (GumQuickVm * self,
                   gboolean may_block)
{
  GMainContext * ctx = NULL;
  gboolean dispatched;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);

  g_mutex_lock (&self->state_mutex);
  if (!g_atomic_int_get (&self->closed) && self->js_context != NULL)
    ctx = g_main_context_ref (self->js_context);
  g_mutex_unlock (&self->state_mutex);

  if (ctx == NULL)
    return FALSE;

  g_atomic_pointer_set (&self->owner_thread, g_thread_self ());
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
  if (g_atomic_int_get (&self->closed) || self->js_context == NULL)
    return;

  gum_quick_vm_ref (self);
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
  gum_quick_vm_unref (self);
}

void
gum_quick_vm_quit (GumQuickVm * self)
{
  GMainContext * ctx = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  g_mutex_lock (&self->state_mutex);
  if (!g_atomic_int_get (&self->closed) && self->js_context != NULL)
    ctx = g_main_context_ref (self->js_context);
  g_atomic_int_set (&self->quit_requested, TRUE);
  g_mutex_unlock (&self->state_mutex);
  if (ctx != NULL)
  {
    g_main_context_wakeup (ctx);
    g_main_context_unref (ctx);
  }
}

gboolean
gum_quick_vm_interrupt_if_seq (GumQuickVm * self,
                               guint64 expected_seq)
{
  gboolean armed = FALSE;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (g_atomic_int_get (&self->unloading) ||
      g_atomic_int_get (&self->unloaded) ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
    return FALSE;

  g_mutex_lock (&self->exec_mutex);
  if (self->exec_active &&
      (expected_seq == 0 || self->exec_seq == expected_seq))
  {
    gint old_val, new_val;

    do
    {
      old_val = g_atomic_int_get (&self->interrupt_state);
      if ((old_val & GUM_INTERRUPT_EXECUTING) == 0 ||
          (old_val & GUM_INTERRUPT_STATE_MASK) != GUM_INTERRUPT_NONE)
        break;
      new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_ONCE;
      if (g_atomic_int_compare_and_exchange (&self->interrupt_state,
          old_val, new_val))
      {
        armed = TRUE;
        break;
      }
    }
    while (TRUE);
  }
  g_mutex_unlock (&self->exec_mutex);

  return armed;
}

void
gum_quick_vm_interrupt (GumQuickVm * self)
{
  (void) gum_quick_vm_interrupt_if_seq (self, 0);
}

void
gum_quick_vm_terminate (GumQuickVm * self)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return;

  gum_quick_vm_set_interrupt_forever (self);
  if (g_atomic_int_get (&self->loaded))
    _gum_quick_vm_post_job (self, gum_quick_vm_do_start_unload, NULL, NULL);
  gum_quick_vm_quit (self);
}

gboolean
gum_quick_vm_is_executing (GumQuickVm * self,
                           gint64 * out_enter_mono_us,
                           guint64 * out_exec_seq)
{
  gboolean active = FALSE;
  gint64 enter_us = 0;
  guint64 seq = 0;

  if (out_enter_mono_us != NULL)
    *out_enter_mono_us = 0;
  if (out_exec_seq != NULL)
    *out_exec_seq = 0;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (g_atomic_int_get (&self->unloading) ||
      g_atomic_int_get (&self->unloaded) ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
    return FALSE;

  g_mutex_lock (&self->exec_mutex);
  if (self->exec_active &&
      !g_atomic_int_get (&self->unloading) &&
      !g_atomic_int_get (&self->unloaded) &&
      !g_atomic_int_get (&self->closing) &&
      !g_atomic_int_get (&self->closed))
  {
    active = TRUE;
    enter_us = self->exec_enter_mono_us;
    seq = self->exec_seq;
  }
  g_mutex_unlock (&self->exec_mutex);

  if (active)
  {
    if (out_enter_mono_us != NULL)
      *out_enter_mono_us = enter_us;
    if (out_exec_seq != NULL)
      *out_exec_seq = seq;
  }
  return active;
}

void
gum_quick_vm_set_log_handler (GumQuickVm * self,
                            GumQuickLogHandler handler,
                            gpointer user_data,
                            GDestroyNotify destroy)
{
  GumHandlerBox * next = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (handler == NULL ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    if (handler == NULL && !g_atomic_int_get (&self->closing) &&
        !g_atomic_int_get (&self->closed))
      gum_quick_vm_replace_handler_box (self, &self->log_box, NULL);
    return;
  }

  next = gum_handler_box_new (user_data, destroy);
  next->fn.log = handler;
  gum_quick_vm_replace_handler_box (self, &self->log_box, next);
}

void
gum_quick_vm_set_error_handler (GumQuickVm * self,
                              GumQuickErrorHandler handler,
                              gpointer user_data,
                              GDestroyNotify destroy)
{
  GumHandlerBox * next = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (handler == NULL ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    if (handler == NULL && !g_atomic_int_get (&self->closing) &&
        !g_atomic_int_get (&self->closed))
      gum_quick_vm_replace_handler_box (self, &self->error_box, NULL);
    return;
  }

  next = gum_handler_box_new (user_data, destroy);
  next->fn.error = handler;
  gum_quick_vm_replace_handler_box (self, &self->error_box, next);
}

void
gum_quick_vm_set_exit_handler (GumQuickVm * self,
                               GumQuickExitHandler handler,
                               gpointer user_data,
                               GDestroyNotify destroy)
{
  GumHandlerBox * next = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (handler == NULL ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    if (handler == NULL && !g_atomic_int_get (&self->closing) &&
        !g_atomic_int_get (&self->closed))
      gum_quick_vm_replace_handler_box (self, &self->exit_box, NULL);
    return;
  }

  next = gum_handler_box_new (user_data, destroy);
  next->fn.exit = handler;
  gum_quick_vm_replace_handler_box (self, &self->exit_box, next);
}

void
gum_quick_vm_set_subprocess_hook (GumQuickVm * self,
                                  GumQuickSubprocessHook hook,
                                  gpointer user_data,
                                  GDestroyNotify destroy)
{
  GumHandlerBox * next = NULL;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (hook == NULL ||
      g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    if (destroy != NULL)
      destroy (user_data);
    if (hook == NULL && !g_atomic_int_get (&self->closing) &&
        !g_atomic_int_get (&self->closed))
      gum_quick_vm_replace_handler_box (self, &self->subprocess_box, NULL);
    return;
  }

  next = gum_handler_box_new (user_data, destroy);
  next->fn.subprocess = hook;
  gum_quick_vm_replace_handler_box (self, &self->subprocess_box, next);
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
  g_mutex_lock (&self->process_mutex);
  if (!g_atomic_int_get (&self->exit_requested))
    g_atomic_int_set (&self->exit_code, code);
  g_mutex_unlock (&self->process_mutex);
}

void
_gum_quick_vm_request_exit (GumQuickVm * self,
                          gint code)
{
  g_mutex_lock (&self->process_mutex);
  if (!g_atomic_int_get (&self->exit_requested))
  {
    g_atomic_int_set (&self->exit_code, code);
    g_atomic_int_set (&self->exit_requested, TRUE);
    g_atomic_int_set (&self->exit_notify_pending, TRUE);
  }
  g_mutex_unlock (&self->process_mutex);
  gum_quick_vm_set_interrupt_forever (self);
  gum_quick_vm_quit (self);
}

gboolean
_gum_quick_vm_take_pending_exit (GumQuickVm * self,
                                 gint * out_code)
{
  if (!g_atomic_int_compare_and_exchange (&self->exit_notify_pending,
      TRUE, FALSE))
    return FALSE;

  if (out_code != NULL)
  {
    g_mutex_lock (&self->process_mutex);
    *out_code = g_atomic_int_get (&self->exit_code);
    g_mutex_unlock (&self->process_mutex);
  }
  return TRUE;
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
  gint code;
  gboolean exited;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), 0);
  g_mutex_lock (&self->process_mutex);
  exited = g_atomic_int_get (&self->exit_requested);
  code = g_atomic_int_get (&self->exit_code);
  g_mutex_unlock (&self->process_mutex);
  if (out_has_exited != NULL)
    *out_has_exited = exited;
  return code;
}

/* ── Direct QuickJS Context & Scope Access ───────────────────────────────── */

JSContext *
gum_quick_vm_get_js_context (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  if (g_atomic_int_get (&self->unloading) ||
      g_atomic_int_get (&self->unloaded) ||
      g_atomic_int_get (&self->closed))
    return NULL;
  return self->ctx;
}

JSRuntime *
gum_quick_vm_get_js_runtime (GumQuickVm * self)
{
  g_return_val_if_fail (GUM_IS_QUICK_VM (self), NULL);
  if (g_atomic_int_get (&self->unloading) ||
      g_atomic_int_get (&self->unloaded) ||
      g_atomic_int_get (&self->closed))
    return NULL;
  return self->rt;
}

GumQuickScope *
gum_quick_scope_enter (GumQuickVm * vm)
{
  GumQuickScope * scope;

  g_return_val_if_fail (GUM_IS_QUICK_VM (vm), NULL);
  if (!_gum_quick_vm_is_on_js_thread (vm))
    return NULL;

  g_rec_mutex_lock (&vm->scope_mutex);
  if (!_gum_quick_vm_is_live (vm) || vm->ctx == NULL || vm->rt == NULL)
  {
    g_rec_mutex_unlock (&vm->scope_mutex);
    return NULL;
  }
  scope = g_new0 (GumQuickScope, 1);
  _gum_quick_scope_enter (scope, &vm->core);
  g_rec_mutex_unlock (&vm->scope_mutex);
  return scope;
}

JSContext *
gum_quick_scope_get_js_context (GumQuickScope * scope)
{
  return (scope != NULL && scope->core != NULL) ? scope->core->ctx : NULL;
}

void
gum_quick_scope_leave (GumQuickScope * scope)
{
  if (scope == NULL)
    return;

  _gum_quick_scope_leave (scope);
  g_free (scope);
}
