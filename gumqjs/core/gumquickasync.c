/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickasync.h"

#include "gumquickmacros.h"
#include "gumquickvariant.h"
#include "gumquickvm-priv.h"

typedef struct _GumPromiseSettleJob GumPromiseSettleJob;
typedef struct _GumQuickThreadJob GumQuickThreadJob;

struct _GumQuickSourceWatch
{
  GSource * source;
  GSource * cancel_source;
  GumQuickPromise * promise; /* owns 1 mem_ref */
};

struct _GumPromiseSettleJob
{
  GumQuickPromise * promise; /* owns 1 mem_ref on heap path */
  gboolean is_resolve;
  gboolean has_js_value;
  JSValue js_value;
  GumQuickPromiseBuildFunc build_fn;
  gpointer build_data;
  GVariant * value;
  GBytes * bytes;
  GError * error;
  gchar * error_message;
  JSAtom prop_atom;
  JSValue prop_val;
};

struct _GumQuickThreadJob
{
  GumQuickPromise * promise;        /* owns 1 user_ref */
  GumQuickResource * resource;      /* optional: owns 1 C ref */
  gpointer task_data;
  GDestroyNotify task_data_destroy; /* ALWAYS invoked on js_context thread */
  GumQuickAsyncWorkFunc work_fn;
  GumQuickAsyncFinishFunc finish_fn;
  GList queue_link;                 /* intrusive node (data=self) in res->serial_queue */
  GSource * cancel_source;          /* non-NULL only while queued in serial_queue */
  gboolean in_serial_queue;
};

static void gum_quick_promise_mem_unref (GumQuickPromise * self);
static void gum_quick_promise_source_watch_clear (GumQuickPromise * self,
    gboolean destroy_user_source);
static void gum_quick_promise_js_detach (GumQuickPromise * self,
    GumQuickCore * core);
static void gum_quick_promise_do_settle (GumQuickVm * vm, gpointer data);
static void gum_quick_promise_do_abandon (GumQuickVm * vm, gpointer data);
static void gum_quick_promise_abandon_job_free (gpointer data);
static void gum_quick_promise_settle_job_free (gpointer data);
static void gum_quick_promise_schedule_settle (GumQuickPromise * self,
    gboolean is_resolve, GVariant * value, GBytes * bytes,
    const GError * error, const gchar * error_message);

static void gum_quick_thread_job_submit (GumQuickThreadJob * job);
static void gum_quick_thread_job_destroy_data (GumQuickThreadJob * job);
static void gum_quick_resource_advance_serial_queue (GumQuickResource * res);

/* ── GumQuickCancelLink ──────────────────────────────────────────────────── */

static void
gum_quick_cancel_propagate (GCancellable * source,
                            gpointer user_data)
{
  (void) source;
  g_cancellable_cancel (G_CANCELLABLE (user_data));
}

void
_gum_quick_cancel_link_init (GumQuickCancelLink * link,
                             GCancellable * parent)
{
  /* Always allocate a per-Promise child GCancellable cascaded from @parent so
   * cancelling or abandoning one Promise (or calling g_cancellable_cancel() on
   * gum_quick_promise_get_cancellable()) can never poison core->cancellable or
   * resource->cancellable for sibling operations. */
  link->cancellable = g_cancellable_new ();
  link->owns_cancellable = TRUE;
  link->parent = NULL;
  link->user = NULL;
  link->parent_handler_id = 0;
  link->user_handler_id = 0;
  link->signal = JS_UNDEFINED;
  link->owns_signal = FALSE;

  if (parent != NULL)
  {
    link->parent = g_object_ref (parent);
    link->parent_handler_id = g_cancellable_connect (parent,
        G_CALLBACK (gum_quick_cancel_propagate),
        g_object_ref (link->cancellable), g_object_unref);
  }
}

void
_gum_quick_cancel_link_attach_async (GumQuickCancelLink * link,
                                     GumQuickCore * core,
                                     GumQuickAsyncCancel * cancel)
{
  GCancellable * target;

  if (cancel == NULL)
    return;

  if (cancel->user_cancellable == NULL)
  {
    _gum_quick_cancel_options_clear (core->ctx, core, cancel);
    return;
  }

  if (link->owns_cancellable)
  {
    target = link->cancellable;
  }
  else
  {
    GCancellable * parent = link->cancellable;
    target = g_cancellable_new ();
    link->parent = parent;
    link->cancellable = target;
    link->owns_cancellable = TRUE;
    link->parent_handler_id = g_cancellable_connect (parent,
        G_CALLBACK (gum_quick_cancel_propagate), g_object_ref (target),
        g_object_unref);
  }

  link->user = g_steal_pointer (&cancel->user_cancellable);
  link->signal = cancel->signal;
  cancel->signal = JS_UNDEFINED;
  link->owns_signal = cancel->owns_signal;
  cancel->owns_signal = FALSE;
  link->user_handler_id = g_cancellable_connect (link->user,
      G_CALLBACK (gum_quick_cancel_propagate), g_object_ref (target),
      g_object_unref);
}

JSValue
_gum_quick_cancel_link_resolve_error (GumQuickCancelLink * link,
                                      JSContext * ctx,
                                      GumQuickCore * core,
                                      JSValue orig_err)
{
  JSValue reason = JS_UNDEFINED;

  if (_gum_quick_signal_get_abort_reason (ctx, core, link->signal, &reason))
  {
    JS_FreeValue (ctx, orig_err);
    return reason;
  }

  return orig_err;
}

void
_gum_quick_cancel_link_clear (GumQuickCancelLink * link,
                              JSContext * ctx,
                              GumQuickCore * core)
{
  if (link->parent_handler_id != 0)
  {
    g_cancellable_disconnect (link->parent, link->parent_handler_id);
    link->parent_handler_id = 0;
  }
  if (link->user_handler_id != 0)
  {
    g_cancellable_disconnect (link->user, link->user_handler_id);
    link->user_handler_id = 0;
  }
  if (!JS_IsUndefined (link->signal))
  {
    if (link->owns_signal && ctx != NULL && core != NULL)
      _gum_quick_signal_dispose (ctx, core, link->signal);
    JS_FreeValue (ctx, link->signal);
    link->signal = JS_UNDEFINED;
  }
  link->owns_signal = FALSE;
  link->owns_cancellable = FALSE;
  g_clear_object (&link->parent);
  g_clear_object (&link->user);
  g_clear_object (&link->cancellable);
}

/* ── VM-wide Active Promises Lifecycle ───────────────────────────────────── */

void
_gum_quick_promises_init (GumQuickCore * core)
{
  g_queue_init (&core->active_promises);
}

void
_gum_quick_promises_flush (GumQuickCore * core)
{
  guint total = core->active_promises.length;
  GumQuickPromise * stack_refs[16];
  GumQuickPromise ** refs = stack_refs;
  guint n = 0;

  if (total == 0)
    return;

  if (total > G_N_ELEMENTS (stack_refs))
    refs = g_new (GumQuickPromise *, total);

  for (GList * cur = core->active_promises.head; cur != NULL; cur = cur->next)
  {
    GumQuickPromise * p = cur->data;
    g_atomic_int_inc (&p->mem_refs);
    refs[n++] = p;
  }

  for (guint i = 0; i < n; i++)
  {
    GumQuickPromise * p = refs[i];
    gboolean had_source_watch = FALSE;
    gboolean drain;

    if (p->js_detached)
    {
      gum_quick_promise_mem_unref (p);
      continue;
    }

    had_source_watch = (p->source_watch != NULL);
    drain = ((p->flags & GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH) != 0) &&
        !had_source_watch;

    if (!drain)
    {
      /* Claim DETACHED BEFORE destroying source_watch so source's destroy notify
       * (gum_quick_promise_unref) sees state != PENDING and never fires ABANDONED. */
      g_atomic_int_compare_and_exchange (&p->state,
          GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED);
    }

    if (had_source_watch)
      gum_quick_promise_source_watch_clear (p, TRUE);

    if (p->cancel.cancellable != NULL)
      g_cancellable_cancel (p->cancel.cancellable);

    if (!drain)
    {
      /* Never free user_data here while user_refs > 0 for non-source promises
       * (mem_unref frees user_data once worker releases p). */
      if (had_source_watch && p->user_data_destroy != NULL)
      {
        GDestroyNotify destroy = p->user_data_destroy;
        gpointer data = p->user_data;
        p->user_data_destroy = NULL;
        p->user_data = NULL;
        destroy (data);
      }
      gum_quick_promise_js_detach (p, core);
    }

    gum_quick_promise_mem_unref (p);
  }

  if (refs != stack_refs)
    g_free (refs);
}

void
_gum_quick_promises_dispose (GumQuickCore * core)
{
  while (core->active_promises.head != NULL)
  {
    GumQuickPromise * p = core->active_promises.head->data;
    g_atomic_int_compare_and_exchange (&p->state,
        GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED);
    gum_quick_promise_source_watch_clear (p, TRUE);
    gum_quick_promise_js_detach (p, core);
  }
}

/* ── Unified GumQuickPromise Implementation ──────────────────────────────── */

static void
gum_quick_promise_mem_unref (GumQuickPromise * self)
{
  if (!g_atomic_int_dec_and_test (&self->mem_refs))
    return;

  if (self->user_data_destroy != NULL)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer data = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (data);
  }

  g_clear_pointer (&self->resource, gum_quick_resource_unref);
  g_weak_ref_clear (&self->vm_ref);
  g_slice_free (GumQuickPromise, self);
}

static void
gum_quick_promise_source_watch_clear (GumQuickPromise * self,
                                      gboolean destroy_user_source)
{
  GumQuickSourceWatch * watch = g_steal_pointer (&self->source_watch);

  if (watch == NULL)
    return;

  if (watch->cancel_source != NULL)
  {
    g_source_destroy (watch->cancel_source);
    g_source_unref (watch->cancel_source);
    watch->cancel_source = NULL;
  }

  if (watch->source != NULL)
  {
    if (destroy_user_source)
      g_source_destroy (watch->source);
    g_source_unref (watch->source);
    watch->source = NULL;
  }

  gum_quick_promise_mem_unref (watch->promise);
  g_slice_free (GumQuickSourceWatch, watch);
}

static void
gum_quick_promise_js_detach (GumQuickPromise * self,
                             GumQuickCore * core)
{
  JSContext * ctx;
  GumQuickResource * resource;

  if (self->js_detached)
    return;

  self->js_detached = TRUE;
  ctx = (core != NULL) ? core->ctx : NULL;

  if (core != NULL)
    g_queue_unlink (&core->active_promises, &self->link);

  _gum_quick_cancel_link_clear (&self->cancel, ctx, core);

  if (ctx != NULL)
  {
    if (!JS_IsUndefined (self->resolve_fn))
    {
      JS_FreeValue (ctx, self->resolve_fn);
      self->resolve_fn = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (self->reject_fn))
    {
      JS_FreeValue (ctx, self->reject_fn);
      self->reject_fn = JS_UNDEFINED;
    }
  }

  resource = self->resource;
  if (resource != NULL)
    _gum_quick_resource_release_pending (resource);

  if (self->holds_core_pin)
  {
    self->holds_core_pin = FALSE;
    if (core != NULL)
      _gum_quick_core_unpin (core);
  }

  self->core = NULL;
  /* Drop active_promises queue's mem_ref. */
  gum_quick_promise_mem_unref (self);
}

static JSValue
gum_quick_normalize_js_error (JSContext * ctx,
                              JSValue err)
{
  if (JS_IsException (err))
  {
    err = JS_GetException (ctx);
    if (JS_IsUninitialized (err))
      err = JS_UNDEFINED;
  }
  return err;
}

GumQuickPromise *
_gum_quick_promise_new (GumQuickCore * core,
                        GumQuickResource * resource,
                        GumQuickAsyncCancel * cancel,
                        guint32 flags,
                        JSValue * out_promise)
{
  JSContext * ctx = core->ctx;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue js_promise;
  GCancellable * parent_cancellable;
  GumQuickPromise * self;

  if (resource != NULL)
  {
    if (!gum_quick_resource_is_open (resource))
    {
      if (cancel != NULL)
        _gum_quick_cancel_options_clear (ctx, core, cancel);
      _gum_quick_throw_literal (ctx, "resource is closed");
      return NULL;
    }
    /* Binding a resource always requires draining on flush so the native
     * handle cannot be closed/destroyed while in-flight work touches it. */
    flags |= GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH;
    parent_cancellable = gum_quick_resource_get_cancellable (resource);
  }
  else
  {
    if (core->flushing)
    {
      if (cancel != NULL)
        _gum_quick_cancel_options_clear (ctx, core, cancel);
      _gum_quick_throw_literal (ctx, "VM is unloading");
      return NULL;
    }
    /* _gum_quick_promises_flush() cancels active_promises directly. */
    parent_cancellable = NULL;
  }

  js_promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (js_promise))
  {
    if (cancel != NULL)
      _gum_quick_cancel_options_clear (ctx, core, cancel);
    return NULL;
  }

  self = g_slice_new0 (GumQuickPromise);
  self->user_refs = 1;
  self->mem_refs = 2; /* 1 for user_refs token + 1 for core->active_promises */
  self->state = GUM_PROMISE_PENDING;
  self->flags = (guint16) flags;
  self->js_detached = FALSE;
  self->holds_core_pin = TRUE;

  g_weak_ref_init (&self->vm_ref, core->vm);
  self->core = core;
  self->link.data = self;

  self->resolve_fn = funcs[0];
  self->reject_fn = funcs[1];

  _gum_quick_cancel_link_init (&self->cancel, parent_cancellable);
  if (cancel != NULL)
    _gum_quick_cancel_link_attach_async (&self->cancel, core, cancel);

  if (resource != NULL)
  {
    self->resource = gum_quick_resource_ref (resource);
    _gum_quick_resource_retain_pending (resource);
  }

  g_queue_push_tail_link (&core->active_promises, &self->link);
  _gum_quick_core_pin (core);

  *out_promise = js_promise;
  return self;
}

JSValue
gum_quick_call_new_promise (GumQuickCall * call,
                            GumQuickPromise ** out_promise)
{
  GumQuickVm * vm;
  JSValue js_promise;
  GumQuickPromise * p;

  if (out_promise != NULL)
    *out_promise = NULL;

  g_return_val_if_fail (call != NULL && call->vm != NULL && out_promise != NULL,
      JS_EXCEPTION);

  vm = call->vm;
  if (!_gum_quick_vm_is_live (vm))
    return _gum_quick_throw_literal (call->ctx, "VM is unloading");

  p = _gum_quick_promise_new (&vm->core, NULL, NULL,
      GUM_QUICK_PROMISE_FLAG_NONE, &js_promise);
  if (p == NULL)
    return JS_EXCEPTION;

  *out_promise = p;
  return js_promise;
}

JSValue
gum_quick_call_new_cancellable_promise (GumQuickCall * call,
                                        JSValueConst options,
                                        GumQuickPromise ** out_promise,
                                        GCancellable ** out_cancellable)
{
  JSValue js_promise;
  GumQuickPromise * p = NULL;

  if (out_promise != NULL)
    *out_promise = NULL;
  if (out_cancellable != NULL)
    *out_cancellable = NULL;

  js_promise = gum_quick_call_new_promise_full (call, NULL, options,
      GUM_QUICK_PROMISE_FLAG_NONE, &p);
  if (p != NULL)
  {
    *out_promise = p;
    if (out_cancellable != NULL)
      *out_cancellable = g_object_ref (p->cancel.cancellable);
  }

  return js_promise;
}

JSValue
gum_quick_call_new_promise_full (GumQuickCall * call,
                                 GumQuickResource * resource,
                                 JSValueConst options,
                                 guint32 flags,
                                 GumQuickPromise ** out_promise)
{
  GumQuickVm * vm;
  GumQuickCore * core;
  GumQuickAsyncCancel cancel = { JS_UNDEFINED, NULL, FALSE };
  JSValue js_promise;
  GumQuickPromise * p;

  if (out_promise != NULL)
    *out_promise = NULL;

  g_return_val_if_fail (call != NULL && call->vm != NULL && out_promise != NULL,
      JS_EXCEPTION);

  vm = call->vm;
  if (!_gum_quick_vm_is_live (vm))
  {
    _gum_quick_throw_literal (call->ctx, "VM is unloading");
    return _gum_quick_promise_reject_current_exception (call->ctx);
  }
  core = &vm->core;

  if (!JS_IsUndefined (options) && !JS_IsNull (options))
  {
    if (!_gum_quick_cancel_options_parse (call->ctx, options, core, &cancel))
      return _gum_quick_promise_reject_current_exception (call->ctx);
  }

  p = _gum_quick_promise_new (core, resource, &cancel, flags, &js_promise);
  if (p == NULL)
    return _gum_quick_promise_reject_current_exception (call->ctx);

  *out_promise = p;
  return js_promise;
}

JSValue
gum_quick_call_reject_exception (GumQuickCall * call)
{
  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);
  return _gum_quick_promise_reject_current_exception (call->ctx);
}

GumQuickPromise *
gum_quick_promise_ref (GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->user_refs);
  return self;
}

void
gum_quick_promise_unref (GumQuickPromise * self)
{
  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->user_refs))
    return;

  if (g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_ABANDONED))
  {
    GumQuickVm * vm = g_weak_ref_get (&self->vm_ref);
    if (vm != NULL && !g_atomic_int_get (&vm->closed) &&
        vm->js_context != NULL)
    {
      /* Transfer user_refs' mem_ref to the abandon cleanup path. */
      if (_gum_quick_vm_is_on_js_thread (vm))
      {
        _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_abandon,
            self);
        gum_quick_promise_mem_unref (self);
      }
      else
      {
        _gum_quick_vm_post_job (vm, gum_quick_promise_do_abandon, self,
            gum_quick_promise_abandon_job_free);
      }
      g_object_unref (vm);
      return;
    }
    g_clear_object (&vm);
  }

  gum_quick_promise_mem_unref (self);
}

GCancellable *
gum_quick_promise_get_cancellable (GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->cancel.cancellable;
}

GumQuickResource *
gum_quick_promise_get_resource (const GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->resource;
}

void
gum_quick_promise_set_user_data (GumQuickPromise * self,
                                 gpointer user_data,
                                 GDestroyNotify destroy)
{
  g_return_if_fail (self != NULL);
  g_assert (self->user_data_destroy == NULL);
  self->user_data = user_data;
  self->user_data_destroy = destroy;
}

gpointer
gum_quick_promise_get_user_data (const GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->user_data;
}

static gboolean
gum_quick_source_watch_on_cancel (GCancellable * cancellable,
                                  gpointer user_data)
{
  GumQuickSourceWatch * watch = user_data;
  GumQuickPromise * p = watch->promise;
  GError * error = NULL;

  (void) cancellable;
  /* Claim SETTLING via reject FIRST (do_settle destroys source_watch cleanly)
   * so g_source_destroy's user_ref unref never falsely triggers ABANDONED. */
  g_atomic_int_inc (&p->mem_refs);
  g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
      "operation cancelled");
  _gum_quick_promise_reject_take_error (p, &error);
  gum_quick_promise_source_watch_clear (p, TRUE);
  gum_quick_promise_mem_unref (p);
  return G_SOURCE_REMOVE;
}

void
gum_quick_promise_attach_source (GumQuickPromise * self,
                                 GSource * source)
{
  GumQuickSourceWatch * watch;
  GMainContext * js_ctx;

  g_return_if_fail (self != NULL && source != NULL);
  g_return_if_fail (self->source_watch == NULL);
  g_return_if_fail (self->core != NULL && self->core->js_context != NULL);

  js_ctx = self->core->js_context;

  watch = g_slice_new0 (GumQuickSourceWatch);
  watch->source = g_source_ref (source);
  g_atomic_int_inc (&self->mem_refs);
  watch->promise = self;
  self->source_watch = watch;

  watch->cancel_source = g_cancellable_source_new (self->cancel.cancellable);
  g_source_set_priority (watch->cancel_source, G_PRIORITY_HIGH);
  g_source_set_callback (watch->cancel_source,
      G_SOURCE_FUNC (gum_quick_source_watch_on_cancel), watch, NULL);

  g_source_attach (source, js_ctx);
  g_source_attach (watch->cancel_source, js_ctx);
}

static void
gum_quick_promise_abandon_job_free (gpointer data)
{
  gum_quick_promise_mem_unref (data);
}

static void
gum_quick_promise_do_abandon (GumQuickVm * vm,
                              gpointer data)
{
  GumQuickPromise * self = data;
  GumQuickCore * core = &vm->core;

  if (self->js_detached || g_atomic_int_get (&vm->unloaded) || vm->ctx == NULL)
    return;

  gum_quick_promise_source_watch_clear (self, TRUE);

  if (self->user_data_destroy != NULL)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer ud = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (ud);
  }

  {
    GumQuickScope scope;
    JSContext * ctx = core->ctx;

    _gum_quick_scope_enter (&scope, core);

    if (_gum_quick_vm_is_live (vm))
    {
      JSValue err = _gum_quick_error_new (ctx,
          "async host function abandoned Promise without resolving", core);
      err = gum_quick_normalize_js_error (ctx, err);
      err = _gum_quick_cancel_link_resolve_error (&self->cancel, ctx, core, err);
      err = gum_quick_normalize_js_error (ctx, err);
      _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
          &err);
      JS_FreeValue (ctx, err);
    }

  if (self->cancel.owns_cancellable && self->cancel.cancellable != NULL)
      g_cancellable_cancel (self->cancel.cancellable);

    gum_quick_promise_js_detach (self, core);
    _gum_quick_scope_leave (&scope);
  }
}

static void
gum_quick_promise_settle_job_free (gpointer data)
{
  GumPromiseSettleJob * job = data;
  g_clear_pointer (&job->value, g_variant_unref);
  g_clear_pointer (&job->bytes, g_bytes_unref);
  g_clear_error (&job->error);
  g_free (job->error_message);
  gum_quick_promise_mem_unref (job->promise);
  g_slice_free (GumPromiseSettleJob, job);
}

static void
gum_quick_promise_do_settle (GumQuickVm * vm,
                             gpointer data)
{
  GumPromiseSettleJob * job = data;
  GumQuickPromise * self = job->promise;
  GumQuickCore * core = &vm->core;
  GumQuickScope scope;
  JSContext * ctx;

  if (self->js_detached || g_atomic_int_get (&vm->unloaded) || vm->ctx == NULL)
  {
    if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
    {
      if (job->has_js_value || job->prop_atom != JS_ATOM_NULL)
      {
        _gum_quick_scope_enter (&scope, core);
        if (job->has_js_value)
          JS_FreeValue (vm->ctx, job->js_value);
        if (job->prop_atom != JS_ATOM_NULL)
          JS_FreeValue (vm->ctx, job->prop_val);
        _gum_quick_scope_leave (&scope);
      }
    }
    return;
  }

  /* Keep self alive across js_detach (which drops active_promises' mem_ref). */
  g_atomic_int_inc (&self->mem_refs);

  gum_quick_promise_source_watch_clear (self, TRUE);

  /* Only destroy user_data early if caller already dropped all user_refs;
   * otherwise defer to gum_quick_promise_mem_unref() so worker/sync callers
   * never hit UAF while holding a ref. */
  if (self->user_data_destroy != NULL &&
      g_atomic_int_get (&self->user_refs) == 0)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer ud = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (ud);
  }

  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (!self->js_detached && !core->flushing && _gum_quick_vm_is_live (vm))
  {
    if (job->is_resolve)
    {
      JSValue arg;

      if (job->build_fn != NULL)
        arg = job->build_fn (ctx, core, job->build_data);
      else if (job->has_js_value)
        arg = job->js_value;
      else if (job->bytes != NULL)
        arg = gum_quick_bytes_to_js (ctx, job->bytes);
      else if (job->value != NULL)
        arg = gum_quick_variant_to_js (ctx, job->value);
      else
        arg = JS_UNDEFINED;

      if (JS_IsException (arg))
      {
        JSValue exc = JS_GetException (ctx);
        if (JS_IsUncatchableError (ctx, exc))
        {
          JS_FreeValue (ctx, exc);
        }
        else
        {
          if (JS_IsUninitialized (exc))
            exc = JS_UNDEFINED;
          _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
              &exc);
          JS_FreeValue (ctx, exc);
        }
      }
      else
      {
        _gum_quick_scope_call_void (&scope, self->resolve_fn, JS_UNDEFINED, 1,
            &arg);
        JS_FreeValue (ctx, arg);
      }
    }
    else
    {
      JSValue err;
      gboolean is_cancel_err = FALSE;
      gboolean from_abort_signal = FALSE;

      if (job->has_js_value)
      {
        err = job->js_value;
        is_cancel_err = (self->cancel.user != NULL &&
            g_cancellable_is_cancelled (self->cancel.user));
      }
      else if (job->error != NULL)
      {
        GError * err_copy = g_error_copy (job->error);
        is_cancel_err = g_error_matches (job->error, G_IO_ERROR,
            G_IO_ERROR_CANCELLED);
        err = _gum_quick_error_new_take_error (ctx, &err_copy, core);
      }
      else
      {
        err = _gum_quick_error_new (ctx,
            job->error_message != NULL ? job->error_message : "operation failed",
            core);
        is_cancel_err = (self->cancel.user != NULL &&
            g_cancellable_is_cancelled (self->cancel.user));
      }

      if (JS_IsException (err))
      {
        JSValue exc = JS_GetException (ctx);
        if (JS_IsUncatchableError (ctx, exc))
        {
          JS_FreeValue (ctx, exc);
          if (job->prop_atom != JS_ATOM_NULL)
            JS_FreeValue (ctx, job->prop_val);
          gum_quick_promise_js_detach (self, core);
          _gum_quick_scope_leave (&scope);
          gum_quick_promise_mem_unref (self);
          return;
        }
        err = JS_IsUninitialized (exc) ? JS_UNDEFINED : exc;
      }

      if (is_cancel_err && !JS_IsUndefined (self->cancel.signal))
      {
        JSValue reason = JS_UNDEFINED;
        if (_gum_quick_signal_get_abort_reason (ctx, core, self->cancel.signal,
            &reason))
        {
          JS_FreeValue (ctx, err);
          err = reason;
          from_abort_signal = TRUE;
        }
        else if (JS_HasException (ctx))
        {
          JSValue exc = JS_GetException (ctx);
          if (JS_IsUncatchableError (ctx, exc))
          {
            JS_FreeValue (ctx, exc);
            JS_FreeValue (ctx, err);
            if (job->prop_atom != JS_ATOM_NULL)
              JS_FreeValue (ctx, job->prop_val);
            gum_quick_promise_js_detach (self, core);
            _gum_quick_scope_leave (&scope);
            gum_quick_promise_mem_unref (self);
            return;
          }
          JS_FreeValue (ctx, exc);
        }
      }

      if (job->prop_atom != JS_ATOM_NULL)
      {
        if (JS_IsObject (err))
        {
          /* Never mutate a shared AbortSignal.reason in-place: derive a child
           * object preserving instanceof Error, name, code, message & stack. */
          if (from_abort_signal)
          {
            JSValue derived = JS_NewObjectProto (ctx, err);
            if (!JS_IsException (derived))
            {
              JS_FreeValue (ctx, err);
              err = derived;
            }
            else
            {
              JS_FreeValue (ctx, JS_GetException (ctx));
            }
          }
          if (JS_DefinePropertyValue (ctx, err, job->prop_atom, job->prop_val,
              JS_PROP_C_W_E) < 0 && JS_HasException (ctx))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
        }
        else
        {
          JS_FreeValue (ctx, job->prop_val);
        }
      }

      _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
          &err);
      JS_FreeValue (ctx, err);
    }

    /* Tear down cancel link, resource pending count, and active_promises link
     * BEFORE leaving scope so await continuations see settled resource state. */
    gum_quick_promise_js_detach (self, core);
  }
  else
  {
    if (job->has_js_value)
      JS_FreeValue (ctx, job->js_value);
    if (job->prop_atom != JS_ATOM_NULL)
      JS_FreeValue (ctx, job->prop_val);
    if (!self->js_detached)
      gum_quick_promise_js_detach (self, core);
  }

  _gum_quick_scope_leave (&scope);
  gum_quick_promise_mem_unref (self);
}

static void
gum_quick_promise_schedule_settle (GumQuickPromise * self,
                                   gboolean is_resolve,
                                   GVariant * value,
                                   GBytes * bytes,
                                   const GError * error,
                                   const gchar * error_message)
{
  GumQuickVm * vm;

  /* Always consume floating GVariant even on NULL / already-settled early return. */
  if (value != NULL)
    g_variant_ref_sink (value);

  if (self == NULL)
  {
    g_clear_pointer (&value, g_variant_unref);
    return;
  }

  if (!g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_SETTLING))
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

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    /* Copy error_message / error BEFORE do_settle destroys user_data! */
    GError * err_copy = (error != NULL) ? g_error_copy (error) : NULL;
    gchar * msg_copy = (error == NULL && error_message != NULL)
        ? g_strdup (error_message) : NULL;
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = is_resolve,
      .has_js_value = FALSE,
      .js_value = JS_UNDEFINED,
      .value = value,
      .bytes = bytes,
      .error = err_copy,
      .error_message = msg_copy,
      .prop_atom = JS_ATOM_NULL,
      .prop_val = JS_UNDEFINED,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_settle,
        &stack_job);
    g_clear_error (&err_copy);
    g_free (msg_copy);
    g_clear_pointer (&value, g_variant_unref);
  }
  else
  {
    GumPromiseSettleJob * job = g_slice_new0 (GumPromiseSettleJob);
    g_atomic_int_inc (&self->mem_refs);
    job->promise = self;
    job->is_resolve = is_resolve;
    job->js_value = JS_UNDEFINED;
    job->value = value;
    job->bytes = (bytes != NULL) ? g_bytes_ref (bytes) : NULL;
    job->error = (error != NULL) ? g_error_copy (error) : NULL;
    job->error_message = (error == NULL) ? g_strdup (error_message) : NULL;
    job->prop_atom = JS_ATOM_NULL;
    job->prop_val = JS_UNDEFINED;
    _gum_quick_vm_post_job (vm, gum_quick_promise_do_settle, job,
        gum_quick_promise_settle_job_free);
  }

  g_object_unref (vm);
}

void
gum_quick_promise_resolve (GumQuickPromise * self,
                           GVariant * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, value, NULL, NULL, NULL);
}

void
gum_quick_promise_resolve_bytes (GumQuickPromise * self,
                                 GBytes * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, NULL, value, NULL, NULL);
}

static void
gum_quick_promise_settle_js_sync (GumQuickPromise * self,
                                  gboolean is_resolve,
                                  JSValue value,
                                  GError ** error,
                                  JSAtom prop_atom,
                                  JSValue prop_val)
{
  GumQuickVm * vm;

  if (self == NULL)
  {
    if (error != NULL)
      g_clear_error (error);
    return;
  }

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL)
  {
    if (error != NULL)
      g_clear_error (error);
    return;
  }

  if (!_gum_quick_vm_is_on_js_thread (vm))
  {
    g_object_unref (vm);
    if (error != NULL)
      g_clear_error (error);
    g_critical ("gum_quick_promise_*_js() must be called on the VM JS thread");
    return;
  }

  if (!g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_SETTLING))
  {
    if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
    {
      GumQuickScope scope;
      _gum_quick_scope_enter (&scope, &vm->core);
      if (error == NULL)
        JS_FreeValue (vm->ctx, value);
      if (prop_atom != JS_ATOM_NULL)
        JS_FreeValue (vm->ctx, prop_val);
      _gum_quick_scope_leave (&scope);
    }
    if (error != NULL)
      g_clear_error (error);
    g_object_unref (vm);
    return;
  }

  if (!g_atomic_int_get (&vm->closed) && vm->js_context != NULL)
  {
    GError * taken_err = (error != NULL) ? g_steal_pointer (error) : NULL;
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = is_resolve,
      .has_js_value = (taken_err == NULL),
      .js_value = value,
      .value = NULL,
      .bytes = NULL,
      .error = taken_err,
      .error_message = NULL,
      .prop_atom = prop_atom,
      .prop_val = prop_val,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_settle,
        &stack_job);
    g_clear_error (&taken_err);
  }
  else
  {
    if (error != NULL)
      g_clear_error (error);
  }

  g_object_unref (vm);
}

void
_gum_quick_promise_complete_in_scope (GumQuickPromise * self,
                                      GumQuickPromiseBuildFunc build_fn,
                                      gpointer build_data)
{
  GumQuickVm * vm;

  if (self == NULL || build_fn == NULL)
    return;

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL)
    return;

  if (!_gum_quick_vm_is_on_js_thread (vm))
  {
    g_object_unref (vm);
    g_critical ("_gum_quick_promise_complete_in_scope() must be called on the VM JS thread");
    return;
  }

  if (g_atomic_int_get (&vm->closed) || vm->js_context == NULL)
  {
    g_object_unref (vm);
    return;
  }

  if (!g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_SETTLING))
  {
    g_object_unref (vm);
    return;
  }

  {
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = TRUE,
      .has_js_value = FALSE,
      .js_value = JS_UNDEFINED,
      .build_fn = build_fn,
      .build_data = build_data,
      .value = NULL,
      .bytes = NULL,
      .error = NULL,
      .error_message = NULL,
      .prop_atom = JS_ATOM_NULL,
      .prop_val = JS_UNDEFINED,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_settle,
        &stack_job);
  }

  g_object_unref (vm);
}

void
gum_quick_promise_resolve_js (GumQuickPromise * self,
                              JSValue value)
{
  gum_quick_promise_settle_js_sync (self, TRUE, value, NULL, JS_ATOM_NULL,
      JS_UNDEFINED);
}

void
gum_quick_promise_reject (GumQuickPromise * self,
                          const GError * error)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL, error,
      (error == NULL) ? "operation failed" : NULL);
}

void
gum_quick_promise_reject_literal (GumQuickPromise * self,
                                  const gchar * message)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL, NULL, message);
}

void
gum_quick_promise_reject_js (GumQuickPromise * self,
                             JSValue error)
{
  gum_quick_promise_settle_js_sync (self, FALSE, error, NULL, JS_ATOM_NULL,
      JS_UNDEFINED);
}

void
_gum_quick_promise_reject_take_error (GumQuickPromise * self,
                                      GError ** error)
{
  gum_quick_promise_settle_js_sync (self, FALSE, JS_UNDEFINED, error,
      JS_ATOM_NULL, JS_UNDEFINED);
}

void
_gum_quick_promise_reject_error_with_prop (GumQuickPromise * self,
                                           GError ** error,
                                           JSAtom prop_atom,
                                           JSValue prop_val)
{
  gum_quick_promise_settle_js_sync (self, FALSE, JS_UNDEFINED, error,
      prop_atom, prop_val);
}

/* ── GLib GTask Thread-Pool Runner + Resource FLAG_SERIALIZED Queue ──────── */

static void
gum_quick_thread_job_destroy_data (GumQuickThreadJob * job)
{
  if (job->task_data_destroy != NULL)
  {
    GDestroyNotify destroy = job->task_data_destroy;
    gpointer data = job->task_data;
    job->task_data_destroy = NULL;
    job->task_data = NULL;
    destroy (data);
  }
}

static void
gum_quick_thread_job_clear_cancel_source (GumQuickThreadJob * job)
{
  if (job->cancel_source != NULL)
  {
    g_source_destroy (job->cancel_source);
    g_source_unref (job->cancel_source);
    job->cancel_source = NULL;
  }
}

static void
gum_quick_thread_job_cancel_queued (GumQuickThreadJob * job)
{
  GError * err = NULL;

  gum_quick_thread_job_clear_cancel_source (job);

  if (job->in_serial_queue && job->resource != NULL &&
      job->resource->serial_queue != NULL)
  {
    g_queue_unlink (job->resource->serial_queue, &job->queue_link);
    job->in_serial_queue = FALSE;
  }

  gum_quick_thread_job_destroy_data (job);

  g_set_error_literal (&err, G_IO_ERROR, G_IO_ERROR_CANCELLED,
      "operation cancelled");
  _gum_quick_promise_reject_take_error (job->promise, &err);
  gum_quick_promise_unref (job->promise);
  g_clear_pointer (&job->resource, gum_quick_resource_unref);
  g_slice_free (GumQuickThreadJob, job);
}

static gboolean
gum_quick_thread_job_on_queued_cancel (GCancellable * cancellable,
                                       gpointer user_data)
{
  GumQuickThreadJob * job = user_data;
  GumQuickVm * vm = g_weak_ref_get (&job->promise->vm_ref);
  (void) cancellable;
  if (vm != NULL)
    g_rec_mutex_lock (&vm->scope_mutex);
  gum_quick_thread_job_cancel_queued (job);
  if (vm != NULL)
  {
    g_rec_mutex_unlock (&vm->scope_mutex);
    g_object_unref (vm);
  }
  return G_SOURCE_REMOVE;
}

void
_gum_quick_resource_cancel_serial_queue (GumQuickResource * self)
{
  if (self == NULL || self->serial_queue == NULL)
    return;

  while (self->serial_queue->head != NULL)
  {
    GumQuickThreadJob * job = self->serial_queue->head->data;
    gum_quick_thread_job_cancel_queued (job);
  }
}

static void
gum_quick_resource_advance_serial_queue (GumQuickResource * res)
{
  if (res == NULL)
    return;

  while (res->serial_queue != NULL && res->serial_queue->head != NULL)
  {
    GumQuickThreadJob * next = res->serial_queue->head->data;

    if (!gum_quick_resource_is_open (res) ||
        g_cancellable_is_cancelled (
            gum_quick_promise_get_cancellable (next->promise)))
    {
      gum_quick_thread_job_cancel_queued (next);
      continue;
    }

    g_queue_unlink (res->serial_queue, &next->queue_link);
    next->in_serial_queue = FALSE;
    gum_quick_thread_job_submit (next);
    return;
  }

  res->priv_flags &= ~GUM_RES_PRIV_SERIAL_BUSY;
}

static void
gum_quick_thread_job_worker (GTask * gtask,
                             gpointer source_object,
                             gpointer task_data,
                             GCancellable * cancellable)
{
  GumQuickThreadJob * job = task_data;
  GError * error = NULL;
  gpointer handle;
  gboolean ok;

  (void) source_object;

  if (g_cancellable_set_error_if_cancelled (cancellable, &error))
  {
    g_task_return_error (gtask, error);
    return;
  }

  handle = (job->resource != NULL) ? job->resource->handle : NULL;
  ok = job->work_fn (handle, job->task_data, cancellable, &error);
  if (!ok)
  {
    if (error == NULL)
    {
      g_set_error_literal (&error, GUM_ERROR, GUM_ERROR_FAILED,
          "async work failed");
    }
    g_task_return_error (gtask, error);
    return;
  }

  g_task_return_boolean (gtask, TRUE);
}

static void
gum_quick_thread_job_on_ready (GObject * source_object,
                               GAsyncResult * result,
                               gpointer user_data)
{
  GumQuickThreadJob * job = user_data;
  GumQuickResource * res = job->resource;
  gboolean serialized = (res != NULL &&
      (res->flags & GUM_QUICK_RESOURCE_FLAG_SERIALIZED) != 0);
  GError * error = NULL;
  gboolean ok;
  GumQuickVm * vm;

  (void) source_object;

  ok = g_task_propagate_boolean (G_TASK (result), &error);
  vm = g_weak_ref_get (&job->promise->vm_ref);

  if (vm != NULL && !g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);

    if (ok && !core->flushing && _gum_quick_vm_is_live (vm) &&
        !job->promise->js_detached)
    {
      if (job->finish_fn != NULL)
      {
        JSValue val;
        JSValue exc = JS_UNDEFINED;
        gboolean threw_exc = FALSE;

        val = job->finish_fn (core->ctx,
            (res != NULL) ? res->handle : NULL, job->task_data, &error);
        if (error != NULL)
        {
          if (!JS_IsException (val))
            JS_FreeValue (core->ctx, val);
          else
            JS_FreeValue (core->ctx, JS_GetException (core->ctx));
        }
        else if (JS_IsException (val))
        {
          JSValue raw_exc = JS_GetException (core->ctx);
          if (JS_IsUncatchableError (core->ctx, raw_exc))
          {
            JS_FreeValue (core->ctx, raw_exc);
            gum_quick_thread_job_destroy_data (job);
            if (g_atomic_int_compare_and_exchange (&job->promise->state,
                    GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED))
            {
              gum_quick_promise_source_watch_clear (job->promise, TRUE);
              gum_quick_promise_js_detach (job->promise, core);
            }
            gum_quick_promise_unref (job->promise);
            _gum_quick_scope_leave (&scope);
            goto after_scope;
          }
          exc = JS_IsUninitialized (raw_exc) ? JS_UNDEFINED : raw_exc;
          threw_exc = TRUE;
        }

        /* Always destroy task_data on JS thread before settling & running microtasks. */
        gum_quick_thread_job_destroy_data (job);

        if (error != NULL)
          _gum_quick_promise_reject_take_error (job->promise, &error);
        else if (threw_exc)
          gum_quick_promise_reject_js (job->promise, exc);
        else
          gum_quick_promise_resolve_js (job->promise, val);
      }
      else
      {
        gum_quick_thread_job_destroy_data (job);
        gum_quick_promise_resolve_js (job->promise, JS_UNDEFINED);
      }
    }
    else
    {
      gum_quick_thread_job_destroy_data (job);
      if (error == NULL)
      {
        g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "VM is unloading");
      }
      _gum_quick_promise_reject_take_error (job->promise, &error);
    }

    gum_quick_promise_unref (job->promise);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    gum_quick_thread_job_destroy_data (job);
    g_clear_error (&error);
    gum_quick_promise_unref (job->promise);
  }

after_scope:
  /* Advance serial queue strictly AFTER settle & _gum_quick_scope_leave() so
   * await continuations preserve FIFO order and close() can cancel queued items. */
  if (serialized)
  {
    if (vm != NULL)
      g_rec_mutex_lock (&vm->scope_mutex);
    gum_quick_resource_advance_serial_queue (res);
    if (vm != NULL)
      g_rec_mutex_unlock (&vm->scope_mutex);
  }

  g_clear_pointer (&job->resource, gum_quick_resource_unref);
  g_clear_object (&vm);
  g_slice_free (GumQuickThreadJob, job);
}

static void
gum_quick_thread_job_submit (GumQuickThreadJob * job)
{
  GumQuickVm * vm;
  GMainContext * js_ctx;
  gboolean pushed = FALSE;
  GTask * gtask;

  gum_quick_thread_job_clear_cancel_source (job);

  vm = g_weak_ref_get (&job->promise->vm_ref);
  g_assert (vm != NULL && vm->js_context != NULL);
  js_ctx = vm->js_context;

  if (g_main_context_get_thread_default () != js_ctx)
  {
    g_main_context_push_thread_default (js_ctx);
    pushed = TRUE;
  }

  gtask = g_task_new (NULL, gum_quick_promise_get_cancellable (job->promise),
      gum_quick_thread_job_on_ready, job);
  /* Do not overwrite committed work_fn results if cancel arrives at the tail. */
  g_task_set_check_cancellable (gtask, FALSE);
  /* task_data is always freed on js_context in on_ready, never on worker thread. */
  g_task_set_task_data (gtask, job, NULL);
  g_task_run_in_thread (gtask, gum_quick_thread_job_worker);
  g_object_unref (gtask);

  if (pushed)
    g_main_context_pop_thread_default (js_ctx);

  g_object_unref (vm);
}

JSValue
gum_quick_call_run_in_thread (GumQuickCall * call,
                              GumQuickResource * resource,
                              JSValueConst options,
                              gpointer task_data,
                              GDestroyNotify task_data_destroy,
                              GumQuickAsyncWorkFunc work_fn,
                              GumQuickAsyncFinishFunc finish_fn)
{
  GumQuickPromise * p = NULL;
  JSValue js_promise;
  GumQuickThreadJob * job;

  g_return_val_if_fail (call != NULL && call->vm != NULL && work_fn != NULL,
      JS_EXCEPTION);

  /* Always DRAIN_ON_FLUSH so .so code / AddonState / resource handle remain
   * valid until work_fn returns on the GTask thread. */
  js_promise = gum_quick_call_new_promise_full (call, resource, options,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &p);
  if (p == NULL)
  {
    if (task_data_destroy != NULL)
      task_data_destroy (task_data);
    return js_promise;
  }

  job = g_slice_new0 (GumQuickThreadJob);
  job->promise = p; /* takes ownership of the 1 user_ref */
  job->resource = (resource != NULL) ? gum_quick_resource_ref (resource) : NULL;
  job->task_data = task_data;
  job->task_data_destroy = task_data_destroy;
  job->work_fn = work_fn;
  job->finish_fn = finish_fn;
  job->queue_link.data = job;

  if (resource != NULL &&
      (resource->flags & GUM_QUICK_RESOURCE_FLAG_SERIALIZED) != 0)
  {
    if ((resource->priv_flags & GUM_RES_PRIV_SERIAL_BUSY) == 0)
    {
      resource->priv_flags |= GUM_RES_PRIV_SERIAL_BUSY;
      gum_quick_thread_job_submit (job);
    }
    else
    {
      if (resource->serial_queue == NULL)
        resource->serial_queue = g_queue_new ();
      g_queue_push_tail_link (resource->serial_queue, &job->queue_link);
      job->in_serial_queue = TRUE;

      job->cancel_source = g_cancellable_source_new (
          gum_quick_promise_get_cancellable (p));
      g_source_set_priority (job->cancel_source, G_PRIORITY_HIGH);
      g_source_set_callback (job->cancel_source,
          G_SOURCE_FUNC (gum_quick_thread_job_on_queued_cancel), job, NULL);
      g_source_attach (job->cancel_source, call->vm->js_context);
    }
  }
  else
  {
    gum_quick_thread_job_submit (job);
  }

  return js_promise;
}
