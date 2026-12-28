/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickresource.h"

#include "gumquickmacros.h"

typedef struct _GumQuickResourceCloseWaiter GumQuickResourceCloseWaiter;
typedef struct _GumQuickResourceFlushItem GumQuickResourceFlushItem;

struct _GumQuickResourceCloseWaiter
{
  JSValue resolve_fn;
  JSValue reject_fn;
};

struct _GumQuickResourceFlushItem
{
  GumQuickResourceFlushFunc hook;
  gpointer handle;
};

static void gum_quick_resource_free (GumQuickResource * self);
static void gum_quick_resource_mark_closing (GumQuickResource * self);
static void gum_quick_resource_mark_children_closed (GumQuickResource * self);
static void gum_quick_resource_collect_cancellables (GumQuickResource * self,
    GPtrArray * out);
static void gum_quick_resource_mark_and_cancel_subtree (
    GumQuickResource * self);
static void gum_quick_resource_start_close (GumQuickResource * self);
static JSValue gum_quick_resource_add_close_waiter (GumQuickResource * self,
    JSContext * ctx);

void
_gum_quick_resources_init (GumQuickCore * core)
{
  core->resources = g_hash_table_new (NULL, NULL);
  core->cancellable = g_cancellable_new ();
  core->flushing = FALSE;
}

void
_gum_quick_resources_flush (GumQuickCore * core)
{
  GPtrArray * cancellables;
  GArray * flush_items;
  GHashTableIter iter;
  GumQuickResource * res;
  guint i;

  core->flushing = TRUE;

  if (core->resources != NULL)
  {
    guint n = g_hash_table_size (core->resources);

    cancellables = g_ptr_array_new_full (n, g_object_unref);
    flush_items = g_array_new (FALSE, FALSE, sizeof (GumQuickResourceFlushItem));

    /* Pass 1: gate every resource and steal one-shot flush hooks before firing anything. */
    g_hash_table_iter_init (&iter, core->resources);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &res))
    {
      gum_quick_resource_mark_closing (res);
      g_ptr_array_add (cancellables, g_object_ref (res->cancellable));
      if (res->on_flush != NULL)
      {
        GumQuickResourceFlushItem item = { res->on_flush, res->handle };
        res->on_flush = NULL;
        g_array_append_val (flush_items, item);
      }
    }

    /* Pass 2: run resource-specific flush hooks (e.g. kill orphan subprocesses). */
    for (i = 0; i < flush_items->len; i++)
    {
      GumQuickResourceFlushItem * item = &g_array_index (flush_items,
          GumQuickResourceFlushItem, i);
      item->hook (item->handle);
    }
    g_array_unref (flush_items);

    /* Pass 3: broadcast cancel across all resources. */
    for (i = 0; i < cancellables->len; i++)
      g_cancellable_cancel (g_ptr_array_index (cancellables, i));
    g_ptr_array_unref (cancellables);
  }

  if (core->cancellable != NULL)
    g_cancellable_cancel (core->cancellable);
}

void
_gum_quick_resources_dispose (GumQuickCore * core)
{
  g_clear_pointer (&core->resources, g_hash_table_unref);
}

void
_gum_quick_resources_finalize (GumQuickCore * core)
{
  g_clear_object (&core->cancellable);
  g_clear_pointer (&core->resources, g_hash_table_unref);
}

GumQuickResource *
_gum_quick_resource_new (GumQuickCore * core,
                         JSValue wrapper,
                         gpointer handle,
                         GDestroyNotify handle_destroy)
{
  GumQuickResource * self;

  g_assert (core->resources != NULL);
  g_assert (!g_hash_table_contains (core->resources, handle));

  self = g_slice_new0 (GumQuickResource);
  self->wrapper = wrapper;
  self->handle = handle;
  self->handle_destroy = (handle_destroy != NULL)
      ? handle_destroy
      : g_object_unref;
  self->cancellable = g_cancellable_new ();
  self->core = core;
  self->parent_pin = JS_UNDEFINED;
  self->close_pin = JS_UNDEFINED;

  if (core->flushing)
  {
    self->state = GUM_QUICK_RESOURCE_CLOSING;
    g_cancellable_cancel (self->cancellable);
  }

  g_hash_table_insert (core->resources, handle, self);
  JS_SetOpaque (wrapper, self);

  return self;
}

GumQuickResource *
_gum_quick_resource_lookup (GumQuickCore * core,
                            gpointer handle)
{
  if (core->resources == NULL)
    return NULL;
  return g_hash_table_lookup (core->resources, handle);
}

void
_gum_quick_resource_set_parent (GumQuickResource * child,
                                GumQuickResource * parent)
{
  JSContext * ctx = child->core->ctx;
  guint carried_ops;

  g_assert (child != NULL && parent != NULL);
  g_assert (child->parent == NULL);

  child->parent = parent;
  parent->children = g_slist_prepend (parent->children, child);

  /* Propagate any already-active ops on @child upward so release_op stays balanced. */
  carried_ops = child->active_ops + (child->close_started ? 1 : 0);
  if (carried_ops > 0)
  {
    if (JS_IsUndefined (child->parent_pin))
      child->parent_pin = JS_DupValue (ctx, parent->wrapper);
    if (child->close_started)
      child->close_holds_parent = TRUE;
    for (GumQuickResource * anc = parent; anc != NULL; anc = anc->parent)
    {
      anc->active_ops += carried_ops;
      if (anc->parent != NULL && JS_IsUndefined (anc->parent_pin))
        anc->parent_pin = JS_DupValue (ctx, anc->parent->wrapper);
    }
  }

  if (parent->state == GUM_QUICK_RESOURCE_CLOSED)
  {
    gum_quick_resource_mark_and_cancel_subtree (child);
    if (child->close_perform == NULL)
      child->state = GUM_QUICK_RESOURCE_CLOSED;
    gum_quick_resource_mark_children_closed (child);
  }
  else if (parent->state == GUM_QUICK_RESOURCE_CLOSING)
  {
    gum_quick_resource_mark_and_cancel_subtree (child);
  }
}

void
_gum_quick_resource_set_flush_hook (GumQuickResource * self,
                                    GumQuickResourceFlushFunc on_flush)
{
  self->on_flush = on_flush;
}

void
_gum_quick_resource_finalize (JSRuntime * rt,
                              JSValue val)
{
  GumQuickResource * self = JS_GetOpaque (val, JS_GetClassID (val));

  (void) rt;
  if (self != NULL)
    gum_quick_resource_free (self);
}

static void
gum_quick_resource_free (GumQuickResource * self)
{
  if (self->core->resources != NULL)
    g_hash_table_remove (self->core->resources, self->handle);

  g_assert (self->active_ops == 0);
  g_assert (self->close_waiters == NULL);
  g_assert (JS_IsUndefined (self->parent_pin));
  g_assert (JS_IsUndefined (self->close_pin));

  if (self->parent != NULL)
  {
    self->parent->children = g_slist_remove (self->parent->children, self);
    self->parent = NULL;
  }

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
  {
    GumQuickResource * child = cur->data;
    child->parent = NULL;
  }
  g_clear_pointer (&self->children, g_slist_free);

  g_object_unref (self->cancellable);
  if (self->handle_destroy != NULL)
    self->handle_destroy (self->handle);

  g_slice_free (GumQuickResource, self);
}

gboolean
_gum_quick_resource_is_open (const GumQuickResource * self)
{
  if (self->core->flushing)
    return FALSE;

  for (const GumQuickResource * cur = self; cur != NULL; cur = cur->parent)
  {
    if (cur->state != GUM_QUICK_RESOURCE_OPEN)
      return FALSE;
  }

  return TRUE;
}

void
_gum_quick_resource_retain_op (GumQuickResource * self)
{
  JSContext * ctx = self->core->ctx;

  for (GumQuickResource * cur = self; cur != NULL; cur = cur->parent)
  {
    cur->active_ops++;
    if (cur->parent != NULL && JS_IsUndefined (cur->parent_pin))
      cur->parent_pin = JS_DupValue (ctx, cur->parent->wrapper);
  }
}

void
_gum_quick_resource_release_op (GumQuickResource * self)
{
  JSContext * ctx = self->core->ctx;
  GumQuickResource * cur = self;
  JSValue keep_cur = JS_DupValue (ctx, cur->wrapper);

  /* Walk bottom-up while pinning each node across synchronous close completion. */
  while (cur != NULL)
  {
    GumQuickResource * parent = cur->parent;
    JSValue keep_parent = (parent != NULL)
        ? JS_DupValue (ctx, parent->wrapper)
        : JS_UNDEFINED;
    JSValue pin_to_free = JS_UNDEFINED;

    g_assert (cur->active_ops > 0);
    cur->active_ops--;

    if (cur->active_ops == 0)
    {
      if (cur->state == GUM_QUICK_RESOURCE_CLOSING &&
          cur->close_perform != NULL &&
          !cur->close_started)
      {
        gum_quick_resource_start_close (cur);
      }

      if (!cur->close_holds_parent && !JS_IsUndefined (cur->parent_pin))
      {
        pin_to_free = cur->parent_pin;
        cur->parent_pin = JS_UNDEFINED;
      }
    }

    if (!JS_IsUndefined (pin_to_free))
      JS_FreeValue (ctx, pin_to_free);

    JS_FreeValue (ctx, keep_cur);
    cur = parent;
    keep_cur = keep_parent;
  }
}

static void
gum_quick_resource_mark_closing (GumQuickResource * self)
{
  if (self->state == GUM_QUICK_RESOURCE_OPEN)
    self->state = GUM_QUICK_RESOURCE_CLOSING;

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
    gum_quick_resource_mark_closing (cur->data);
}

static void
gum_quick_resource_mark_children_closed (GumQuickResource * self)
{
  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
  {
    GumQuickResource * child = cur->data;
    if (child->state != GUM_QUICK_RESOURCE_CLOSED &&
        child->close_perform == NULL)
    {
      child->state = GUM_QUICK_RESOURCE_CLOSED;
    }
    gum_quick_resource_mark_children_closed (child);
  }
}

static void
gum_quick_resource_collect_cancellables (GumQuickResource * self,
                                         GPtrArray * out)
{
  g_ptr_array_add (out, g_object_ref (self->cancellable));

  for (GSList * cur = self->children; cur != NULL; cur = cur->next)
    gum_quick_resource_collect_cancellables (cur->data, out);
}

static void
gum_quick_resource_mark_and_cancel_subtree (GumQuickResource * self)
{
  GPtrArray * cancellables;
  guint i;

  /* Gate the entire subtree before firing synchronous cancel handlers. */
  gum_quick_resource_mark_closing (self);

  cancellables = g_ptr_array_new_full (4, g_object_unref);
  gum_quick_resource_collect_cancellables (self, cancellables);
  for (i = 0; i < cancellables->len; i++)
    g_cancellable_cancel (g_ptr_array_index (cancellables, i));
  g_ptr_array_unref (cancellables);
}

static void
gum_quick_resource_start_close (GumQuickResource * self)
{
  JSContext * ctx = self->core->ctx;

  g_assert (!self->close_started);
  g_assert (self->close_perform != NULL);

  self->close_started = TRUE;

  if (self->parent != NULL)
  {
    if (JS_IsUndefined (self->parent_pin))
      self->parent_pin = JS_DupValue (ctx, self->parent->wrapper);
    _gum_quick_resource_retain_op (self->parent);
    self->close_holds_parent = TRUE;
  }

  self->close_perform (self);
}

static JSValue
gum_quick_resource_add_close_waiter (GumQuickResource * self,
                                     JSContext * ctx)
{
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue promise;
  GumQuickResourceCloseWaiter * waiter;

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
    return JS_EXCEPTION;

  waiter = g_slice_new (GumQuickResourceCloseWaiter);
  waiter->resolve_fn = funcs[0];
  waiter->reject_fn = funcs[1];
  self->close_waiters = g_slist_append (self->close_waiters, waiter);

  return promise;
}

JSValue
_gum_quick_resource_close (GumQuickResource * self,
                           GumQuickResourceCloseFunc perform,
                           JSValue closed_value)
{
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;
  JSValue promise;

  g_assert (perform != NULL);

  if (self->state == GUM_QUICK_RESOURCE_CLOSED)
    return _gum_quick_promise_resolve (ctx, closed_value);

  /* Coalesce concurrent close() calls onto self's own active close first. */
  if (self->state == GUM_QUICK_RESOURCE_CLOSING && self->close_perform != NULL)
  {
    JS_FreeValue (ctx, closed_value);
    return gum_quick_resource_add_close_waiter (self, ctx);
  }

  /* Otherwise, if a composite parent is already closing/closed, join its lifecycle. */
  for (GumQuickResource * anc = self->parent; anc != NULL; anc = anc->parent)
  {
    if (anc->state == GUM_QUICK_RESOURCE_CLOSED)
      return _gum_quick_promise_resolve (ctx, closed_value);

    if (anc->state == GUM_QUICK_RESOURCE_CLOSING && anc->close_perform != NULL)
    {
      JS_FreeValue (ctx, closed_value);
      return gum_quick_resource_add_close_waiter (anc, ctx);
    }
  }

  JS_FreeValue (ctx, closed_value);

  promise = gum_quick_resource_add_close_waiter (self, ctx);
  if (JS_IsException (promise))
    return JS_EXCEPTION;

  self->close_perform = perform;
  self->close_pin = JS_DupValue (ctx, self->wrapper);
  _gum_quick_core_pin (core);

  gum_quick_resource_mark_and_cancel_subtree (self);

  if (self->state == GUM_QUICK_RESOURCE_CLOSING &&
      self->close_perform != NULL &&
      self->active_ops == 0 && !self->close_started)
  {
    gum_quick_resource_start_close (self);
  }

  return promise;
}

void
_gum_quick_resource_finish_close (GumQuickResource * self,
                                  JSValue result,
                                  GError ** error)
{
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;
  GumQuickScope scope;
  GSList * waiters;
  GumQuickResource * parent_to_release = NULL;
  JSValue close_pin;
  JSValue parent_pin = JS_UNDEFINED;
  JSValue err_val = JS_UNDEFINED;
  gboolean failed;

  _gum_quick_scope_enter (&scope, core);

  failed = (error != NULL && *error != NULL);
  if (failed)
  {
    JS_FreeValue (ctx, result);
    err_val = _gum_quick_error_new_take_error (ctx, error, core);
    if (JS_IsException (err_val))
    {
      err_val = JS_GetException (ctx);
      if (JS_IsUninitialized (err_val))
        err_val = JS_UNDEFINED;
    }
  }

  self->state = GUM_QUICK_RESOURCE_CLOSED;
  self->close_perform = NULL;
  self->close_started = FALSE;

  gum_quick_resource_mark_children_closed (self);

  waiters = g_steal_pointer (&self->close_waiters);
  close_pin = self->close_pin;
  self->close_pin = JS_UNDEFINED;

  if (self->close_holds_parent)
  {
    self->close_holds_parent = FALSE;
    parent_to_release = self->parent;
    if (self->active_ops == 0 && !JS_IsUndefined (self->parent_pin))
    {
      parent_pin = self->parent_pin;
      self->parent_pin = JS_UNDEFINED;
    }
  }

  for (GSList * cur = waiters; cur != NULL; cur = cur->next)
  {
    GumQuickResourceCloseWaiter * w = cur->data;
    if (failed)
      _gum_quick_scope_call_void (&scope, w->reject_fn, JS_UNDEFINED, 1, &err_val);
    else
      _gum_quick_scope_call_void (&scope, w->resolve_fn, JS_UNDEFINED, 1, &result);
    JS_FreeValue (ctx, w->resolve_fn);
    JS_FreeValue (ctx, w->reject_fn);
    g_slice_free (GumQuickResourceCloseWaiter, w);
  }
  g_slist_free (waiters);

  if (failed)
    JS_FreeValue (ctx, err_val);
  else
    JS_FreeValue (ctx, result);

  if (parent_to_release != NULL)
    _gum_quick_resource_release_op (parent_to_release);

  if (!JS_IsUndefined (parent_pin))
    JS_FreeValue (ctx, parent_pin);

  JS_FreeValue (ctx, close_pin);
  _gum_quick_core_unpin (core);

  _gum_quick_scope_leave (&scope);
}
