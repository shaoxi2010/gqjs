/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickresource.h"

#include "gumquickmacros.h"
#include "gumquickvm-priv.h"

typedef struct _GumQuickCloseWaiter GumQuickCloseWaiter;
typedef struct _GumQuickFinishCloseJob GumQuickFinishCloseJob;
typedef struct _GumQuickResourceDestroyJob GumQuickResourceDestroyJob;

struct _GumQuickCloseWaiter
{
  JSValue resolve_fn;
  JSValue reject_fn;
  JSValue resolve_val;
};

struct _GumQuickFinishCloseJob
{
  GumQuickResource * res;
  GError * error;
};

struct _GumQuickResourceDestroyJob
{
  GumQuickResource * res;
};

static GMutex g_resource_tree_mutex;

static void gum_quick_resource_destroy_on_js_thread (GumQuickResource * self);
static void gum_quick_resource_destroy_job (GumQuickVm * vm, gpointer data);
static void gum_quick_resource_destroy_job_free (gpointer data);
static void gum_quick_resource_destroy_final (GumQuickResource * self);

static void gum_quick_resource_unlink_open (GumQuickResource * self);
static void gum_quick_resource_release_keep_alive (GumQuickResource * self);
static void gum_quick_resource_fire_cancel (GumQuickResource * self);
static void gum_quick_resource_acquire_parent_ticket (GumQuickResource * self);
static void gum_quick_resource_release_parent_ticket (GumQuickResource * self);
static void gum_quick_resource_begin_close (GumQuickResource * self,
    gboolean delegated);
static void gum_quick_resource_start_own_close (GumQuickResource * self);
static void gum_quick_resource_complete_close (GumQuickResource * self,
    const GError * error);
static void gum_quick_resource_finish_close_job (GumQuickVm * vm,
    gpointer data);
static void gum_quick_resource_finish_close_job_free (gpointer data);
static gboolean gum_quick_resource_can_close_sync_tree (
    const GumQuickResource * self);
static void gum_quick_resource_close_sync_children (GumQuickResource * self,
    gboolean delegated);
static void gum_quick_resource_mark_delegated_closed (GumQuickResource * self);
static JSValue gum_quick_resource_add_close_waiter (GumQuickResource * self,
    JSContext * ctx, JSValue resolve_val);
static void gum_quick_resource_free_waiters_only (GumQuickResource * self,
    JSContext * ctx);

static void
gum_quick_resource_invoke_serial_cancel (GumQuickResource * self)
{
  if (self->core != NULL && self->core->resources != NULL &&
      self->core->resources->serial_cancel_hook != NULL)
  {
    self->core->resources->serial_cancel_hook (self);
  }
}

void
_gum_quick_resources_init (GumQuickResourceRegistry * self)
{
  g_queue_init (&self->open_resources);
  g_queue_init (&self->closing_resources);
  self->serial_cancel_hook = NULL;
}

void
_gum_quick_resources_set_serial_cancel_hook (GumQuickResourceRegistry * self,
                                             GumQuickSerialCancelHook hook)
{
  self->serial_cancel_hook = hook;
}

gboolean
_gum_quick_resources_has_closing (const GumQuickResourceRegistry * self)
{
  return self != NULL && self->closing_resources.length > 0;
}

void
_gum_quick_resources_flush (GumQuickCore * core)
{
  GumQuickResourceRegistry * reg = core->resources;
  guint total;
  GumQuickResource * stack_refs[16];
  GumQuickResource ** refs = stack_refs;
  GPtrArray * cancellables = NULL;
  guint n = 0;

  if (reg == NULL)
    return;

  total = reg->open_resources.length + reg->closing_resources.length;
  if (total > 0)
  {
    if (total > G_N_ELEMENTS (stack_refs))
      refs = g_new (GumQuickResource *, total);

    for (GList * cur = reg->open_resources.head; cur != NULL; cur = cur->next)
      refs[n++] = gum_quick_resource_ref (cur->data);
    for (GList * cur = reg->closing_resources.head; cur != NULL; cur = cur->next)
      refs[n++] = gum_quick_resource_ref (cur->data);

    cancellables = g_ptr_array_new_full (n, g_object_unref);

    /* Pass 1: release keep-alives, drain queued serial jobs, fire one-shot on_cancel,
     * and snapshot cancellables WITHOUT mutating OPEN resources' state. */
    for (guint i = 0; i < n; i++)
    {
      GumQuickResource * res = refs[i];
      gum_quick_resource_release_keep_alive (res);
      gum_quick_resource_invoke_serial_cancel (res);
      if ((res->priv_flags & GUM_RES_PRIV_CANCEL_FIRED) == 0)
      {
        res->priv_flags |= GUM_RES_PRIV_CANCEL_FIRED;
        if (res->ops != NULL && res->ops->on_cancel != NULL)
          res->ops->on_cancel (res->handle);
      }
      if (res->cancellable != NULL)
        g_ptr_array_add (cancellables, g_object_ref (res->cancellable));
    }

    /* Pass 2: broadcast GCancellable cancellations after all hooks ran. */
    for (guint i = 0; i < cancellables->len; i++)
      g_cancellable_cancel (g_ptr_array_index (cancellables, i));
    g_ptr_array_unref (cancellables);

    for (guint i = 0; i < n; i++)
      gum_quick_resource_unref (refs[i]);

    if (refs != stack_refs)
      g_free (refs);
  }
}

void
_gum_quick_resources_dispose (GumQuickCore * core)
{
  GumQuickResourceRegistry * reg = core->resources;
  JSContext * ctx = core->ctx;

  if (reg == NULL)
    return;

  while (reg->open_resources.head != NULL)
  {
    GumQuickResource * res = gum_quick_resource_ref (
        reg->open_resources.head->data);
    gum_quick_resource_unlink_open (res);
    gum_quick_resource_release_keep_alive (res);
    gum_quick_resource_invoke_serial_cancel (res);
    gum_quick_resource_free_waiters_only (res, ctx);
    res->core = NULL;
    gum_quick_resource_unref (res);
  }

  while (reg->closing_resources.head != NULL)
  {
    GumQuickResource * res = gum_quick_resource_ref (
        reg->closing_resources.head->data);
    g_queue_unlink (&reg->closing_resources, &res->link);
    res->priv_flags &= ~GUM_RES_PRIV_IN_CLOSING_Q;
    gum_quick_resource_release_keep_alive (res);
    gum_quick_resource_invoke_serial_cancel (res);
    gum_quick_resource_free_waiters_only (res, ctx);
    res->core = NULL;
    _gum_quick_core_unpin (core);
    gum_quick_resource_unref (res); /* drop queue ref */
    gum_quick_resource_unref (res); /* drop temporary ref */
  }
}

void
_gum_quick_resources_finalize (GumQuickResourceRegistry * self)
{
  self->serial_cancel_hook = NULL;
}

GumQuickResource *
_gum_quick_resource_new (GumQuickCore * core,
                         JSValue wrapper,
                         gpointer handle,
                         const GumQuickResourceOps * ops,
                         GumQuickResource * parent,
                         guint32 flags)
{
  GumQuickResource * self;
  gboolean parent_closed;

  g_assert (core != NULL && core->resources != NULL);

  self = g_slice_new0 (GumQuickResource);
  self->ref_count = 1;
  self->core = core;
  self->vm_anchor = _gum_quick_vm_anchor_ref (core->vm_anchor);
  self->handle = handle;
  self->ops = ops;
  self->flags = (guint16) flags;
  self->link.data = self;

  if (parent != NULL)
  {
    self->parent = gum_quick_resource_ref (parent);
    g_mutex_lock (&g_resource_tree_mutex);
    parent->children = g_slist_prepend (parent->children, self);
    g_mutex_unlock (&g_resource_tree_mutex);
  }

  parent_closed = (parent != NULL && parent->state != GUM_QUICK_RESOURCE_OPEN);
  if (parent_closed)
  {
    if (ops != NULL && ops->close_sync != NULL)
      ops->close_sync (handle, NULL);
    self->state = GUM_QUICK_RESOURCE_CLOSED;
  }
  else
  {
    self->state = GUM_QUICK_RESOURCE_OPEN;
    g_queue_push_tail_link (&core->resources->open_resources, &self->link);
    self->priv_flags |= GUM_RES_PRIV_IN_OPEN_Q;

    if ((flags & GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE) != 0 && !core->flushing)
    {
      self->priv_flags |= GUM_RES_PRIV_HOLDS_KEEP_ALIVE;
      _gum_quick_core_keepalive_inc (core);
    }
  }

  JS_SetOpaque (wrapper, self);
  return self;
}

void
_gum_quick_resource_finalizer (JSRuntime * rt,
                               JSValue val)
{
  GumQuickResource * self = JS_GetOpaque (val, JS_GetClassID (val));

  (void) rt;
  if (self != NULL)
  {
    JS_SetOpaque (val, NULL);
    gum_quick_resource_unref (self);
  }
}

GumQuickResource *
gum_quick_resource_ref (GumQuickResource * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->ref_count);
  return self;
}

void
gum_quick_resource_unref (GumQuickResource * self)
{
  GumQuickVm * vm;

  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->ref_count))
    return;

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm != NULL)
  {
    if (_gum_quick_vm_is_on_js_thread (vm))
    {
      gum_quick_resource_destroy_on_js_thread (self);
      gum_quick_vm_unref (vm);
      return;
    }

    if (!g_atomic_int_get (&vm->closed) && vm->js_context != NULL)
    {
      GumQuickResourceDestroyJob * job =
          g_slice_new (GumQuickResourceDestroyJob);
      job->res = self;
      _gum_quick_vm_post_job (vm, gum_quick_resource_destroy_job, job,
          gum_quick_resource_destroy_job_free);
      gum_quick_vm_unref (vm);
      return;
    }

    gum_quick_vm_unref (vm);
  }

  gum_quick_resource_destroy_final (self);
}

static void
gum_quick_resource_destroy_job_free (gpointer data)
{
  GumQuickResourceDestroyJob * job = data;
  if (job->res != NULL)
    gum_quick_resource_destroy_final (g_steal_pointer (&job->res));
  g_slice_free (GumQuickResourceDestroyJob, job);
}

static void
gum_quick_resource_destroy_job (GumQuickVm * vm,
                                gpointer data)
{
  GumQuickResourceDestroyJob * job = data;
  GumQuickResource * self = g_steal_pointer (&job->res);

  if (self == NULL)
    return;

  if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL &&
      self->core != NULL)
  {
    GumQuickScope scope;
    _gum_quick_scope_enter (&scope, self->core);
    gum_quick_resource_destroy_on_js_thread (self);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    gum_quick_resource_destroy_on_js_thread (self);
  }
}

static void
gum_quick_resource_destroy_on_js_thread (GumQuickResource * self)
{
  GumQuickCore * core = self->core;

  if (core != NULL)
  {
    gboolean locked = (core->mutex != NULL);
    if (locked)
      g_rec_mutex_lock (core->mutex);

    gum_quick_resource_release_keep_alive (self);
    gum_quick_resource_unlink_open (self);
    if ((self->priv_flags & GUM_RES_PRIV_IN_CLOSING_Q) != 0)
    {
      if (core->resources != NULL)
        g_queue_unlink (&core->resources->closing_resources, &self->link);
      self->priv_flags &= ~GUM_RES_PRIV_IN_CLOSING_Q;
      _gum_quick_core_unpin (core);
    }
    gum_quick_resource_invoke_serial_cancel (self);
    if (core->ctx != NULL)
      gum_quick_resource_free_waiters_only (self, core->ctx);
    self->core = NULL;

    if (locked)
      g_rec_mutex_unlock (core->mutex);
  }

  gum_quick_resource_destroy_final (self);
}

static void
gum_quick_resource_destroy_final (GumQuickResource * self)
{
  GumQuickResource * parent;

  g_assert (self->children == NULL);
  g_assert (self->pending == 0);
  g_assert (self->close_waiters == NULL);

  if (self->serial_queue != NULL)
  {
    g_assert (g_queue_is_empty (self->serial_queue));
    g_queue_free (self->serial_queue);
    self->serial_queue = NULL;
  }

  /* Auto-close sync resources on final GC if never explicitly closed. */
  if (self->state != GUM_QUICK_RESOURCE_CLOSED &&
      self->ops != NULL && self->ops->close_sync != NULL)
  {
    self->ops->close_sync (self->handle, NULL);
    self->state = GUM_QUICK_RESOURCE_CLOSED;
  }

  if (self->ops != NULL && self->ops->destroy != NULL)
    self->ops->destroy (self->handle);

  g_clear_object (&self->cancellable);

  parent = self->parent;
  if (parent != NULL)
  {
    g_mutex_lock (&g_resource_tree_mutex);
    if ((self->priv_flags & GUM_RES_PRIV_HOLDS_PARENT_PENDING) != 0)
    {
      self->priv_flags &= ~GUM_RES_PRIV_HOLDS_PARENT_PENDING;
      if (parent->pending > 0)
        parent->pending--;
    }
    self->parent = NULL;
    parent->children = g_slist_remove (parent->children, self);
    g_mutex_unlock (&g_resource_tree_mutex);
    gum_quick_resource_unref (parent);
  }

  g_clear_pointer (&self->vm_anchor, _gum_quick_vm_anchor_unref);
  g_slice_free (GumQuickResource, self);
}

gpointer
gum_quick_resource_get_handle (const GumQuickResource * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->handle;
}

gboolean
gum_quick_resource_is_open (const GumQuickResource * self)
{
  return self != NULL &&
      self->core != NULL &&
      !self->core->flushing &&
      self->state == GUM_QUICK_RESOURCE_OPEN;
}

GCancellable *
gum_quick_resource_get_cancellable (GumQuickResource * self)
{
  g_return_val_if_fail (self != NULL, NULL);

  if (self->cancellable == NULL)
  {
    self->cancellable = g_cancellable_new ();
    if (self->state != GUM_QUICK_RESOURCE_OPEN ||
        (self->core != NULL && self->core->flushing))
    {
      g_cancellable_cancel (self->cancellable);
    }
  }

  return self->cancellable;
}

gboolean
_gum_quick_resource_unwrap (JSContext * ctx,
                            JSValueConst val,
                            JSClassID class_id,
                            GumQuickCore * core,
                            gboolean require_open,
                            GumQuickResource ** out_res,
                            gpointer * out_handle)
{
  GumQuickResource * res = NULL;

  if (!_gum_quick_unwrap (ctx, val, class_id, core, (gpointer *) &res))
    return FALSE;

  if (require_open && !gum_quick_resource_is_open (res))
  {
    _gum_quick_throw_literal (ctx, "resource is closed");
    return FALSE;
  }

  if (out_res != NULL)
    *out_res = res;
  if (out_handle != NULL)
    *out_handle = res->handle;
  return TRUE;
}

gboolean
gum_quick_resource_unwrap (GumQuickVm * vm,
                           JSValueConst val,
                           const GumQuickClassDef * cls,
                           gboolean require_open,
                           GumQuickResource ** out_res,
                           gpointer * out_handle)
{
  JSClassID class_id;

  g_return_val_if_fail (GUM_IS_QUICK_VM (vm) && vm->ctx != NULL && cls != NULL,
      FALSE);

  class_id = _gum_quick_vm_lookup_class_id (vm, cls);
  if (class_id == 0)
  {
    gum_quick_throw_type (vm->ctx, "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
    return FALSE;
  }

  return _gum_quick_resource_unwrap (vm->ctx, val, class_id, &vm->core,
      require_open, out_res, out_handle);
}

gboolean
gum_quick_call_unwrap_resource (GumQuickCall * call,
                                const GumQuickClassDef * cls,
                                gboolean require_open,
                                GumQuickResource ** out_res,
                                gpointer * out_handle)
{
  g_return_val_if_fail (call != NULL, FALSE);

  return gum_quick_resource_unwrap (call->vm, call->this_val, cls,
      require_open, out_res, out_handle);
}

static void
gum_quick_resource_unlink_open (GumQuickResource * self)
{
  if (self->core != NULL && self->core->resources != NULL &&
      (self->priv_flags & GUM_RES_PRIV_IN_OPEN_Q) != 0)
  {
    g_queue_unlink (&self->core->resources->open_resources, &self->link);
    self->priv_flags &= ~GUM_RES_PRIV_IN_OPEN_Q;
  }
}

static void
gum_quick_resource_release_keep_alive (GumQuickResource * self)
{
  if ((self->priv_flags & GUM_RES_PRIV_HOLDS_KEEP_ALIVE) != 0)
  {
    self->priv_flags &= ~GUM_RES_PRIV_HOLDS_KEEP_ALIVE;
    if (self->core != NULL)
      _gum_quick_core_keepalive_dec (self->core);
  }
}

static void
gum_quick_resource_fire_cancel (GumQuickResource * self)
{
  if ((self->priv_flags & GUM_RES_PRIV_CANCEL_FIRED) == 0)
  {
    self->priv_flags |= GUM_RES_PRIV_CANCEL_FIRED;
    if (self->ops != NULL && self->ops->on_cancel != NULL)
      self->ops->on_cancel (self->handle);
  }

  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
}

static void
gum_quick_resource_acquire_parent_ticket (GumQuickResource * self)
{
  if (self->parent != NULL &&
      (self->priv_flags & GUM_RES_PRIV_HOLDS_PARENT_PENDING) == 0)
  {
    self->priv_flags |= GUM_RES_PRIV_HOLDS_PARENT_PENDING;
    self->parent->pending++;
  }
}

static void
gum_quick_resource_release_parent_ticket (GumQuickResource * self)
{
  if ((self->priv_flags & GUM_RES_PRIV_HOLDS_PARENT_PENDING) != 0)
  {
    GumQuickResource * parent = self->parent;
    self->priv_flags &= ~GUM_RES_PRIV_HOLDS_PARENT_PENDING;
    if (parent != NULL)
      _gum_quick_resource_release_pending (parent);
  }
}

void
_gum_quick_resource_retain_pending (GumQuickResource * self)
{
  g_assert (self != NULL);
  self->pending++;
}

void
_gum_quick_resource_release_pending (GumQuickResource * self)
{
  g_assert (self != NULL);
  g_assert (self->pending > 0);

  gum_quick_resource_ref (self);
  self->pending--;

  if (self->pending == 0 && self->state == GUM_QUICK_RESOURCE_CLOSING)
  {
    if ((self->priv_flags & GUM_RES_PRIV_CLOSE_DELEGATED) != 0)
    {
      gum_quick_resource_release_parent_ticket (self);
    }
    else if ((self->priv_flags & GUM_RES_PRIV_CLOSE_STARTED) == 0 &&
        self->core != NULL)
    {
      gum_quick_resource_start_own_close (self);
    }
  }

  gum_quick_resource_unref (self);
}

static gboolean
gum_quick_resource_subtree_is_idle (const GumQuickResource * self)
{
  if (self->state == GUM_QUICK_RESOURCE_CLOSING)
    return FALSE;
  if (self->pending > 0)
    return FALSE;
  if (self->serial_queue != NULL && !g_queue_is_empty (self->serial_queue))
    return FALSE;

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
  {
    if (!gum_quick_resource_subtree_is_idle (cur->data))
      return FALSE;
  }

  return TRUE;
}

static gboolean
gum_quick_resource_can_close_sync_tree (const GumQuickResource * self)
{
  gboolean parent_closes;

  if (self->state == GUM_QUICK_RESOURCE_CLOSED)
    return TRUE;
  if (self->state != GUM_QUICK_RESOURCE_OPEN)
    return FALSE;
  if (self->pending > 0)
    return FALSE;
  if (self->serial_queue != NULL && !g_queue_is_empty (self->serial_queue))
    return FALSE;
  if (self->ops != NULL && self->ops->close_async != NULL)
    return FALSE;

  parent_closes =
      (self->flags & GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN) != 0;

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
  {
    const GumQuickResource * child = cur->data;
    if (parent_closes)
    {
      if (!gum_quick_resource_subtree_is_idle (child))
        return FALSE;
    }
    else
    {
      if (!gum_quick_resource_can_close_sync_tree (child))
        return FALSE;
    }
  }

  return TRUE;
}

static void
gum_quick_resource_close_sync_children (GumQuickResource * self,
                                        gboolean delegated)
{
  GumQuickResource * stack_kids[8];
  GumQuickResource ** kids = stack_kids;
  guint n = g_slist_length (self->children);
  guint i = 0;
  gboolean child_delegated = delegated ||
      (self->flags & GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN) != 0;

  if (n == 0)
    return;

  if (n > G_N_ELEMENTS (stack_kids))
    kids = g_new (GumQuickResource *, n);

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
    kids[i++] = gum_quick_resource_ref (cur->data);

  for (i = 0; i < n; i++)
  {
    GumQuickResource * child = kids[i];
    if (child->state == GUM_QUICK_RESOURCE_OPEN)
    {
      child->state = GUM_QUICK_RESOURCE_CLOSING;
      gum_quick_resource_release_keep_alive (child);
      gum_quick_resource_unlink_open (child);
      gum_quick_resource_fire_cancel (child);
      gum_quick_resource_close_sync_children (child, child_delegated);
      if (!child_delegated &&
          child->ops != NULL && child->ops->close_sync != NULL)
      {
        child->ops->close_sync (child->handle, NULL);
      }
      child->state = GUM_QUICK_RESOURCE_CLOSED;
    }
    gum_quick_resource_unref (child);
  }

  if (kids != stack_kids)
    g_free (kids);
}

gboolean
gum_quick_resource_close_sync (GumQuickResource * self,
                               GError ** error)
{
  gboolean ok = TRUE;

  g_return_val_if_fail (self != NULL, FALSE);

  if (self->state == GUM_QUICK_RESOURCE_CLOSED)
    return TRUE;

  if (!gum_quick_resource_can_close_sync_tree (self))
  {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PENDING,
        "resource has pending async operations or requires async close");
    return FALSE;
  }

  gum_quick_resource_ref (self);
  self->state = GUM_QUICK_RESOURCE_CLOSING;
  gum_quick_resource_release_keep_alive (self);
  gum_quick_resource_unlink_open (self);
  gum_quick_resource_fire_cancel (self);

  gum_quick_resource_close_sync_children (self, FALSE);

  if (self->ops != NULL && self->ops->close_sync != NULL)
    ok = self->ops->close_sync (self->handle, error);

  self->state = GUM_QUICK_RESOURCE_CLOSED;
  gum_quick_resource_unref (self);
  return ok;
}

static void
gum_quick_resource_begin_close (GumQuickResource * self,
                                gboolean delegated)
{
  GumQuickCore * core = self->core;
  GumQuickResource * stack_kids[8];
  GumQuickResource ** kids = stack_kids;
  guint n, i = 0;
  gboolean child_delegated;

  g_assert (self->state == GUM_QUICK_RESOURCE_OPEN);

  gum_quick_resource_ref (self);

  self->state = GUM_QUICK_RESOURCE_CLOSING;
  gum_quick_resource_release_keep_alive (self);
  gum_quick_resource_unlink_open (self);

  gum_quick_resource_acquire_parent_ticket (self);

  if (delegated)
  {
    self->priv_flags |= GUM_RES_PRIV_CLOSE_DELEGATED;
  }
  else if (core != NULL && core->resources != NULL &&
      (self->priv_flags & GUM_RES_PRIV_IN_CLOSING_Q) == 0)
  {
    g_queue_push_tail_link (&core->resources->closing_resources, &self->link);
    self->priv_flags |= GUM_RES_PRIV_IN_CLOSING_Q;
    _gum_quick_core_pin (core);
    gum_quick_resource_ref (self);
  }

  /* Hold a temporary +1 pending barrier while cancelling & cascading to children. */
  self->pending++;

  n = g_slist_length (self->children);
  if (n > G_N_ELEMENTS (stack_kids))
    kids = g_new (GumQuickResource *, n);
  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
    kids[i++] = gum_quick_resource_ref (cur->data);

  gum_quick_resource_invoke_serial_cancel (self);
  gum_quick_resource_fire_cancel (self);

  child_delegated = delegated ||
      (self->flags & GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN) != 0;

  for (i = 0; i < n; i++)
  {
    GumQuickResource * child = kids[i];
    if (child->state == GUM_QUICK_RESOURCE_OPEN)
      gum_quick_resource_begin_close (child, child_delegated);
    gum_quick_resource_unref (child);
  }

  if (kids != stack_kids)
    g_free (kids);

  /* Release the temporary +1 cascade barrier; triggers own close if pending == 0. */
  _gum_quick_resource_release_pending (self);
  gum_quick_resource_unref (self);
}

static void
gum_quick_resource_start_own_close (GumQuickResource * self)
{
  g_assert ((self->priv_flags & GUM_RES_PRIV_CLOSE_STARTED) == 0);
  self->priv_flags |= GUM_RES_PRIV_CLOSE_STARTED;

  if (self->ops != NULL && self->ops->close_async != NULL)
  {
    g_atomic_int_set (&self->close_finish_claimed, 0);
    gum_quick_resource_ref (self);
    self->ops->close_async (self, self->handle);
    return;
  }

  if (self->ops != NULL && self->ops->close_sync != NULL)
  {
    GError * error = NULL;
    self->ops->close_sync (self->handle, &error);
    gum_quick_resource_complete_close (self, error);
    g_clear_error (&error);
    return;
  }

  gum_quick_resource_complete_close (self, NULL);
}

static void
gum_quick_resource_mark_delegated_closed (GumQuickResource * self)
{
  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
  {
    GumQuickResource * child = cur->data;
    if ((child->priv_flags & GUM_RES_PRIV_CLOSE_DELEGATED) != 0 &&
        child->state != GUM_QUICK_RESOURCE_CLOSED)
    {
      child->state = GUM_QUICK_RESOURCE_CLOSED;
      child->priv_flags &= ~GUM_RES_PRIV_CLOSE_DELEGATED;
      gum_quick_resource_mark_delegated_closed (child);
    }
  }
}

static void
gum_quick_resource_complete_close (GumQuickResource * self,
                                   const GError * error)
{
  GumQuickCore * core = self->core;
  GSList * waiters;
  gboolean had_closing_ref = FALSE;

  gum_quick_resource_ref (self);

  if (core != NULL && core->ctx != NULL)
  {
    GumQuickScope scope;
    JSContext * ctx = core->ctx;
    gboolean live = !core->flushing && _gum_quick_vm_is_live (core->vm);

    _gum_quick_scope_enter (&scope, core);

    self->state = GUM_QUICK_RESOURCE_CLOSED;
    gum_quick_resource_mark_delegated_closed (self);

    if ((self->priv_flags & GUM_RES_PRIV_IN_CLOSING_Q) != 0)
    {
      if (core->resources != NULL)
        g_queue_unlink (&core->resources->closing_resources, &self->link);
      self->priv_flags &= ~GUM_RES_PRIV_IN_CLOSING_Q;
      _gum_quick_core_unpin (core);
      had_closing_ref = TRUE;
    }

    waiters = g_steal_pointer (&self->close_waiters);
    if (waiters != NULL)
    {
      if (live)
      {
        JSValue err_val = JS_UNDEFINED;

        if (error != NULL)
        {
          GError * err_copy = g_error_copy (error);
          err_val = _gum_quick_error_new_take_error (ctx, &err_copy);
          if (JS_IsException (err_val))
          {
            err_val = JS_GetException (ctx);
            if (JS_IsUninitialized (err_val))
              err_val = JS_UNDEFINED;
          }
        }

        for (GSList * cur = waiters; cur != NULL; cur = cur->next)
        {
          GumQuickCloseWaiter * w = cur->data;
          if (error != NULL)
          {
            _gum_quick_scope_call_void (&scope, w->reject_fn, JS_UNDEFINED, 1,
                &err_val);
          }
          else
          {
            _gum_quick_scope_call_void (&scope, w->resolve_fn, JS_UNDEFINED, 1,
                &w->resolve_val);
          }
          JS_FreeValue (ctx, w->resolve_fn);
          JS_FreeValue (ctx, w->reject_fn);
          JS_FreeValue (ctx, w->resolve_val);
          g_slice_free (GumQuickCloseWaiter, w);
        }
        g_slist_free (waiters);

        if (error != NULL)
          JS_FreeValue (ctx, err_val);
      }
      else
      {
        for (GSList * cur = waiters; cur != NULL; cur = cur->next)
        {
          GumQuickCloseWaiter * w = cur->data;
          JS_FreeValue (ctx, w->resolve_fn);
          JS_FreeValue (ctx, w->reject_fn);
          JS_FreeValue (ctx, w->resolve_val);
          g_slice_free (GumQuickCloseWaiter, w);
        }
        g_slist_free (waiters);
      }
    }

    gum_quick_resource_release_parent_ticket (self);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    self->state = GUM_QUICK_RESOURCE_CLOSED;
    gum_quick_resource_mark_delegated_closed (self);
    waiters = g_steal_pointer (&self->close_waiters);
    for (GSList * cur = waiters; cur != NULL; cur = cur->next)
      g_slice_free (GumQuickCloseWaiter, cur->data);
    g_slist_free (waiters);
    gum_quick_resource_release_parent_ticket (self);
  }

  if (had_closing_ref)
    gum_quick_resource_unref (self);

  gum_quick_resource_unref (self);
}

static void
gum_quick_resource_finish_close_job (GumQuickVm * vm,
                                     gpointer data)
{
  GumQuickFinishCloseJob * job = data;
  GumQuickResource * self = job->res;

  g_rec_mutex_lock (&vm->scope_mutex);
  if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL &&
      self->core != NULL)
  {
    gum_quick_resource_complete_close (self, job->error);
  }
  g_rec_mutex_unlock (&vm->scope_mutex);
}

static void
gum_quick_resource_finish_close_job_free (gpointer data)
{
  GumQuickFinishCloseJob * job = data;
  g_clear_error (&job->error);
  gum_quick_resource_unref (job->res);
  g_slice_free (GumQuickFinishCloseJob, job);
}

void
gum_quick_resource_finish_close (GumQuickResource * self,
                                 const GError * error)
{
  GumQuickVm * vm;

  if (self == NULL)
    return;

  if (!g_atomic_int_compare_and_exchange (&self->close_finish_claimed, 0, 1))
    return;

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL || g_atomic_int_get (&vm->closed) || vm->js_context == NULL)
  {
    g_clear_pointer (&vm, gum_quick_vm_unref);
    gum_quick_resource_unref (self);
    return;
  }

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    GumQuickFinishCloseJob sync_job = {
      .res = self,
      .error = (GError *) error,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_resource_finish_close_job,
        &sync_job);
    gum_quick_resource_unref (self);
  }
  else
  {
    GumQuickFinishCloseJob * job = g_slice_new0 (GumQuickFinishCloseJob);
    job->res = self; /* transfers close_async ref */
    job->error = (error != NULL) ? g_error_copy (error) : NULL;
    _gum_quick_vm_post_job (vm, gum_quick_resource_finish_close_job, job,
        gum_quick_resource_finish_close_job_free);
  }

  gum_quick_vm_unref (vm);
}

static JSValue
gum_quick_resource_add_close_waiter (GumQuickResource * self,
                                     JSContext * ctx,
                                     JSValue resolve_val)
{
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue promise;
  GumQuickCloseWaiter * waiter;

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
  {
    JS_FreeValue (ctx, resolve_val);
    return JS_EXCEPTION;
  }

  waiter = g_slice_new (GumQuickCloseWaiter);
  waiter->resolve_fn = funcs[0];
  waiter->reject_fn = funcs[1];
  waiter->resolve_val = resolve_val;
  self->close_waiters = g_slist_append (self->close_waiters, waiter);

  return promise;
}

static void
gum_quick_resource_free_waiters_only (GumQuickResource * self,
                                      JSContext * ctx)
{
  GSList * waiters = g_steal_pointer (&self->close_waiters);
  for (GSList * cur = waiters; cur != NULL; cur = cur->next)
  {
    GumQuickCloseWaiter * w = cur->data;
    if (ctx != NULL)
    {
      JS_FreeValue (ctx, w->resolve_fn);
      JS_FreeValue (ctx, w->reject_fn);
      JS_FreeValue (ctx, w->resolve_val);
    }
    g_slice_free (GumQuickCloseWaiter, w);
  }
  g_slist_free (waiters);
}

JSValue
_gum_quick_resource_close_async (GumQuickResource * self,
                                 JSContext * ctx,
                                 JSValue closed_value)
{
  JSValue promise;

  g_assert (self != NULL);

  if (self->state == GUM_QUICK_RESOURCE_CLOSED)
    return _gum_quick_promise_resolve (ctx, closed_value);

  if (self->core != NULL && self->core->flushing)
  {
    JS_FreeValue (ctx, closed_value);
    _gum_quick_throw_literal (ctx, "VM is unloading");
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  /* Coalesce concurrent close() calls (and delegated children join their closing ancestor). */
  if (self->state == GUM_QUICK_RESOURCE_CLOSING)
  {
    GumQuickResource * target = self;
    while (target != NULL &&
        (target->priv_flags & GUM_RES_PRIV_CLOSE_DELEGATED) != 0)
    {
      target = target->parent;
    }
    if (target == NULL || target->state == GUM_QUICK_RESOURCE_CLOSED)
      return _gum_quick_promise_resolve (ctx, closed_value);
    return gum_quick_resource_add_close_waiter (target, ctx, closed_value);
  }

  /* Fast path: pure sync close with zero pending ops avoids waiter & queue allocation. */
  if (gum_quick_resource_can_close_sync_tree (self))
  {
    GError * error = NULL;
    if (gum_quick_resource_close_sync (self, &error))
      return _gum_quick_promise_resolve (ctx, closed_value);

    JS_FreeValue (ctx, closed_value);
    gum_quick_throw_error (ctx, &error);
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  promise = gum_quick_resource_add_close_waiter (self, ctx, closed_value);
  if (JS_IsException (promise))
    return JS_EXCEPTION;

  gum_quick_resource_begin_close (self, FALSE);
  return promise;
}

JSValue
gum_quick_call_close_resource_async (GumQuickCall * call,
                                     GumQuickResource * self,
                                     JSValue closed_value)
{
  g_return_val_if_fail (call != NULL && call->ctx != NULL && self != NULL,
      JS_EXCEPTION);

  return _gum_quick_resource_close_async (self, call->ctx, closed_value);
}
