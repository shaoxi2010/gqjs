/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — C host extension bridge (FuncDef, BindingDef, Call, Callback, Promise)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm-priv.h"

#include "gumquickvalue.h"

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

void
_gum_quick_host_dispose_bindings (GumQuickVm * self)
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
                            JSValue parent_proto,
                            JSClassID * out_class_id,
                            JSValue * out_proto)
{
  GumQuickCore * core;

  g_return_if_fail (GUM_IS_QUICK_VM (self) && _gum_quick_vm_is_live_in_scope (self));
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
      !_gum_quick_vm_is_live_in_scope (self))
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
      _gum_quick_vm_is_live_in_scope (self) && name != NULL && ctor != NULL,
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
      _gum_quick_vm_is_live_in_scope (self), FALSE);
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
      if (_gum_quick_vm_is_on_js_thread (vm))
        gum_quick_drain_deferred_op (vm, NULL);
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

  if (!_gum_quick_vm_is_live (vm))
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

  if (_gum_quick_vm_is_on_js_thread (vm))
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
      if (_gum_quick_vm_is_on_js_thread (vm))
        gum_quick_drain_deferred_op (vm, NULL);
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

