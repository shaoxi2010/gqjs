/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — C host extension bridge (FuncDef, BindingDef, Call, Callback, Promise)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm-priv.h"

#include "gumquickasync.h"
#include "gumquickvalue.h"

#include <gmodule.h>
#include <stdarg.h>
#include <string.h>

static void gum_quick_host_entry_finalize (JSRuntime * rt, JSValue val);
static JSValue gum_quick_vm_host_ctor_call (JSContext * ctx,
    JSValueConst func_obj, JSValueConst this_val, int argc,
    JSValueConst * argv, int flags);

static const JSClassDef gum_quick_host_entry_box_def =
{
  .class_name = "GumQuickHostEntryBox",
  .finalizer = gum_quick_host_entry_finalize,
};

static const JSClassDef gum_quick_host_ctor_def =
{
  .class_name = "GumQuickHostCtor",
  .finalizer = gum_quick_host_entry_finalize,
  .call = gum_quick_vm_host_ctor_call,
};

void
_gum_quick_host_register_classes (JSRuntime * rt,
                                  JSContext * ctx,
                                  JSValue global_obj,
                                  GumQuickVm * self)
{
  JSValue func_ctor, func_proto;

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
}

void
_gum_quick_host_flush_state (GumQuickVm * self)
{
  JSContext * ctx = self->ctx;
  GumQuickCore * core = &self->core;
  GArray * cb_vals = NULL;
  GArray * promise_vals = NULL;
  GPtrArray * cancel_links = NULL;
  guint promise_count = 0;
  GHashTableIter iter;
  gpointer key;

  /* Phase 2 (flush): cancel pending work on all external bindings in reverse order. */
  g_mutex_lock (&self->state_mutex);
  gint n_bindings = (gint) self->bindings->len;
  g_mutex_unlock (&self->state_mutex);

  for (gint i = n_bindings - 1; i >= 0; i--)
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
    cancel_links = g_ptr_array_new ();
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
      if (p->cancel_link != NULL)
      {
        g_ptr_array_add (cancel_links, p->cancel_link);
        p->cancel_link = NULL;
      }
    }
    g_hash_table_remove_all (self->promises);

    for (guint i = 0; i < self->deferred_abandoned_promises->len; i++)
    {
      GumAbandonedPromiseEntry * e = &g_array_index (
          self->deferred_abandoned_promises, GumAbandonedPromiseEntry, i);
      g_array_append_val (promise_vals, e->resolve_fn);
      g_array_append_val (promise_vals, e->reject_fn);
      if (e->cancel_link != NULL)
      {
        g_ptr_array_add (cancel_links, e->cancel_link);
        e->cancel_link = NULL;
      }
    }
    g_array_set_size (self->deferred_abandoned_promises, 0);
  }

  g_mutex_unlock (&self->state_mutex);

  if (cancel_links != NULL)
  {
    for (guint i = 0; i < cancel_links->len; i++)
    {
      GumQuickCancelLink * link = g_ptr_array_index (cancel_links, i);
      if (link->cancellable != NULL)
        g_cancellable_cancel (link->cancellable);
      _gum_quick_cancel_link_clear (link, ctx, &self->core);
      g_slice_free (GumQuickCancelLink, link);
    }
    g_ptr_array_unref (cancel_links);
  }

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

  if (self->native_module_exports != NULL)
  {
    GHashTableIter niter;
    gpointer val;
    g_hash_table_iter_init (&niter, self->native_module_exports);
    while (g_hash_table_iter_next (&niter, NULL, &val))
    {
      JSValue * stored = val;
      JS_FreeValue (ctx, *stored);
      g_slice_free (JSValue, stored);
    }
    g_hash_table_remove_all (self->native_module_exports);
  }
  if (self->native_module_defs != NULL)
    g_hash_table_remove_all (self->native_module_defs);
  if (self->native_module_aliases != NULL)
    g_hash_table_remove_all (self->native_module_aliases);
}

void
_gum_quick_host_dispose_bindings (GumQuickVm * self)
{
  JSContext * ctx = self->ctx;

  /* Phase 3 (dispose): runs right before JS_FreeContext(). */
  g_mutex_lock (&self->state_mutex);
  gint n_bindings = (gint) self->bindings->len;
  g_mutex_unlock (&self->state_mutex);

  for (gint i = n_bindings - 1; i >= 0; i--)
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

/* ── Unified Host Function, Module & Binding Registration ────────────────── */

void
_gum_quick_user_data_box_free (GumQuickUserDataBox * box)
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

void
_gum_quick_binding_entry_free (GumQuickBindingEntry * entry)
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
  if (JS_IsException (target))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    JS_FreeValue (ctx, global_obj);
    return JS_UNDEFINED;
  }
  if (JS_IsUndefined (target) || JS_IsNull (target))
  {
    JS_FreeValue (ctx, target);
    target = JS_NewObject (ctx);
    if (!JS_IsException (target))
    {
      if (JS_DefinePropertyValueStr (ctx, global_obj, module_name,
          JS_DupValue (ctx, target), JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
        JS_FreeValue (ctx, target);
        target = JS_UNDEFINED;
      }
    }
    else
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
      target = JS_UNDEFINED;
    }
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
  e->user_data = user_data;
  JS_SetOpaque (box, e);

  wrapper = JS_NewCFunctionData (ctx, gum_quick_vm_trampoline, length,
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
  if (!JS_IsObject (target))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }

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
    JSValue wrapper;

    if (f->func == NULL)
      continue;

    wrapper = gum_quick_vm_make_func_val (self, ctx, f->name, f->func,
        f->length, user_data);
    if (JS_IsException (wrapper))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
      continue;
    }
    if (JS_DefinePropertyValueStr (ctx, target, f->name, wrapper,
        JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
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

  if (!_gum_quick_vm_is_live (self))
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

  if (!GUM_IS_QUICK_VM (self) || funcs == NULL || !_gum_quick_vm_is_live (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }
  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_register_module, &op) &&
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

  if (!_gum_quick_vm_is_live (self))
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
  else
  {
    if (JS_HasException (ctx))
    {
      JSValue exc = JS_GetException (ctx);
      if (op->error == NULL)
        _gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
    }
    if (op->error == NULL)
    {
      g_set_error (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
          "Binding '%s' initialization failed",
          op->def->name != NULL ? op->def->name : "<unnamed>");
    }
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
  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_register_binding, &op))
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

  g_return_if_fail (GUM_IS_QUICK_VM (self) && _gum_quick_vm_is_live_in_scope (self));
  core = &self->core;
  _gum_quick_create_class (core->ctx, def, core, out_class_id, out_proto);
}

void
gum_quick_vm_create_subclass (GumQuickVm * self,
                              const JSClassDef * def,
                              JSClassID parent_class,
                              JSValueConst parent_proto,
                              JSClassID * out_class_id,
                              JSValue * out_proto)
{
  GumQuickCore * core;

  g_return_if_fail (GUM_IS_QUICK_VM (self) && _gum_quick_vm_is_live_in_scope (self));
  core = &self->core;
  _gum_quick_create_subclass (core->ctx, def, parent_class,
      (JSValue) parent_proto, core, out_class_id, out_proto);
}

void
gum_quick_vm_define_funcs (GumQuickVm * self,
                           JSValueConst target,
                           const GumQuickFuncDef * funcs,
                           gpointer user_data,
                           GDestroyNotify destroy)
{
  GumQuickCore * core;

  if (!GUM_IS_QUICK_VM (self) || funcs == NULL ||
      !_gum_quick_vm_is_live_in_scope (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }
  core = &self->core;
  gum_quick_vm_define_funcs_locked (self, core->ctx, (JSValue) target, funcs,
      user_data, destroy);
}

JSValue
gum_quick_vm_new_constructor (GumQuickVm * self,
                              const gchar * name,
                              GumQuickFunc ctor,
                              gint length,
                              JSValueConst proto,
                              gpointer user_data)
{
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickHostEntry * e;
  JSValue fn;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) &&
      _gum_quick_vm_is_live_in_scope (self) && name != NULL && ctor != NULL &&
      JS_IsObject (proto), JS_EXCEPTION);
  core = &self->core;
  ctx = core->ctx;

  fn = JS_NewObjectClass (ctx, self->host_ctor_class);
  if (JS_IsException (fn))
    return fn;

  e = g_new0 (GumQuickHostEntry, 1);
  e->vm = self;
  e->name = g_strdup (name);
  e->func = ctor;
  e->user_data = user_data;

  JS_SetOpaque (fn, e);
  JS_SetConstructorBit (ctx, fn, true);
  JS_SetConstructor (ctx, fn, (JSValue) proto);
  {
    JSValue name_val = JS_NewString (ctx, name);
    if (JS_IsException (name_val) ||
        JS_DefinePropertyValueStr (ctx, fn, "name", name_val,
            JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValueStr (ctx, fn, "length", JS_NewInt32 (ctx, length),
            JS_PROP_CONFIGURABLE) < 0)
    {
      JS_FreeValue (ctx, fn);
      return JS_EXCEPTION;
    }
  }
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

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && out_instance != NULL, FALSE);
  if (!_gum_quick_vm_is_in_scope (self))
    return FALSE;
  core = &self->core;
  return _gum_quick_unwrap (core->ctx, (JSValue) val, class_id, core,
      out_instance);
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
  if (!_gum_quick_vm_is_live (call->vm) || !JS_IsFunction (call->ctx, func))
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
  if (!_gum_quick_vm_is_live (vm))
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
gum_quick_call_new_cancellable_promise (GumQuickCall * call,
                                        JSValueConst options,
                                        GumQuickPromise ** out_promise,
                                        GCancellable ** out_cancellable)
{
  GumQuickVm * vm;
  GumQuickCore * core;
  GumQuickAsyncCancel cancel;
  GumQuickCancelLink * link;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue js_promise;
  GumQuickPromise * p;

  if (out_promise != NULL)
    *out_promise = NULL;
  if (out_cancellable != NULL)
    *out_cancellable = NULL;

  g_return_val_if_fail (call != NULL && call->vm != NULL && out_promise != NULL,
      JS_EXCEPTION);

  vm = call->vm;
  if (!_gum_quick_vm_is_live (vm))
  {
    _gum_quick_throw_literal (call->ctx, "VM is unloading");
    return _gum_quick_promise_reject_current_exception (call->ctx);
  }
  core = &vm->core;

  if (!_gum_quick_cancel_options_parse (call->ctx, options, core, &cancel))
    return _gum_quick_promise_reject_current_exception (call->ctx);

  js_promise = JS_NewPromiseCapability (call->ctx, funcs);
  if (JS_IsException (js_promise))
  {
    _gum_quick_cancel_options_clear (call->ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  link = g_slice_new0 (GumQuickCancelLink);
  _gum_quick_cancel_link_init (link, NULL);
  _gum_quick_cancel_link_attach_async (link, core, &cancel);

  p = g_new0 (GumQuickPromise, 1);
  p->ref_count = 1;
  g_weak_ref_init (&p->vm_ref, vm);
  p->resolve_fn = funcs[0];
  p->reject_fn = funcs[1];
  p->cancel_link = link;

  _gum_quick_core_pin (core);

  g_mutex_lock (&vm->state_mutex);
  g_hash_table_add (vm->promises, p);
  g_mutex_unlock (&vm->state_mutex);

  *out_promise = p;
  if (out_cancellable != NULL)
    *out_cancellable = g_object_ref (link->cancellable);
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
      gboolean live = _gum_quick_vm_is_live (vm);
      for (guint i = 0; i < abandoned_to_free->len; i++)
      {
        GumAbandonedPromiseEntry * e = &g_array_index (abandoned_to_free,
            GumAbandonedPromiseEntry, i);
        if (live)
        {
          JSValue err = _gum_quick_error_new (core->ctx,
              "async host function abandoned Promise without resolving", core);
          if (JS_IsException (err))
          {
            err = JS_GetException (core->ctx);
            if (JS_IsUninitialized (err))
              err = JS_UNDEFINED;
          }
          if (e->cancel_link != NULL)
            err = _gum_quick_cancel_link_resolve_error (e->cancel_link,
                core->ctx, core, err);
          _gum_quick_scope_call_void (&scope, e->reject_fn, JS_UNDEFINED, 1,
              &err);
          JS_FreeValue (core->ctx, err);
        }
        if (e->cancel_link != NULL)
        {
          if (e->cancel_link->cancellable != NULL)
            g_cancellable_cancel (e->cancel_link->cancellable);
          _gum_quick_cancel_link_clear (e->cancel_link, core->ctx, core);
          g_slice_free (GumQuickCancelLink, e->cancel_link);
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
      if (_gum_quick_vm_is_on_js_thread (vm))
        _gum_quick_vm_run_on_js_context (vm, gum_quick_drain_deferred_op, NULL);
      else
        _gum_quick_vm_post_job (vm, gum_quick_drain_deferred_op, NULL, NULL);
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
  GVariant * res;

  if (self == NULL)
  {
    if (args != NULL)
    {
      g_variant_ref_sink (args);
      g_variant_unref (args);
    }
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "callback is NULL");
    return NULL;
  }

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL)
  {
    if (args != NULL)
    {
      g_variant_ref_sink (args);
      g_variant_unref (args);
    }
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "JS callback VM has been closed");
    return NULL;
  }

  res = _gum_quick_vm_call_internal (vm, NULL, self, args, error);
  g_object_unref (vm);
  return res;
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

  _gum_quick_vm_call_async_internal (vm, NULL, self, args, callback, user_data,
      destroy);
  g_clear_object (&vm);
}

/* ── GumQuickPromise (thread-safe async host Promise) ──────────────────────── */

typedef struct
{
  GumQuickPromise * promise;
  gboolean is_resolve;
  gboolean has_js_value;
  JSValue js_value;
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
  GumQuickCancelLink * cancel_link = NULL;
  gboolean active;

  if (!_gum_quick_vm_is_live (vm))
  {
    if (job->has_js_value && !g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
    {
      _gum_quick_scope_enter (&scope, &vm->core);
      JS_FreeValue (vm->ctx, job->js_value);
      _gum_quick_scope_leave (&scope);
    }
    return;
  }

  core = &vm->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  g_mutex_lock (&vm->state_mutex);
  active = g_hash_table_remove (vm->promises, p);
  if (active)
  {
    resolve_fn = p->resolve_fn;
    reject_fn = p->reject_fn;
    cancel_link = p->cancel_link;
    p->resolve_fn = JS_UNDEFINED;
    p->reject_fn = JS_UNDEFINED;
    p->cancel_link = NULL;
  }
  g_mutex_unlock (&vm->state_mutex);

  if (active)
  {
    JSValue arg;

    if (job->is_resolve)
    {
      if (job->has_js_value)
        arg = job->js_value;
      else if (job->bytes != NULL)
        arg = gum_quick_bytes_to_js (ctx, job->bytes);
      else if (job->value != NULL)
        arg = gum_quick_variant_to_js (ctx, job->value);
      else
        arg = JS_UNDEFINED;

      if (JS_IsException (arg))
      {
        arg = JS_GetException (ctx);
        if (JS_IsUninitialized (arg))
          arg = JS_UNDEFINED;
        _gum_quick_scope_call_void (&scope, reject_fn, JS_UNDEFINED, 1, &arg);
      }
      else
      {
        _gum_quick_scope_call_void (&scope, resolve_fn, JS_UNDEFINED, 1, &arg);
      }
    }
    else
    {
      arg = _gum_quick_error_new (ctx,
          job->error_message != NULL ? job->error_message : "operation failed",
          core);
      if (JS_IsException (arg))
      {
        arg = JS_GetException (ctx);
        if (JS_IsUninitialized (arg))
          arg = JS_UNDEFINED;
      }
      if (cancel_link != NULL)
        arg = _gum_quick_cancel_link_resolve_error (cancel_link, ctx, core, arg);
      if (JS_IsException (arg))
      {
        arg = JS_GetException (ctx);
        if (JS_IsUninitialized (arg))
          arg = JS_UNDEFINED;
      }
      _gum_quick_scope_call_void (&scope, reject_fn, JS_UNDEFINED, 1, &arg);
    }

    if (cancel_link != NULL)
    {
      _gum_quick_cancel_link_clear (cancel_link, ctx, core);
      g_slice_free (GumQuickCancelLink, cancel_link);
    }

    JS_FreeValue (ctx, arg);
    JS_FreeValue (ctx, resolve_fn);
    JS_FreeValue (ctx, reject_fn);
    _gum_quick_core_unpin (core);
  }
  else if (job->has_js_value)
  {
    JS_FreeValue (ctx, job->js_value);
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

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = is_resolve,
      .value = value,
      .bytes = bytes,
      .error_message = (gchar *) error_message,
    };
    GMainContext * js_ctx = g_main_context_ref (vm->js_context);
    g_main_context_push_thread_default (js_ctx);
    gum_quick_promise_do_settle (vm, &stack_job);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
    g_clear_pointer (&value, g_variant_unref);
  }
  else
  {
    GumPromiseSettleJob * job = g_new0 (GumPromiseSettleJob, 1);
    job->promise = gum_quick_promise_ref (self);
    job->is_resolve = is_resolve;
    job->value = value;
    job->bytes = (bytes != NULL) ? g_bytes_ref (bytes) : NULL;
    job->error_message = g_strdup (error_message);
    _gum_quick_vm_post_job (vm, gum_quick_promise_do_settle, job,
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
      GumAbandonedPromiseEntry entry = {
        self->resolve_fn,
        self->reject_fn,
        self->cancel_link,
      };
      self->resolve_fn = JS_UNDEFINED;
      self->reject_fn = JS_UNDEFINED;
      self->cancel_link = NULL;
      if (!vm->flushed)
      {
        g_array_append_val (vm->deferred_abandoned_promises, entry);
        need_drain = TRUE;
      }
    }
    g_mutex_unlock (&vm->state_mutex);

    if (need_drain)
    {
      if (_gum_quick_vm_is_on_js_thread (vm))
        _gum_quick_vm_run_on_js_context (vm, gum_quick_drain_deferred_op, NULL);
      else
        _gum_quick_vm_post_job (vm, gum_quick_drain_deferred_op, NULL, NULL);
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
gum_quick_promise_resolve_js (GumQuickPromise * self,
                              JSValue value)
{
  GumQuickVm * vm;

  if (self == NULL)
    return;

  vm = g_weak_ref_get (&self->vm_ref);
  if (vm == NULL)
    return;

  if (!_gum_quick_vm_is_on_js_thread (vm))
  {
    g_object_unref (vm);
    g_critical ("gum_quick_promise_resolve_js() must be called on the VM JS thread");
    return;
  }

  if (!g_atomic_int_get (&vm->closed) && vm->js_context != NULL)
  {
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = TRUE,
      .has_js_value = TRUE,
      .js_value = value,
    };
    GMainContext * js_ctx = g_main_context_ref (vm->js_context);
    g_main_context_push_thread_default (js_ctx);
    gum_quick_promise_do_settle (vm, &stack_job);
    g_main_context_pop_thread_default (js_ctx);
    g_main_context_unref (js_ctx);
  }

  g_object_unref (vm);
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

/* ── Native Loadable .so Modules (4-phase Context-Aware) ─────────────────── */

#ifdef GQJS_MODULE_ABI_BUILD_VERSION
_Static_assert (GQJS_MODULE_ABI_BUILD_VERSION == GUM_QUICK_MODULE_ABI_VERSION,
    "Meson gqjs_module_abi_version must match GUM_QUICK_MODULE_ABI_VERSION");
#endif

#ifndef GQJS_SOABI
# error "GQJS_SOABI must be defined by the build system"
#endif

#ifndef GQJS_EXT_SUFFIX
# define GQJS_EXT_SUFFIX "." GQJS_SOABI ".so"
#endif

const gchar *
gum_quick_get_soabi (void)
{
  return GQJS_SOABI;
}

const gchar *
gum_quick_get_ext_suffix (void)
{
  return GQJS_EXT_SUFFIX;
}

typedef struct
{
  gchar * realpath;
  GModule * module;
  const GumQuickModuleDef * def;
} GumCachedNativeModule;

typedef struct
{
  gchar * canon_path;
  const GumQuickModuleDef * def;
} GumQuickNativeReg;

void
_gum_quick_native_reg_free (gpointer data)
{
  GumQuickNativeReg * reg = data;
  if (reg == NULL)
    return;
  g_free (reg->canon_path);
  g_free (reg);
}

static GMutex g_native_modules_mutex;
static GHashTable * g_native_modules = NULL;

static gchar *
gum_quick_canonicalize_existing_path (const gchar * path)
{
  return _gum_quick_canonicalize_path (path, TRUE);
}

static gboolean
gum_quick_path_is_within_dir (const gchar * canon_path,
                              const gchar * canon_dir)
{
  gsize dir_len;

  if (canon_path == NULL || canon_dir == NULL)
    return FALSE;

  dir_len = strlen (canon_dir);
  if (dir_len == 0)
    return FALSE;

  /* Root directory '/' contains every absolute path. */
  if (dir_len == 1 && canon_dir[0] == '/')
    return canon_path[0] == '/';

  return g_str_has_prefix (canon_path, canon_dir) &&
      canon_path[dir_len] == '/';
}

static gboolean
gum_quick_is_path_allowed_by_policy (GumQuickVm * self,
                                     const gchar * canon_path,
                                     GError ** error)
{
  GumQuickNativeModulePolicy policy;
  gboolean allowed = FALSE;

  g_mutex_lock (&self->state_mutex);
  policy = self->native_module_policy;
  if (policy == GUM_QUICK_NATIVE_MODULES_ALLOW_ALL)
  {
    allowed = TRUE;
  }
  else if (policy == GUM_QUICK_NATIVE_MODULES_ALLOWLIST)
  {
    for (guint i = 0; i < self->native_module_dirs->len; i++)
    {
      const gchar * dir = g_ptr_array_index (self->native_module_dirs, i);
      if (gum_quick_path_is_within_dir (canon_path, dir))
      {
        allowed = TRUE;
        break;
      }
    }
  }
  g_mutex_unlock (&self->state_mutex);

  if (!allowed)
  {
    if (policy == GUM_QUICK_NATIVE_MODULES_DISABLED)
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_PERMISSION_DENIED,
          "Native .so module loading is disabled for this VM");
    }
    else
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_PERMISSION_DENIED,
          "Native module '%s' is outside allowed module directories",
          canon_path);
    }
  }

  return allowed;
}

gboolean
_gum_quick_is_safe_module_subpath (const gchar * subpath)
{
  const gchar * seg;

  if (subpath == NULL || subpath[0] == '\0' || subpath[0] == '/')
    return FALSE;

  seg = subpath;
  while (*seg != '\0')
  {
    const gchar * slash = strchr (seg, '/');
    gsize slen = (slash != NULL) ? (gsize) (slash - seg) : strlen (seg);
    if (slen == 0 ||
        (slen == 1 && seg[0] == '.') ||
        (slen == 2 && seg[0] == '.' && seg[1] == '.'))
      return FALSE;
    if (slash == NULL)
      break;
    if (slash[1] == '\0')
      return FALSE;
    seg = slash + 1;
  }

  return TRUE;
}

static gchar *
gum_quick_try_native_candidate (const gchar * candidate,
                                const gchar * confine_dir)
{
  gchar * canon;

  if (candidate == NULL || !g_file_test (candidate, G_FILE_TEST_IS_REGULAR))
    return NULL;

  canon = gum_quick_canonicalize_existing_path (candidate);
  if (canon == NULL)
    return NULL;

  if (confine_dir != NULL && !gum_quick_path_is_within_dir (canon, confine_dir))
  {
    g_free (canon);
    return NULL;
  }

  return canon;
}

static gchar *
gum_quick_resolve_native_candidates (const gchar * base_path,
                                     gboolean try_lib_prefix,
                                     gboolean try_dir_index,
                                     const gchar * confine_dir)
{
  const gchar * ext_suffix = gum_quick_get_ext_suffix ();
  const gchar * suffixes[2] = { ext_suffix, ".so" };
  gchar * found = NULL;

  if (base_path == NULL || base_path[0] == '\0')
    return NULL;

  if (g_str_has_suffix (base_path, ext_suffix))
    return gum_quick_try_native_candidate (base_path, confine_dir);

  if (g_str_has_suffix (base_path, ".so"))
  {
    gsize stem_len = strlen (base_path) - 3;

    if (stem_len > 0 && base_path[stem_len - 1] != '/')
    {
      gchar * tagged = g_strdup_printf ("%.*s%s", (int) stem_len, base_path,
          ext_suffix);
      found = gum_quick_try_native_candidate (tagged, confine_dir);
      g_free (tagged);
      if (found != NULL)
        return found;
    }

    return gum_quick_try_native_candidate (base_path, confine_dir);
  }

  {
    gchar * dir = try_lib_prefix ? g_path_get_dirname (base_path) : NULL;
    gchar * base = try_lib_prefix ? g_path_get_basename (base_path) : NULL;

    for (guint i = 0; i < G_N_ELEMENTS (suffixes) && found == NULL; i++)
    {
      gchar * cand = g_strconcat (base_path, suffixes[i], NULL);
      found = gum_quick_try_native_candidate (cand, confine_dir);
      g_free (cand);

      if (found == NULL && try_lib_prefix)
      {
        gchar * lib_name = g_strconcat ("lib", base, suffixes[i], NULL);
        gchar * lib_cand = g_build_filename (dir, lib_name, NULL);
        found = gum_quick_try_native_candidate (lib_cand, confine_dir);
        g_free (lib_cand);
        g_free (lib_name);
      }
    }

    g_free (base);
    g_free (dir);
  }

  if (found == NULL && try_dir_index &&
      g_file_test (base_path, G_FILE_TEST_IS_DIR))
  {
    for (guint i = 0; i < G_N_ELEMENTS (suffixes) && found == NULL; i++)
    {
      gchar * idx = g_strconcat (base_path, "/index", suffixes[i], NULL);
      found = gum_quick_try_native_candidate (idx, confine_dir);
      g_free (idx);
    }
  }

  return found;
}

gchar *
_gum_quick_host_resolve_native_path (const gchar * candidate,
                                     gboolean try_dir_index)
{
  return gum_quick_resolve_native_candidates (candidate, FALSE, try_dir_index,
      NULL);
}

static gchar *
gum_quick_search_native_in_dirs (GumQuickVm * self,
                                 const gchar * bare_name,
                                 gboolean enforce_policy)
{
  gchar * found = NULL;
  GPtrArray * dirs_copy = NULL;
  GumQuickNativeModulePolicy policy;

  if (!_gum_quick_is_safe_module_subpath (bare_name))
    return NULL;

  /* Snapshot directories under lock so filesystem syscalls run lock-free. */
  g_mutex_lock (&self->state_mutex);
  policy = self->native_module_policy;
  if (self->native_module_dirs->len > 0)
  {
    dirs_copy = g_ptr_array_new_full (self->native_module_dirs->len, g_free);
    for (guint i = 0; i < self->native_module_dirs->len; i++)
    {
      g_ptr_array_add (dirs_copy,
          g_strdup (g_ptr_array_index (self->native_module_dirs, i)));
    }
  }
  g_mutex_unlock (&self->state_mutex);

  if (dirs_copy == NULL)
    return NULL;

  for (guint i = 0; i < dirs_copy->len && found == NULL; i++)
  {
    const gchar * dir = g_ptr_array_index (dirs_copy, i);
    const gchar * confine_dir = (enforce_policy &&
        policy != GUM_QUICK_NATIVE_MODULES_ALLOW_ALL) ? dir : NULL;
    gchar * base = g_build_filename (dir, bare_name, NULL);

    found = gum_quick_resolve_native_candidates (base, TRUE, TRUE, confine_dir);
    g_free (base);
  }
  g_ptr_array_unref (dirs_copy);

  return found;
}

static const GumQuickModuleDef *
gum_quick_open_native_module_def (const gchar * canon_path,
                                  GError ** error)
{
  GumCachedNativeModule * cached;
  GModule * module = NULL;
  gpointer sym = NULL;
  GumQuickModuleDescriptorFunc desc_fn;
  const GumQuickModuleDef * def;

  g_mutex_lock (&g_native_modules_mutex);
  if (g_native_modules == NULL)
    g_native_modules = g_hash_table_new (g_str_hash, g_str_equal);

  cached = g_hash_table_lookup (g_native_modules, canon_path);
  if (cached != NULL)
  {
    def = cached->def;
    g_mutex_unlock (&g_native_modules_mutex);
    return def;
  }
  g_mutex_unlock (&g_native_modules_mutex);

  if (!g_file_test (canon_path, G_FILE_TEST_IS_REGULAR))
  {
    g_set_error (error, GUM_ERROR, GUM_ERROR_NOT_FOUND,
        "Native module '%s' does not exist", canon_path);
    return NULL;
  }

  if (!g_module_supported ())
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_NOT_SUPPORTED,
        "Dynamic modules are not supported on this platform");
    return NULL;
  }

  module = g_module_open (canon_path,
      G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
  if (module == NULL)
  {
    const gchar * mod_err = g_module_error ();
    g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to load native module '%s': %s",
        canon_path, mod_err != NULL ? mod_err : "g_module_open failed");
    return NULL;
  }

  if (!g_module_symbol (module, GUM_QUICK_MODULE_SYMBOL, &sym) || sym == NULL)
  {
    g_module_close (module);
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_DATA,
        "Native module '%s' does not export '%s'",
        canon_path, GUM_QUICK_MODULE_SYMBOL);
    return NULL;
  }
  desc_fn = (GumQuickModuleDescriptorFunc) sym;

  def = desc_fn ();
  if (def == NULL)
  {
    g_module_close (module);
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_DATA,
        "Native module '%s' returned NULL descriptor", canon_path);
    return NULL;
  }

  if (def->abi_version != GUM_QUICK_MODULE_ABI_VERSION)
  {
    guint32 got_abi = def->abi_version;
    g_module_close (module);
    g_set_error (error, GUM_ERROR, GUM_ERROR_NOT_SUPPORTED,
        "Native module '%s' ABI version %u does not match runtime ABI %u",
        canon_path, got_abi, GUM_QUICK_MODULE_ABI_VERSION);
    return NULL;
  }

  if (def->name == NULL || def->name[0] == '\0' || def->init == NULL)
  {
    g_module_close (module);
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_DATA,
        "Native module '%s' descriptor missing required name or init",
        canon_path);
    return NULL;
  }

  {
    gboolean pin_resident = FALSE;

    g_mutex_lock (&g_native_modules_mutex);
    cached = g_hash_table_lookup (g_native_modules, canon_path);
    if (cached == NULL)
    {
      cached = g_new0 (GumCachedNativeModule, 1);
      cached->realpath = g_strdup (canon_path);
      cached->module = module;
      cached->def = def;
      g_hash_table_insert (g_native_modules, cached->realpath, cached);
      pin_resident = TRUE;
    }
    else
    {
      def = cached->def;
      g_mutex_unlock (&g_native_modules_mutex);
      g_module_close (module);
      return def;
    }
    g_mutex_unlock (&g_native_modules_mutex);

    /* Pin resident outside g_native_modules_mutex to avoid AB-BA lock order
     * with GLib's internal g_module_global_lock during .so constructors. */
    if (pin_resident)
      g_module_make_resident (module);
  }

  return def;
}

static JSValue
gum_quick_instantiate_native_module (GumQuickVm * self,
                                     JSContext * ctx,
                                     const gchar * canon_path,
                                     const GumQuickModuleDef * def,
                                     gboolean * out_fresh,
                                     GumQuickBindingEntry ** out_binding,
                                     GError ** error)
{
  JSValue * existing;
  JSValue exports;
  gpointer user_data = NULL;
  GError * init_err = NULL;
  GumQuickBindingEntry * added_binding = NULL;

  if (out_fresh != NULL)
    *out_fresh = FALSE;
  if (out_binding != NULL)
    *out_binding = NULL;

  existing = g_hash_table_lookup (self->native_module_exports, canon_path);
  if (existing != NULL)
    return JS_DupValue (ctx, *existing);

  exports = JS_NewObject (ctx);
  if (JS_IsException (exports))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to allocate exports object");
    return JS_EXCEPTION;
  }

  if (!def->init (self, ctx, exports, &user_data, &init_err))
  {
    JS_FreeValue (ctx, exports);
    if (init_err != NULL)
      g_propagate_error (error, init_err);
    else if (!JS_HasException (ctx))
      g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Native module '%s' initialization failed", def->name);
    return JS_EXCEPTION;
  }

  /* Guard against re-entrant init() having already cached canon_path. */
  existing = g_hash_table_lookup (self->native_module_exports, canon_path);
  if (existing != NULL)
  {
    if (def->flush != NULL)
      def->flush (self, ctx, user_data);
    if (def->dispose != NULL)
      def->dispose (self, ctx, user_data);
    if (def->finalize != NULL)
      def->finalize (user_data);
    JS_FreeValue (ctx, exports);
    return JS_DupValue (ctx, *existing);
  }

  if (def->flush != NULL || def->dispose != NULL ||
      def->finalize != NULL || def->has_pending_activity != NULL)
  {
    added_binding = g_new0 (GumQuickBindingEntry, 1);
    added_binding->def.name = def->name;
    added_binding->def.flush = def->flush;
    added_binding->def.dispose = def->dispose;
    added_binding->def.finalize = def->finalize;
    added_binding->def.has_pending_activity = def->has_pending_activity;
    added_binding->user_data = user_data;

    g_mutex_lock (&self->state_mutex);
    g_ptr_array_add (self->bindings, added_binding);
    g_mutex_unlock (&self->state_mutex);
  }

  {
    JSValue * stored = g_slice_new (JSValue);
    *stored = JS_DupValue (ctx, exports);
    g_hash_table_insert (self->native_module_exports, g_strdup (canon_path),
        stored);
    if (!g_hash_table_contains (self->native_module_aliases, def->name))
    {
      g_hash_table_insert (self->native_module_aliases, g_strdup (def->name),
          g_strdup (canon_path));
    }
  }

  if (out_fresh != NULL)
    *out_fresh = TRUE;
  if (out_binding != NULL)
    *out_binding = added_binding;

  return exports;
}

static void
gum_quick_rollback_native_module (GumQuickVm * self,
                                  JSContext * ctx,
                                  const gchar * canon_path,
                                  const GumQuickModuleDef * def,
                                  GumQuickBindingEntry * binding)
{
  JSValue * stored = g_hash_table_lookup (self->native_module_exports,
      canon_path);
  if (stored != NULL)
  {
    JS_FreeValue (ctx, *stored);
    g_slice_free (JSValue, stored);
    g_hash_table_remove (self->native_module_exports, canon_path);
  }

  {
    const gchar * alias_target = g_hash_table_lookup (
        self->native_module_aliases, def->name);
    if (alias_target != NULL && g_strcmp0 (alias_target, canon_path) == 0)
      g_hash_table_remove (self->native_module_aliases, def->name);
  }

  if (binding != NULL)
  {
    gboolean removed;
    g_mutex_lock (&self->state_mutex);
    removed = g_ptr_array_remove (self->bindings, binding);
    g_mutex_unlock (&self->state_mutex);
    if (removed)
    {
      if (binding->def.flush != NULL)
        binding->def.flush (self, ctx, binding->user_data);
      if (binding->def.dispose != NULL)
        binding->def.dispose (self, ctx, binding->user_data);
      _gum_quick_binding_entry_free (binding);
    }
  }
}

static int
gum_quick_native_module_js_init (JSContext * ctx,
                                 JSModuleDef * m)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickVm * vm = (core != NULL) ? core->vm : NULL;
  GumQuickNativeReg * reg;
  GError * err = NULL;
  gboolean fresh = FALSE;
  GumQuickBindingEntry * binding = NULL;
  JSValue exports;

  if (vm == NULL)
  {
    JS_ThrowInternalError (ctx, "VM unavailable for native module init");
    return -1;
  }

  reg = g_hash_table_lookup (vm->native_module_defs, m);
  if (reg == NULL)
  {
    JS_ThrowInternalError (ctx, "Native module descriptor missing");
    return -1;
  }

  exports = gum_quick_instantiate_native_module (vm, ctx, reg->canon_path,
      reg->def, &fresh, &binding, &err);
  if (JS_IsException (exports))
  {
    if (!JS_HasException (ctx))
      _gum_quick_throw_error (ctx, &err);
    else
      g_clear_error (&err);
    return -1;
  }

  if (reg->def->export_names != NULL)
  {
    for (const gchar * const * p = reg->def->export_names; *p != NULL; p++)
    {
      JSValue prop;

      if (g_strcmp0 (*p, "default") == 0)
        continue;

      prop = JS_GetPropertyStr (ctx, exports, *p);
      if (JS_IsException (prop))
        goto export_fail;

      if (JS_SetModuleExport (ctx, m, *p, prop) < 0)
        goto export_fail;
    }
  }

  if (JS_SetModuleExport (ctx, m, "default", exports) < 0)
  {
    if (fresh)
      gum_quick_rollback_native_module (vm, ctx, reg->canon_path, reg->def,
          binding);
    return -1;
  }

  return 0;

export_fail:
  JS_FreeValue (ctx, exports);
  if (fresh)
    gum_quick_rollback_native_module (vm, ctx, reg->canon_path, reg->def,
        binding);
  return -1;
}

gchar *
_gum_quick_host_resolve_native_specifier (GumQuickVm * self,
                                          const gchar * base_name,
                                          const gchar * specifier)
{
  const gchar * preloaded;

  (void) base_name;

  if (self == NULL || specifier == NULL || specifier[0] == '\0')
    return NULL;

  /* C-host preloaded modules can be imported by their module name directly. */
  preloaded = g_hash_table_lookup (self->native_module_aliases, specifier);
  if (preloaded != NULL)
    return g_strdup (preloaded);

  if (g_path_is_absolute (specifier) && g_str_has_suffix (specifier, ".so"))
  {
    gchar * canon = _gum_quick_host_resolve_native_path (specifier, FALSE);
    return (canon != NULL) ? canon : g_strdup (specifier);
  }

  /* Bare module names/subpaths search configured native_module_dirs when policy allows. */
  if (_gum_quick_is_safe_module_subpath (specifier))
  {
    GumQuickNativeModulePolicy policy;
    g_mutex_lock (&self->state_mutex);
    policy = self->native_module_policy;
    g_mutex_unlock (&self->state_mutex);

    if (policy != GUM_QUICK_NATIVE_MODULES_DISABLED)
      return gum_quick_search_native_in_dirs (self, specifier, TRUE);
  }

  return NULL;
}

gboolean
_gum_quick_host_is_preloaded_native (GumQuickVm * self,
                                     const gchar * module_name)
{
  if (self == NULL || module_name == NULL)
    return FALSE;
  return g_hash_table_contains (self->native_module_exports, module_name);
}

JSModuleDef *
_gum_quick_host_load_native_esm (GumQuickVm * self,
                                 JSContext * ctx,
                                 const gchar * module_name)
{
  gchar * canon = NULL;
  const GumQuickModuleDef * def;
  GError * err = NULL;
  JSModuleDef * m;
  GumQuickNativeReg * reg;
  gboolean is_preloaded;

  canon = gum_quick_canonicalize_existing_path (module_name);
  if (canon == NULL)
  {
    _gum_quick_throw (ctx, "could not load native module '%s': file not found",
        module_name);
    return NULL;
  }

  is_preloaded = g_hash_table_contains (self->native_module_exports, canon);
  if (!is_preloaded && !gum_quick_is_path_allowed_by_policy (self, canon, &err))
  {
    g_free (canon);
    _gum_quick_throw_error (ctx, &err);
    return NULL;
  }

  def = gum_quick_open_native_module_def (canon, &err);
  if (def == NULL)
  {
    g_free (canon);
    _gum_quick_throw_error (ctx, &err);
    return NULL;
  }

  m = JS_NewCModule (ctx, module_name, gum_quick_native_module_js_init);
  if (m == NULL)
  {
    g_free (canon);
    return NULL;
  }

  if (JS_AddModuleExport (ctx, m, "default") < 0)
  {
    g_free (canon);
    return NULL;
  }

  if (def->export_names != NULL)
  {
    for (const gchar * const * p = def->export_names; *p != NULL; p++)
    {
      if (g_strcmp0 (*p, "default") == 0)
        continue;
      if (JS_AddModuleExport (ctx, m, *p) < 0)
      {
        g_free (canon);
        return NULL;
      }
    }
  }

  reg = g_new0 (GumQuickNativeReg, 1);
  reg->canon_path = canon;
  reg->def = def;
  g_hash_table_insert (self->native_module_defs, m, reg);

  return m;
}

void
gum_quick_vm_set_native_module_policy (GumQuickVm * self,
                                       GumQuickNativeModulePolicy policy)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));

  g_mutex_lock (&self->state_mutex);
  self->native_module_policy = policy;
  g_mutex_unlock (&self->state_mutex);
}

static gchar *
gum_quick_canonicalize_dir_with_parents (const gchar * dir_path)
{
  gchar * canon = gum_quick_canonicalize_existing_path (dir_path);
  gchar * abs_path;
  gchar * cur;
  GPtrArray * tail_parts;

  if (canon != NULL)
    return canon;

  /* Resolve symlinked ancestors even when the leaf allowlist directory does not yet exist. */
  abs_path = g_canonicalize_filename (dir_path, NULL);
  cur = g_strdup (abs_path);
  tail_parts = g_ptr_array_new_with_free_func (g_free);

  while (cur != NULL && cur[0] != '\0' && g_strcmp0 (cur, "/") != 0)
  {
    gchar * resolved = gum_quick_canonicalize_existing_path (cur);
    if (resolved != NULL)
    {
      GString * out = g_string_new (resolved);
      g_free (resolved);
      for (gint i = (gint) tail_parts->len - 1; i >= 0; i--)
      {
        if (out->len == 0 || out->str[out->len - 1] != '/')
          g_string_append_c (out, '/');
        g_string_append (out, g_ptr_array_index (tail_parts, (guint) i));
      }
      g_ptr_array_unref (tail_parts);
      g_free (cur);
      g_free (abs_path);
      return g_string_free (out, FALSE);
    }

    g_ptr_array_add (tail_parts, g_path_get_basename (cur));
    {
      gchar * parent = g_path_get_dirname (cur);
      if (g_strcmp0 (parent, cur) == 0)
      {
        g_free (parent);
        break;
      }
      g_free (cur);
      cur = parent;
    }
  }

  g_ptr_array_unref (tail_parts);
  g_free (cur);
  return abs_path;
}

void
gum_quick_vm_add_native_module_dir (GumQuickVm * self,
                                    const gchar * dir_path)
{
  gchar * canon;

  g_return_if_fail (GUM_IS_QUICK_VM (self));
  if (dir_path == NULL || dir_path[0] == '\0')
    return;

  canon = gum_quick_canonicalize_dir_with_parents (dir_path);

  g_mutex_lock (&self->state_mutex);
  gboolean dup = FALSE;
  for (guint i = 0; i < self->native_module_dirs->len; i++)
  {
    if (g_strcmp0 (g_ptr_array_index (self->native_module_dirs, i), canon) == 0)
    {
      dup = TRUE;
      break;
    }
  }
  if (!dup)
    g_ptr_array_add (self->native_module_dirs, canon);
  else
    g_free (canon);
  g_mutex_unlock (&self->state_mutex);
}

typedef struct
{
  const gchar * path;
  const gchar * global_name;
  gboolean ok;
  GError * error;
} GumLoadNativeOp;

static void
gum_quick_vm_do_load_native_module (GumQuickVm * self,
                                    gpointer data)
{
  GumLoadNativeOp * op = data;
  gchar * canon = NULL;
  const GumQuickModuleDef * def;
  GumQuickCore * core;
  GumQuickScope scope;
  JSValue exports;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  if (_gum_quick_is_safe_module_subpath (op->path))
    canon = gum_quick_search_native_in_dirs (self, op->path, FALSE);
  if (canon == NULL)
    canon = _gum_quick_host_resolve_native_path (op->path, TRUE);
  if (canon == NULL && g_file_test (op->path, G_FILE_TEST_IS_REGULAR))
    canon = gum_quick_canonicalize_existing_path (op->path);
  if (canon == NULL)
  {
    g_set_error (&op->error, GUM_ERROR, GUM_ERROR_NOT_FOUND,
        "Native module '%s' does not exist", op->path);
    op->ok = FALSE;
    return;
  }

  def = gum_quick_open_native_module_def (canon, &op->error);
  if (def == NULL)
  {
    g_free (canon);
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);

  exports = gum_quick_instantiate_native_module (self, core->ctx, canon, def,
      NULL, NULL, &op->error);
  if (JS_IsException (exports))
  {
    if (JS_HasException (core->ctx))
    {
      JSValue exc = JS_GetException (core->ctx);
      if (op->error == NULL)
        _gum_quick_set_error_from_exception (core->ctx, exc, &op->error);
      JS_FreeValue (core->ctx, exc);
    }
    if (op->error == NULL)
    {
      g_set_error (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
          "Native module '%s' initialization failed", def->name);
    }
    op->ok = FALSE;
  }
  else
  {
    if (op->global_name != NULL && op->global_name[0] != '\0')
    {
      JSValue global_obj = JS_GetGlobalObject (core->ctx);
      if (JS_DefinePropertyValueStr (core->ctx, global_obj, op->global_name,
          JS_DupValue (core->ctx, exports), JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (core->ctx, JS_GetException (core->ctx));
      }
      JS_FreeValue (core->ctx, global_obj);
    }
    JS_FreeValue (core->ctx, exports);
    op->ok = TRUE;
  }

  _gum_quick_scope_leave (&scope);
  g_free (canon);
}

gboolean
gum_quick_vm_load_native_module (GumQuickVm * self,
                                 const gchar * path,
                                 const gchar * global_name,
                                 GError ** error)
{
  GumLoadNativeOp op = { .path = path, .global_name = global_name };

  if (!GUM_IS_QUICK_VM (self) || path == NULL || path[0] == '\0')
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "Invalid VM or native module path");
    return FALSE;
  }

  if (!_gum_quick_vm_is_live (self) ||
      !_gum_quick_vm_run_sync (self, gum_quick_vm_do_load_native_module, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!op.ok)
  {
    g_propagate_error (error, op.error);
    return FALSE;
  }

  return TRUE;
}

