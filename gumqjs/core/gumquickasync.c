/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickasync.h"

#include "gumquickmacros.h"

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
  if (parent != NULL)
  {
    link->cancellable = g_object_ref (parent);
    link->owns_cancellable = FALSE;
  }
  else
  {
    link->cancellable = g_cancellable_new ();
    link->owns_cancellable = TRUE;
  }
  link->parent = NULL;
  link->user = NULL;
  link->parent_handler_id = 0;
  link->user_handler_id = 0;
  link->signal = JS_UNDEFINED;
  link->owns_signal = FALSE;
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

static GumQuickAsyncTask *
gum_quick_async_task_create (GumQuickCore * core,
                             GumQuickResource * resource,
                             GCancellable * parent_cancellable,
                             GumQuickAsyncCancel * cancel,
                             JSValue * out_promise)
{
  JSContext * ctx = core->ctx;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue promise;
  GumQuickAsyncTask * self;

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
  {
    _gum_quick_cancel_options_clear (ctx, core, cancel);
    return NULL;
  }

  self = g_slice_new0 (GumQuickAsyncTask);
  self->core = core;
  self->resource = resource;
  self->wrapper = (resource != NULL)
      ? JS_DupValue (ctx, resource->wrapper)
      : JS_UNDEFINED;
  self->resolve_fn = funcs[0];
  self->reject_fn = funcs[1];

  _gum_quick_cancel_link_init (&self->cancel, parent_cancellable);
  _gum_quick_cancel_link_attach_async (&self->cancel, core, cancel);

  if (resource != NULL)
    _gum_quick_resource_retain_op (resource);

  _gum_quick_core_pin (core);

  *out_promise = promise;
  return self;
}

GumQuickAsyncTask *
_gum_quick_async_task_new (GumQuickCore * core,
                           GumQuickAsyncCancel * cancel,
                           JSValue * out_promise)
{
  JSContext * ctx = core->ctx;

  if (core->flushing)
  {
    _gum_quick_cancel_options_clear (ctx, core, cancel);
    _gum_quick_throw_literal (ctx, "VM is unloading");
    return NULL;
  }

  return gum_quick_async_task_create (core, NULL, core->cancellable, cancel,
      out_promise);
}

GumQuickAsyncTask *
_gum_quick_async_task_new_for_resource (GumQuickResource * resource,
                                        GumQuickAsyncCancel * cancel,
                                        JSValue * out_promise)
{
  GumQuickCore * core = resource->core;
  JSContext * ctx = core->ctx;

  if (!_gum_quick_resource_is_open (resource))
  {
    _gum_quick_cancel_options_clear (ctx, core, cancel);
    _gum_quick_throw_literal (ctx, "resource is closed");
    return NULL;
  }

  return gum_quick_async_task_create (core, resource, resource->cancellable,
      cancel, out_promise);
}

void
_gum_quick_async_task_set_data (GumQuickAsyncTask * self,
                                gpointer user_data,
                                GDestroyNotify destroy)
{
  g_assert (self->user_data_destroy == NULL);
  self->user_data = user_data;
  self->user_data_destroy = destroy;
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

static void
gum_quick_async_task_finish (GumQuickAsyncTask * self,
                             gboolean is_resolve,
                             JSValue val,
                             GError ** error,
                             JSAtom prop_atom,
                             JSValue prop_val)
{
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;
  GumQuickResource * resource = self->resource;
  GumQuickScope scope;

  /* Destroy native task state outside the JS scope lock and before microtasks
   * run (e.g. detaching sleep GSources or killing cancelled subprocesses). */
  if (self->user_data_destroy != NULL)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer data = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (data);
  }

  _gum_quick_scope_enter (&scope, core);

  if (is_resolve)
  {
    _gum_quick_scope_call_void (&scope, self->resolve_fn, JS_UNDEFINED, 1,
        &val);
    JS_FreeValue (ctx, val);
  }
  else
  {
    JSValue err = (error != NULL)
        ? _gum_quick_error_new_take_error (ctx, error, core)
        : val;
    JSValue final_err;

    err = gum_quick_normalize_js_error (ctx, err);
    final_err = _gum_quick_cancel_link_resolve_error (&self->cancel, ctx, core,
        err);
    final_err = gum_quick_normalize_js_error (ctx, final_err);

    if (prop_atom != JS_ATOM_NULL)
    {
      if (JS_IsObject (final_err))
      {
        if (JS_SetProperty (ctx, final_err, prop_atom, prop_val) < 0)
          JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        JS_FreeValue (ctx, prop_val);
      }
    }

    _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
        &final_err);
    JS_FreeValue (ctx, final_err);
  }

  /* Tear down cancel link, resource op count, and task struct BEFORE leaving
   * the scope so await continuations observe settled resource & timer state. */
  _gum_quick_cancel_link_clear (&self->cancel, ctx, core);

  if (resource != NULL)
    _gum_quick_resource_release_op (resource);

  JS_FreeValue (ctx, self->wrapper);
  JS_FreeValue (ctx, self->resolve_fn);
  JS_FreeValue (ctx, self->reject_fn);

  _gum_quick_core_unpin (core);
  g_slice_free (GumQuickAsyncTask, self);

  _gum_quick_scope_leave (&scope);
}

void
_gum_quick_async_task_resolve (GumQuickAsyncTask * self,
                               JSValue val)
{
  gum_quick_async_task_finish (self, TRUE, val, NULL, JS_ATOM_NULL,
      JS_UNDEFINED);
}

void
_gum_quick_async_task_reject (GumQuickAsyncTask * self,
                              JSValue err)
{
  gum_quick_async_task_finish (self, FALSE, err, NULL, JS_ATOM_NULL,
      JS_UNDEFINED);
}

void
_gum_quick_async_task_reject_error (GumQuickAsyncTask * self,
                                    GError ** error)
{
  gum_quick_async_task_finish (self, FALSE, JS_UNDEFINED, error, JS_ATOM_NULL,
      JS_UNDEFINED);
}

void
_gum_quick_async_task_reject_error_with_prop (GumQuickAsyncTask * self,
                                              GError ** error,
                                              JSAtom prop_atom,
                                              JSValue prop_val)
{
  gum_quick_async_task_finish (self, FALSE, JS_UNDEFINED, error, prop_atom,
      prop_val);
}
