/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — C host extension bridge (FuncDef, BindingDef, Call, Callback, Promise)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm-priv.h"

#include "gumquickasync.h"
#include "gumquickmacros.h"
#include "gumquickvalue.h"

#include <gmodule.h>
#include <stdarg.h>
#include <string.h>

typedef struct
{
  JSClassID class_id;
  JSValue ctor;
} GumQuickClassReg;

static void gum_quick_host_entry_finalize (JSRuntime * rt, JSValue val);
static void gum_quick_host_opaque_finalizer (JSRuntime * rt, JSValue val);
static JSValue gum_quick_vm_host_ctor_call (JSContext * ctx,
    JSValueConst func_obj, JSValueConst this_val, int argc,
    JSValueConst * argv, int flags);
static JSValue gum_quick_vm_new_constructor_internal (GumQuickVm * self,
    const gchar * name, GumQuickFunc ctor, gint length, JSValueConst proto,
    gpointer user_data);
static JSValue gum_quick_call_new_instance_internal (GumQuickCall * call,
    JSClassID class_id);

static const JSClassDef gum_quick_host_ctor_def =
{
  .class_name = "GumQuickHostCtor",
  .finalizer = gum_quick_host_entry_finalize,
  .call = gum_quick_vm_host_ctor_call,
};

static void
gum_quick_host_opaque_finalizer (JSRuntime * rt,
                                 JSValue val)
{
  GumQuickCore * core = JS_GetRuntimeOpaque (rt);
  JSClassID class_id = JS_GetClassID (val);
  gpointer opaque = JS_GetOpaque (val, class_id);

  if (opaque == NULL)
    return;

  JS_SetOpaque (val, NULL);

  if (core != NULL && core->vm != NULL && core->vm->classes_by_id != NULL &&
      class_id < core->vm->classes_by_id->len)
  {
    GDestroyNotify destroy = (GDestroyNotify) g_ptr_array_index (
        core->vm->classes_by_id, class_id);
    if (destroy != NULL)
      destroy (opaque);
  }
}

void
_gum_quick_host_register_classes (JSRuntime * rt,
                                  JSContext * ctx,
                                  JSValue global_obj,
                                  GumQuickVm * self)
{
  JSValue func_proto;

  (void) global_obj;

  JS_NewClassID (rt, &self->host_ctor_class);
  JS_NewClass (rt, self->host_ctor_class, &gum_quick_host_ctor_def);
  func_proto = JS_GetFunctionProto (ctx);
  if (JS_IsObject (func_proto))
    JS_SetClassProto (ctx, self->host_ctor_class, func_proto);
  else
    JS_FreeValue (ctx, func_proto);
}

void
_gum_quick_host_flush_state (GumQuickVm * self)
{
  JSContext * ctx = self->ctx;
  GArray * cb_vals = NULL;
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

  g_mutex_unlock (&self->state_mutex);

  if (cb_vals != NULL)
  {
    for (guint i = 0; i < cb_vals->len; i++)
      JS_FreeValue (ctx, g_array_index (cb_vals, JSValue, i));
    g_array_unref (cb_vals);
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

  if (self->class_defs != NULL)
  {
    GHashTableIter citer;
    gpointer val;
    g_hash_table_iter_init (&citer, self->class_defs);
    while (g_hash_table_iter_next (&citer, NULL, &val))
    {
      GumQuickClassReg * reg = val;
      JS_FreeValue (ctx, reg->ctor);
      g_slice_free (GumQuickClassReg, reg);
    }
    g_hash_table_remove_all (self->class_defs);
  }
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
  GumQuickCallFrame frame;
  JSValue result;

  _gum_quick_args_init (&qargs, ctx, argc, argv, core);

  frame.pub.vm = entry->vm;
  frame.pub.ctx = ctx;
  frame.pub.this_val = this_val;
  frame.pub.argc = argc;
  frame.pub.argv = argv;
  frame.args = &qargs;

  result = entry->func (&frame.pub, entry->user_data);

  _gum_quick_args_destroy (&qargs);

  if (JS_IsException (result) &&
      (entry->flags & GUM_QUICK_FUNC_FLAG_ASYNC) != 0)
  {
    return _gum_quick_promise_reject_current_exception (ctx);
  }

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
                         void * opaque)
{
  GumQuickHostEntry * entry = opaque;

  (void) magic;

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
  GumQuickVm * vm = (core != NULL) ? core->vm : NULL;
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

static void
gum_quick_host_entry_closure_free (void * opaque)
{
  if (opaque != NULL)
    gum_quick_host_entry_free (opaque);
}

static JSValue
gum_quick_vm_make_func_val (GumQuickVm * self,
                            JSContext * ctx,
                            const gchar * name,
                            GumQuickFunc func,
                            gint length,
                            guint16 flags,
                            gpointer user_data)
{
  GumQuickHostEntry * e;

  e = g_new0 (GumQuickHostEntry, 1);
  e->vm = self;
  e->name = g_strdup (name);
  e->func = func;
  e->user_data = user_data;
  e->flags = flags;

  return _gum_quick_new_c_closure (ctx, gum_quick_vm_trampoline, name,
      gum_quick_host_entry_closure_free, length, 0, e);
}

static JSAtom
gum_quick_name_to_atom (JSContext * ctx,
                        GumQuickCore * core,
                        const gchar * name)
{
  gsize len;

  if (name == NULL)
    return JS_ATOM_NULL;

  len = strlen (name);
  if (len > 9 && g_str_has_prefix (name, "[Symbol.") && name[len - 1] == ']')
  {
    const gchar * sym_start = name + 8;
    gsize sym_len = len - 9;

    if (core != NULL)
    {
      if (sym_len == 7 && memcmp (sym_start, "dispose", 7) == 0 &&
          core->sym_dispose_atom != JS_ATOM_NULL)
        return JS_DupAtom (ctx, core->sym_dispose_atom);
      if (sym_len == 12 && memcmp (sym_start, "asyncDispose", 12) == 0 &&
          core->sym_async_dispose_atom != JS_ATOM_NULL)
        return JS_DupAtom (ctx, core->sym_async_dispose_atom);
    }

    {
      gchar * sym_name = g_strndup (sym_start, sym_len);
      JSValue global = JS_GetGlobalObject (ctx);
      JSValue sym_ctor = JS_GetPropertyStr (ctx, global, "Symbol");
      JSValue sym_val = JS_UNDEFINED;
      JSAtom atom = JS_ATOM_NULL;

      JS_FreeValue (ctx, global);
      if (JS_IsObject (sym_ctor))
        sym_val = JS_GetPropertyStr (ctx, sym_ctor, sym_name);
      if (JS_IsSymbol (sym_val))
        atom = JS_ValueToAtom (ctx, sym_val);

      JS_FreeValue (ctx, sym_val);
      JS_FreeValue (ctx, sym_ctor);
      g_free (sym_name);

      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      if (atom != JS_ATOM_NULL)
        return atom;
    }
  }

  return JS_NewAtom (ctx, name);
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
    JSAtom atom;

    if (f->func == NULL)
      continue;

    wrapper = gum_quick_vm_make_func_val (self, ctx, f->name, f->func,
        f->length, f->flags, user_data);
    if (JS_IsException (wrapper))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
      continue;
    }
    atom = gum_quick_name_to_atom (ctx, &self->core, f->name);
    if (atom == JS_ATOM_NULL)
    {
      JS_FreeValue (ctx, wrapper);
      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      continue;
    }
    if (JS_DefinePropertyValue (ctx, target, atom, wrapper, JS_PROP_C_W_E) < 0 &&
        JS_HasException (ctx))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeAtom (ctx, atom);
  }
}

static void
gum_quick_vm_define_props_locked (GumQuickVm * self,
                                  JSContext * ctx,
                                  JSValue target,
                                  const GumQuickPropDef * props,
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

  for (const GumQuickPropDef * p = props; p->name != NULL; p++)
  {
    JSValue getter = JS_UNDEFINED;
    JSValue setter = JS_UNDEFINED;
    JSAtom atom;
    int flags = JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE;

    if (p->getter == NULL && p->setter == NULL)
      continue;

    if (p->getter != NULL)
    {
      gchar * gname = g_strconcat ("get ", p->name, NULL);
      getter = gum_quick_vm_make_func_val (self, ctx, gname, p->getter, 0,
          GUM_QUICK_FUNC_FLAG_NONE, user_data);
      g_free (gname);
      if (JS_IsException (getter))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
        continue;
      }
      flags |= JS_PROP_HAS_GET;
    }

    if (p->setter != NULL)
    {
      gchar * sname = g_strconcat ("set ", p->name, NULL);
      setter = gum_quick_vm_make_func_val (self, ctx, sname, p->setter, 1,
          GUM_QUICK_FUNC_FLAG_NONE, user_data);
      g_free (sname);
      if (JS_IsException (setter))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
        JS_FreeValue (ctx, getter);
        continue;
      }
      flags |= JS_PROP_HAS_SET;
    }

    atom = gum_quick_name_to_atom (ctx, &self->core, p->name);
    if (atom == JS_ATOM_NULL)
    {
      JS_FreeValue (ctx, getter);
      JS_FreeValue (ctx, setter);
      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      continue;
    }

    if (JS_DefinePropertyGetSet (ctx, target, atom, getter, setter, flags) < 0 &&
        JS_HasException (ctx))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeAtom (ctx, atom);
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
    { name, func, (gint16) length, GUM_QUICK_FUNC_FLAG_NONE },
    GUM_QUICK_FUNC_END,
  };
  gum_quick_vm_register_module (self, NULL, defs, user_data, destroy);
}

void
gum_quick_vm_define_props (GumQuickVm * self,
                           JSValueConst target,
                           const GumQuickPropDef * props,
                           gpointer user_data,
                           GDestroyNotify destroy)
{
  GumQuickCore * core;

  if (!GUM_IS_QUICK_VM (self) || props == NULL ||
      !_gum_quick_vm_is_live_in_scope (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return;
  }
  core = &self->core;
  gum_quick_vm_define_props_locked (self, core->ctx, (JSValue) target, props,
      user_data, destroy);
}

JSClassID
_gum_quick_vm_lookup_class_id (GumQuickVm * self,
                               const GumQuickClassDef * cls)
{
  GumQuickClassReg * reg;

  if (self == NULL || cls == NULL || self->class_defs == NULL)
    return 0;

  reg = g_hash_table_lookup (self->class_defs, cls);
  return (reg != NULL) ? reg->class_id : 0;
}

static JSValue
gum_quick_illegal_ctor (GumQuickCall * call,
                        gpointer user_data)
{
  const GumQuickClassDef * cls = user_data;
  return gum_quick_call_throw_type (call, "'%s' cannot be constructed directly",
      (cls != NULL && cls->name != NULL) ? cls->name : "class");
}

static JSValue
gum_quick_auto_sync_close (GumQuickCall * call,
                           gpointer user_data)
{
  const GumQuickClassDef * cls = user_data;
  GumQuickResource * res = NULL;
  GError * error = NULL;

  if (!gum_quick_call_unwrap_resource (call, cls, FALSE, &res, NULL))
    return JS_EXCEPTION;

  if (!gum_quick_resource_close_sync (res, &error))
    return gum_quick_call_throw_error (call, &error);

  return JS_UNDEFINED;
}

static JSValue
gum_quick_auto_async_close (GumQuickCall * call,
                            gpointer user_data)
{
  const GumQuickClassDef * cls = user_data;
  GumQuickResource * res = NULL;

  if (!gum_quick_call_unwrap_resource (call, cls, FALSE, &res, NULL))
    return JS_EXCEPTION;

  return gum_quick_call_close_resource_async (call, res, JS_UNDEFINED);
}

static JSClassID
gum_quick_vm_register_class_internal (GumQuickVm * self,
                                      const GumQuickClassDef * cls,
                                      JSValueConst target,
                                      gpointer user_data,
                                      GDestroyNotify destroy)
{
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickClassReg * existing;
  JSClassID class_id = 0;
  JSValue proto = JS_UNDEFINED;
  JSValue ctor;
  JSClassDef js_def = { 0, };
  GumQuickClassReg * reg;

  if (!GUM_IS_QUICK_VM (self) || cls == NULL || cls->name == NULL ||
      !_gum_quick_vm_is_live_in_scope (self))
  {
    if (destroy != NULL)
      destroy (user_data);
    return 0;
  }

  core = &self->core;
  ctx = core->ctx;

  existing = g_hash_table_lookup (self->class_defs, cls);
  if (existing != NULL)
  {
    if (destroy != NULL)
      destroy (user_data);
    if (JS_IsObject (target))
    {
      if (JS_DefinePropertyValueStr (ctx, (JSValue) target, cls->name,
          JS_DupValue (ctx, existing->ctor), JS_PROP_C_W_E) < 0 &&
          JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
    }
    return existing->class_id;
  }

  js_def.class_name = cls->name;
  if (cls->resource_ops != NULL)
  {
    js_def.finalizer = _gum_quick_resource_finalizer;
  }
  else if (cls->opaque_destroy != NULL)
  {
    js_def.finalizer = gum_quick_host_opaque_finalizer;
    js_def.gc_mark = cls->gc_mark;
  }
  else
  {
    js_def.finalizer = cls->finalizer;
    js_def.gc_mark = cls->gc_mark;
  }

  if (cls->parent != NULL)
  {
    JSClassID parent_id = gum_quick_vm_register_class_internal (self,
        cls->parent, JS_UNDEFINED, user_data, NULL);
    JSValue parent_proto;

    if (parent_id == 0)
    {
      if (destroy != NULL)
        destroy (user_data);
      return 0;
    }

    parent_proto = JS_GetClassProto (ctx, parent_id);
    _gum_quick_create_subclass (ctx, &js_def, parent_id, parent_proto, core,
        &class_id, &proto);
    JS_FreeValue (ctx, parent_proto);
  }
  else
  {
    _gum_quick_create_class (ctx, &js_def, core, &class_id, &proto);
  }

  if (cls->resource_ops == NULL && cls->opaque_destroy != NULL)
  {
    if (self->classes_by_id->len <= class_id)
      g_ptr_array_set_size (self->classes_by_id, class_id + 1);
    g_ptr_array_index (self->classes_by_id, class_id) =
        (gpointer) cls->opaque_destroy;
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

  if (cls->methods != NULL)
    gum_quick_vm_define_funcs_locked (self, ctx, proto, cls->methods,
        user_data, NULL);
  if (cls->props != NULL)
    gum_quick_vm_define_props_locked (self, ctx, proto, cls->props,
        user_data, NULL);

  if (cls->resource_ops != NULL)
  {
    if ((cls->flags & GUM_QUICK_CLASS_FLAG_AUTO_ASYNC_CLOSE) != 0)
    {
      JSValue fn = gum_quick_vm_make_func_val (self, ctx, "close",
          gum_quick_auto_async_close, 0, GUM_QUICK_FUNC_FLAG_ASYNC,
          (gpointer) cls);
      if (!JS_IsException (fn))
      {
        if (core->sym_async_dispose_atom != JS_ATOM_NULL)
        {
          if (JS_DefinePropertyValue (ctx, proto, core->sym_async_dispose_atom,
              JS_DupValue (ctx, fn),
              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 &&
              JS_HasException (ctx))
            JS_FreeValue (ctx, JS_GetException (ctx));
        }
        if (JS_DefinePropertyValueStr (ctx, proto, "close", fn,
            JS_PROP_C_W_E) < 0 && JS_HasException (ctx))
          JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
    }
    else if ((cls->flags & GUM_QUICK_CLASS_FLAG_AUTO_SYNC_CLOSE) != 0)
    {
      JSValue fn = gum_quick_vm_make_func_val (self, ctx, "close",
          gum_quick_auto_sync_close, 0, GUM_QUICK_FUNC_FLAG_NONE,
          (gpointer) cls);
      if (!JS_IsException (fn))
      {
        if (core->sym_dispose_atom != JS_ATOM_NULL)
        {
          if (JS_DefinePropertyValue (ctx, proto, core->sym_dispose_atom,
              JS_DupValue (ctx, fn),
              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 &&
              JS_HasException (ctx))
            JS_FreeValue (ctx, JS_GetException (ctx));
        }
        if (JS_DefinePropertyValueStr (ctx, proto, "close", fn,
            JS_PROP_C_W_E) < 0 && JS_HasException (ctx))
          JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
    }
    else
    {
      gboolean is_async = (cls->resource_ops->close_async != NULL);
      JSAtom sym_atom = is_async ? core->sym_async_dispose_atom
                                 : core->sym_dispose_atom;
      if (sym_atom != JS_ATOM_NULL)
      {
        JSPropertyDescriptor desc;
        int has_own = JS_GetOwnProperty (ctx, &desc, proto, sym_atom);
        if (has_own > 0)
        {
          JS_FreeValue (ctx, desc.value);
          JS_FreeValue (ctx, desc.getter);
          JS_FreeValue (ctx, desc.setter);
        }
        else if (has_own < 0)
        {
          if (JS_HasException (ctx))
            JS_FreeValue (ctx, JS_GetException (ctx));
        }
        else
        {
          JSValue fn = gum_quick_vm_make_func_val (self, ctx,
              is_async ? "[Symbol.asyncDispose]" : "[Symbol.dispose]",
              is_async ? gum_quick_auto_async_close : gum_quick_auto_sync_close,
              0,
              is_async ? GUM_QUICK_FUNC_FLAG_ASYNC : GUM_QUICK_FUNC_FLAG_NONE,
              (gpointer) cls);
          if (!JS_IsException (fn))
          {
            if (JS_DefinePropertyValue (ctx, proto, sym_atom, fn,
                JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 &&
                JS_HasException (ctx))
              JS_FreeValue (ctx, JS_GetException (ctx));
          }
          else
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
        }
      }
    }
  }

  if (cls->ctor != NULL)
  {
    ctor = gum_quick_vm_new_constructor_internal (self, cls->name, cls->ctor,
        cls->ctor_length, proto, user_data);
  }
  else
  {
    ctor = gum_quick_vm_new_constructor_internal (self, cls->name,
        gum_quick_illegal_ctor, 0, proto, (gpointer) cls);
  }

  if (JS_IsException (ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return 0;
  }

  if (cls->static_funcs != NULL)
    gum_quick_vm_define_funcs_locked (self, ctx, ctor, cls->static_funcs,
        user_data, NULL);
  if (cls->static_props != NULL)
    gum_quick_vm_define_props_locked (self, ctx, ctor, cls->static_props,
        user_data, NULL);

  reg = g_slice_new (GumQuickClassReg);
  reg->class_id = class_id;
  reg->ctor = JS_DupValue (ctx, ctor);
  g_hash_table_insert (self->class_defs, (gpointer) cls, reg);

  if (JS_IsObject (target))
  {
    if (JS_DefinePropertyValueStr (ctx, (JSValue) target, cls->name, ctor,
        JS_PROP_C_W_E) < 0 && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  else
  {
    JS_FreeValue (ctx, ctor);
  }

  return class_id;
}

gboolean
gum_quick_vm_register_class (GumQuickVm * self,
                             const GumQuickClassDef * cls,
                             JSValueConst target,
                             gpointer user_data,
                             GDestroyNotify destroy)
{
  return gum_quick_vm_register_class_internal (self, cls, target, user_data,
      destroy) != 0;
}

static JSValue
gum_quick_resource_attach_for_class (GumQuickVm * vm,
                                     JSValue obj,
                                     const GumQuickClassDef * cls,
                                     gpointer handle,
                                     GumQuickResource * parent,
                                     GumQuickResource ** out_res)
{
  GumQuickResource * res;

  if (JS_IsException (obj))
  {
    if (cls->resource_ops != NULL && cls->resource_ops->destroy != NULL)
      cls->resource_ops->destroy (handle);
    return JS_EXCEPTION;
  }

  res = _gum_quick_resource_new (&vm->core, obj, handle, cls->resource_ops,
      parent, cls->resource_flags);
  if (out_res != NULL)
    *out_res = res;
  return obj;
}

JSValue
gum_quick_call_new_resource (GumQuickCall * call,
                             const GumQuickClassDef * cls,
                             gpointer handle,
                             GumQuickResource * parent,
                             GumQuickResource ** out_res)
{
  JSClassID class_id;
  JSValue obj;

  if (out_res != NULL)
    *out_res = NULL;

  if (call == NULL || call->vm == NULL || cls == NULL ||
      cls->resource_ops == NULL)
  {
    if (cls != NULL && cls->resource_ops != NULL &&
        cls->resource_ops->destroy != NULL)
      cls->resource_ops->destroy (handle);
    if (call != NULL && call->ctx != NULL)
      return gum_quick_throw_type (call->ctx, "invalid resource class");
    return JS_EXCEPTION;
  }

  class_id = _gum_quick_vm_lookup_class_id (call->vm, cls);
  if (class_id == 0)
  {
    if (cls->resource_ops->destroy != NULL)
      cls->resource_ops->destroy (handle);
    return gum_quick_throw (call->ctx,
        "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
  }

  obj = gum_quick_call_new_instance_internal (call, class_id);
  return gum_quick_resource_attach_for_class (call->vm, obj, cls, handle,
      parent, out_res);
}

JSValue
gum_quick_resource_wrap (GumQuickVm * vm,
                         const GumQuickClassDef * cls,
                         gpointer handle,
                         GumQuickResource * parent,
                         GumQuickResource ** out_res)
{
  JSClassID class_id;
  JSValue obj;

  if (out_res != NULL)
    *out_res = NULL;

  if (!GUM_IS_QUICK_VM (vm) || vm->ctx == NULL || cls == NULL ||
      cls->resource_ops == NULL)
  {
    if (cls != NULL && cls->resource_ops != NULL &&
        cls->resource_ops->destroy != NULL)
      cls->resource_ops->destroy (handle);
    if (GUM_IS_QUICK_VM (vm) && vm->ctx != NULL)
      return gum_quick_throw_type (vm->ctx, "invalid resource class");
    return JS_EXCEPTION;
  }

  class_id = _gum_quick_vm_lookup_class_id (vm, cls);
  if (class_id == 0)
  {
    if (cls->resource_ops->destroy != NULL)
      cls->resource_ops->destroy (handle);
    return gum_quick_throw (vm->ctx,
        "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
  }

  obj = JS_NewObjectClass (vm->ctx, class_id);
  return gum_quick_resource_attach_for_class (vm, obj, cls, handle,
      parent, out_res);
}

JSValue
gum_quick_call_new_object (GumQuickCall * call,
                           const GumQuickClassDef * cls,
                           gpointer opaque)
{
  JSClassID class_id;
  JSValue obj;

  if (call == NULL || call->vm == NULL || cls == NULL ||
      cls->resource_ops != NULL)
  {
    if (cls != NULL && cls->resource_ops == NULL &&
        cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    if (call != NULL && call->ctx != NULL)
      return gum_quick_throw_type (call->ctx, "invalid opaque object class");
    return JS_EXCEPTION;
  }

  class_id = _gum_quick_vm_lookup_class_id (call->vm, cls);
  if (class_id == 0)
  {
    if (cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    return gum_quick_throw (call->ctx,
        "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
  }

  obj = gum_quick_call_new_instance_internal (call, class_id);
  if (JS_IsException (obj))
  {
    if (cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    return JS_EXCEPTION;
  }

  JS_SetOpaque (obj, opaque);
  return obj;
}

JSValue
gum_quick_object_wrap (GumQuickVm * vm,
                       const GumQuickClassDef * cls,
                       gpointer opaque)
{
  JSClassID class_id;
  JSValue obj;

  if (!GUM_IS_QUICK_VM (vm) || vm->ctx == NULL || cls == NULL ||
      cls->resource_ops != NULL)
  {
    if (cls != NULL && cls->resource_ops == NULL &&
        cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    if (GUM_IS_QUICK_VM (vm) && vm->ctx != NULL)
      return gum_quick_throw_type (vm->ctx, "invalid opaque object class");
    return JS_EXCEPTION;
  }

  class_id = _gum_quick_vm_lookup_class_id (vm, cls);
  if (class_id == 0)
  {
    if (cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    return gum_quick_throw (vm->ctx,
        "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
  }

  obj = JS_NewObjectClass (vm->ctx, class_id);
  if (JS_IsException (obj))
  {
    if (cls->opaque_destroy != NULL && opaque != NULL)
      cls->opaque_destroy (opaque);
    return JS_EXCEPTION;
  }

  JS_SetOpaque (obj, opaque);
  return obj;
}

gboolean
gum_quick_object_unwrap (GumQuickVm * vm,
                         JSValueConst val,
                         const GumQuickClassDef * cls,
                         gpointer * out_opaque)
{
  JSClassID class_id;

  g_return_val_if_fail (GUM_IS_QUICK_VM (vm) && cls != NULL &&
      out_opaque != NULL, FALSE);

  if (!_gum_quick_vm_is_in_scope (vm))
    return FALSE;

  if (cls->resource_ops != NULL)
  {
    gum_quick_throw_type (vm->ctx,
        "class '%s' is a managed resource; use gum_quick_resource_unwrap()",
        cls->name != NULL ? cls->name : "<unnamed>");
    return FALSE;
  }

  class_id = _gum_quick_vm_lookup_class_id (vm, cls);
  if (class_id == 0)
  {
    gum_quick_throw_type (vm->ctx, "class '%s' is not registered on this VM",
        cls->name != NULL ? cls->name : "<unnamed>");
    return FALSE;
  }

  return _gum_quick_unwrap (vm->ctx, (JSValue) val, class_id, &vm->core,
      out_opaque);
}

gboolean
gum_quick_call_unwrap_object (GumQuickCall * call,
                              const GumQuickClassDef * cls,
                              gpointer * out_opaque)
{
  g_return_val_if_fail (call != NULL && call->vm != NULL && cls != NULL &&
      out_opaque != NULL, FALSE);

  return gum_quick_object_unwrap (call->vm, call->this_val, cls, out_opaque);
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

static JSValue
gum_quick_vm_new_constructor_internal (GumQuickVm * self,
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

static JSValue
gum_quick_call_new_instance_internal (GumQuickCall * call,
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


/* ── Unified GumJS Call Primitives (backed by gumquickvalue.c) ───────────── */

gboolean
gum_quick_call_parse_args (GumQuickCall * call,
                         const gchar * format,
                         ...)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  va_list ap;
  gboolean ok;

  g_return_val_if_fail (qargs != NULL, FALSE);

  va_start (ap, format);
  ok = _gum_quick_args_parse_va (qargs, format, ap);
  va_end (ap);

  return ok;
}

GBytes *
gum_quick_call_steal_bytes (GumQuickCall * call,
                          GBytes * bytes)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  g_return_val_if_fail (qargs != NULL, bytes);
  return _gum_quick_args_steal_bytes (qargs, bytes);
}

GVariant *
gum_quick_call_steal_variant (GumQuickCall * call,
                            GVariant * variant)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  g_return_val_if_fail (qargs != NULL, variant);
  return _gum_quick_args_steal_variant (qargs, variant);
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
  cb->vm_anchor = _gum_quick_vm_anchor_ref (call->vm->anchor);
  cb->func = JS_DupValue (call->ctx, func);

  g_mutex_lock (&call->vm->state_mutex);
  g_hash_table_add (call->vm->callbacks, cb);
  g_mutex_unlock (&call->vm->state_mutex);

  return cb;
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
gum_quick_call_throw_type (GumQuickCall * call,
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

  res = gum_quick_throw_type (call->ctx, "%s", msg);
  g_free (msg);
  return res;
}

JSValue
gum_quick_call_throw_range (GumQuickCall * call,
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

  res = gum_quick_throw_range (call->ctx, "%s", msg);
  g_free (msg);
  return res;
}

JSValue
gum_quick_call_throw_error (GumQuickCall * call,
                          GError ** error)
{
  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);
  return gum_quick_throw_error (call->ctx, error);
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

  (void) data;

  g_mutex_lock (&vm->state_mutex);
  if (vm->deferred_free_vals->len > 0)
  {
    vals_to_free = vm->deferred_free_vals;
    vm->deferred_free_vals = g_array_new (FALSE, FALSE, sizeof (JSValue));
  }
  g_mutex_unlock (&vm->state_mutex);

  if (vals_to_free == NULL)
    return;

  if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);
    for (guint i = 0; i < vals_to_free->len; i++)
      JS_FreeValue (core->ctx, g_array_index (vals_to_free, JSValue, i));
    _gum_quick_scope_leave (&scope);
  }

  g_clear_pointer (&vals_to_free, g_array_unref);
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

  GumQuickVm * vm = _gum_quick_vm_anchor_get (self->vm_anchor);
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

    gum_quick_vm_unref (vm);
  }

  g_clear_pointer (&self->vm_anchor, _gum_quick_vm_anchor_unref);
  g_free (self);
}

gboolean
gum_quick_callback_is_valid (GumQuickCallback * self)
{
  GumQuickVm * vm;
  gboolean valid = FALSE;

  if (self == NULL)
    return FALSE;

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm != NULL)
  {
    g_mutex_lock (&vm->state_mutex);
    valid = _gum_quick_vm_is_live (vm) &&
        g_hash_table_contains (vm->callbacks, self);
    g_mutex_unlock (&vm->state_mutex);
    gum_quick_vm_unref (vm);
  }
  return valid;
}

gboolean
gum_quick_callback_call (GumQuickCallback * self,
                         GVariant * args,
                         GVariant ** out_result,
                         GError ** error)
{
  GumQuickVm * vm;
  gboolean ok;

  if (out_result != NULL)
    *out_result = NULL;

  if (self == NULL)
  {
    if (args != NULL)
    {
      g_variant_ref_sink (args);
      g_variant_unref (args);
    }
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "callback is NULL");
    return FALSE;
  }

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL)
  {
    if (args != NULL)
    {
      g_variant_ref_sink (args);
      g_variant_unref (args);
    }
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "JS callback VM has been closed");
    return FALSE;
  }

  ok = _gum_quick_vm_call_internal (vm, NULL, self, args, out_result, error);
  gum_quick_vm_unref (vm);
  return ok;
}

gboolean
gum_quick_callback_call_va (GumQuickCallback * self,
                            GVariant ** out_result,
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

  return gum_quick_callback_call (self, args, out_result, error);
}

void
gum_quick_callback_call_async (GumQuickCallback * self,
                             GVariant * args,
                             GumQuickAsyncCallReady callback,
                             gpointer user_data,
                             GDestroyNotify destroy)
{
  GumQuickVm * vm;

  if (self == NULL)
  {
    GError * err = g_error_new_literal (GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "callback is NULL");
    if (args != NULL)
    {
      g_variant_ref_sink (args);
      g_variant_unref (args);
    }
    _gum_quick_deliver_async_fields (g_main_context_ref_thread_default (),
        callback, user_data, destroy, NULL, err);
    return;
  }

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  _gum_quick_vm_call_async_internal (vm, NULL, self, args, callback, user_data,
      destroy);
  g_clear_pointer (&vm, gum_quick_vm_unref);
}

/* ── Native Loadable .so Modules (4-phase Context-Aware) ─────────────────── */

#ifdef GQJS_MODULE_ABI_BUILD_VERSION
_Static_assert (GQJS_MODULE_ABI_BUILD_VERSION == GUM_QUICK_MODULE_ABI_VERSION,
    "Meson gqjs_module_abi_version must match GUM_QUICK_MODULE_ABI_VERSION");
#endif
G_STATIC_ASSERT (QJS_VERSION_MAJOR == 0 && QJS_VERSION_MINOR == 19);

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

gboolean
_gum_quick_path_is_within_dir (const gchar * canon_path,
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
      if (_gum_quick_path_is_within_dir (canon_path, dir))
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

  if (subpath == NULL || subpath[0] == '\0' || subpath[0] == '/' ||
      strchr (subpath, '\\') != NULL)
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

gboolean
_gum_quick_is_native_module_path (const gchar * path)
{
  const gchar * slash;
  const gchar * base;
  const gchar * p;

  if (path == NULL || path[0] == '\0')
    return FALSE;

  if (g_str_has_suffix (path, ".so"))
    return TRUE;

  slash = strrchr (path, '/');
  base = (slash != NULL) ? slash + 1 : path;
  p = strstr (base, ".so.");
  while (p != NULL)
  {
    const gchar * ver = p + 4;
    if (*ver != '\0')
    {
      gboolean valid = TRUE;
      gboolean prev_dot = TRUE;
      for (const gchar * c = ver; *c != '\0'; c++)
      {
        if (*c == '.')
        {
          if (prev_dot)
          {
            valid = FALSE;
            break;
          }
          prev_dot = TRUE;
        }
        else if (g_ascii_isdigit (*c))
        {
          prev_dot = FALSE;
        }
        else
        {
          valid = FALSE;
          break;
        }
      }
      if (valid && !prev_dot)
        return TRUE;
    }
    p = strstr (p + 1, ".so.");
  }

  return FALSE;
}

gboolean
_gum_quick_host_allows_native_modules (GumQuickVm * self)
{
  GumQuickNativeModulePolicy policy;

  if (self == NULL)
    return FALSE;

  g_mutex_lock (&self->state_mutex);
  policy = self->native_module_policy;
  g_mutex_unlock (&self->state_mutex);

  return policy != GUM_QUICK_NATIVE_MODULES_DISABLED;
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

  if (confine_dir != NULL && !_gum_quick_path_is_within_dir (canon, confine_dir))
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

  if (_gum_quick_is_native_module_path (base_path))
    return gum_quick_try_native_candidate (base_path, confine_dir);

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

  if (def->name == NULL || def->name[0] == '\0' ||
      (def->init == NULL && def->funcs == NULL && def->classes == NULL))
  {
    g_module_close (module);
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_DATA,
        "Native module '%s' descriptor missing required name or exports/init",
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

  if (def->init != NULL && !def->init (self, ctx, exports, &user_data, &init_err))
  {
    JS_FreeValue (ctx, exports);
    if (init_err != NULL)
      g_propagate_error (error, init_err);
    else if (!JS_HasException (ctx))
      g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Native module '%s' initialization failed", def->name);
    return JS_EXCEPTION;
  }

  /* Guard against re-entrant init() having already cached canon_path.
   * Keep the duplicate binding tracked so dispose/finalize wait for VM teardown
   * stages 3/4 (after JS_FreeRuntime & active_activity_queries == 0). */
  existing = g_hash_table_lookup (self->native_module_exports, canon_path);
  if (existing != NULL)
  {
    if (def->flush != NULL || def->dispose != NULL ||
        def->finalize != NULL || def->has_pending_activity != NULL)
    {
      GumQuickBindingEntry * dup_binding = g_new0 (GumQuickBindingEntry, 1);
      dup_binding->def.name = def->name;
      dup_binding->def.flush = def->flush;
      dup_binding->def.dispose = def->dispose;
      dup_binding->def.finalize = def->finalize;
      dup_binding->def.has_pending_activity = def->has_pending_activity;
      dup_binding->user_data = user_data;
      dup_binding->flushed = TRUE;

      g_mutex_lock (&self->state_mutex);
      g_ptr_array_add (self->bindings, dup_binding);
      g_mutex_unlock (&self->state_mutex);

      if (def->flush != NULL)
        def->flush (self, ctx, user_data);
    }
    JS_FreeValue (ctx, exports);
    return JS_DupValue (ctx, *existing);
  }

  /* Track binding BEFORE registering declarative classes so user_data is never
   * leaked if a class registration fails (disposed/finalized at VM stages 3/4). */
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

  /* Materialize declarative classes and functions onto @exports. */
  if (def->classes != NULL)
  {
    for (const GumQuickClassDef * const * c = def->classes; *c != NULL; c++)
    {
      if (!gum_quick_vm_register_class (self, *c, exports, user_data, NULL))
      {
        JS_FreeValue (ctx, exports);
        if (added_binding != NULL)
        {
          g_mutex_lock (&self->state_mutex);
          added_binding->flushed = TRUE;
          g_mutex_unlock (&self->state_mutex);
          if (def->flush != NULL)
            def->flush (self, ctx, user_data);
        }
        g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
            "Native module '%s' failed to register class '%s'",
            def->name, (*c)->name != NULL ? (*c)->name : "<unnamed>");
        return JS_EXCEPTION;
      }
    }
  }
  if (def->funcs != NULL)
    gum_quick_vm_define_funcs_locked (self, ctx, exports, def->funcs,
        user_data, NULL);

  {
    JSValue * stored = g_slice_new (JSValue);
    *stored = JS_DupValue (ctx, exports);
    g_hash_table_insert (self->native_module_exports, g_strdup (canon_path),
        stored);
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

  /* Leave @binding registered in self->bindings so dispose() and finalize()
   * run safely in VM teardown stages 3/4 after active_activity_queries == 0
   * and JS_FreeRuntime() (avoids UAF on leaked closures or worker probes). */
  if (binding != NULL)
  {
    void (* flush_fn) (GumQuickVm *, JSContext *, gpointer) = NULL;
    gpointer ud = NULL;

    g_mutex_lock (&self->state_mutex);
    if (!binding->flushed)
    {
      binding->flushed = TRUE;
      flush_fn = binding->def.flush;
      ud = binding->user_data;
    }
    g_mutex_unlock (&self->state_mutex);

    if (flush_fn != NULL)
      flush_fn (self, ctx, ud);
  }
}

static void
gum_quick_collect_module_export_names (const GumQuickModuleDef * def,
                                       GPtrArray * out_names)
{
  GHashTable * seen = g_hash_table_new (g_str_hash, g_str_equal);

  g_hash_table_add (seen, (gpointer) "default");

  if (def->funcs != NULL)
  {
    for (const GumQuickFuncDef * f = def->funcs; f->name != NULL; f++)
    {
      if (f->func != NULL && !g_hash_table_contains (seen, f->name))
      {
        g_hash_table_add (seen, (gpointer) f->name);
        g_ptr_array_add (out_names, (gpointer) f->name);
      }
    }
  }

  if (def->classes != NULL)
  {
    for (const GumQuickClassDef * const * c = def->classes; *c != NULL; c++)
    {
      if ((*c)->name != NULL && !g_hash_table_contains (seen, (*c)->name))
      {
        g_hash_table_add (seen, (gpointer) (*c)->name);
        g_ptr_array_add (out_names, (gpointer) (*c)->name);
      }
    }
  }

  if (def->extra_exports != NULL)
  {
    for (const gchar * const * p = def->extra_exports; *p != NULL; p++)
    {
      if (!g_hash_table_contains (seen, *p))
      {
        g_hash_table_add (seen, (gpointer) *p);
        g_ptr_array_add (out_names, (gpointer) *p);
      }
    }
  }

  g_hash_table_unref (seen);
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
  GPtrArray * names;

  if (vm == NULL)
  {
    JS_ThrowPlainError (ctx, "VM unavailable for native module init");
    return -1;
  }

  reg = g_hash_table_lookup (vm->native_module_defs, m);
  if (reg == NULL)
  {
    JS_ThrowPlainError (ctx, "Native module descriptor missing");
    return -1;
  }

  exports = gum_quick_instantiate_native_module (vm, ctx, reg->canon_path,
      reg->def, &fresh, &binding, &err);
  if (JS_IsException (exports))
  {
    if (!JS_HasException (ctx))
      gum_quick_throw_error (ctx, &err);
    else
      g_clear_error (&err);
    return -1;
  }

  names = g_ptr_array_new ();
  gum_quick_collect_module_export_names (reg->def, names);

  for (guint i = 0; i < names->len; i++)
  {
    const gchar * name = g_ptr_array_index (names, i);
    JSValue prop = JS_GetPropertyStr (ctx, exports, name);
    if (JS_IsException (prop))
    {
      g_ptr_array_unref (names);
      goto export_fail;
    }

    if (JS_SetModuleExport (ctx, m, name, prop) < 0)
    {
      g_ptr_array_unref (names);
      goto export_fail;
    }
  }
  g_ptr_array_unref (names);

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

  if (!_gum_quick_host_allows_native_modules (self))
    return NULL;

  if (g_path_is_absolute (specifier) &&
      _gum_quick_is_native_module_path (specifier))
  {
    gchar * canon = _gum_quick_host_resolve_native_path (specifier, FALSE);
    return (canon != NULL) ? canon : g_strdup (specifier);
  }

  /* Bare module names/subpaths search configured native_module_dirs when policy allows. */
  if (_gum_quick_is_safe_module_subpath (specifier))
    return gum_quick_search_native_in_dirs (self, specifier, TRUE);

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
    gum_quick_throw (ctx, "could not load native module '%s': file not found",
        module_name);
    return NULL;
  }

  is_preloaded = g_hash_table_contains (self->native_module_exports, canon);
  if (!is_preloaded && !gum_quick_is_path_allowed_by_policy (self, canon, &err))
  {
    g_free (canon);
    gum_quick_throw_error (ctx, &err);
    return NULL;
  }

  def = gum_quick_open_native_module_def (canon, &err);
  if (def == NULL)
  {
    g_free (canon);
    gum_quick_throw_error (ctx, &err);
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

  {
    GPtrArray * names = g_ptr_array_new ();
    gum_quick_collect_module_export_names (def, names);
    for (guint i = 0; i < names->len; i++)
    {
      const gchar * ename = g_ptr_array_index (names, i);
      if (JS_AddModuleExport (ctx, m, ename) < 0)
      {
        g_ptr_array_unref (names);
        g_free (canon);
        return NULL;
      }
    }
    g_ptr_array_unref (names);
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

struct _GumQuickModuleDirAlias
{
  gchar * prefix;
  gsize prefix_len;
  gchar * dir_path;
};

void
_gum_quick_module_dir_alias_free (gpointer data)
{
  GumQuickModuleDirAlias * alias = data;
  if (alias == NULL)
    return;
  g_free (alias->prefix);
  g_free (alias->dir_path);
  g_free (alias);
}

static gchar *
gum_quick_normalize_module_alias_prefix (const gchar * prefix)
{
  gsize trim_len;
  const gchar * seg;
  const gchar * end;

  if (prefix == NULL || prefix[0] == '\0')
    return NULL;

  trim_len = strlen (prefix);
  while (trim_len > 0 && prefix[trim_len - 1] == '/')
    trim_len--;
  if (trim_len == 0)
    return NULL;

  if (prefix[0] == '/' || prefix[0] == '.')
    return NULL;

  for (gsize i = 0; i < trim_len; i++)
  {
    guchar c = (guchar) prefix[i];
    if (c <= 0x20 || c == 0x7f || c == '\\' || c == ':')
      return NULL;
    if (c == '/' && i + 1 < trim_len && prefix[i + 1] == '/')
      return NULL;
  }

  seg = prefix;
  end = prefix + trim_len;
  while (seg < end)
  {
    const gchar * slash = memchr (seg, '/', (gsize) (end - seg));
    gsize slen = (slash != NULL) ? (gsize) (slash - seg) : (gsize) (end - seg);
    if (slen == 0 ||
        (slen == 1 && seg[0] == '.') ||
        (slen == 2 && seg[0] == '.' && seg[1] == '.'))
      return NULL;
    if (slash == NULL)
      break;
    seg = slash + 1;
  }

  /* Reject reserved built-in "gumqjs/" namespace so aliases are never silently shadowed. */
  if ((trim_len == 6 && strncmp (prefix, "gumqjs", 6) == 0) ||
      (trim_len > 6 && strncmp (prefix, "gumqjs/", 7) == 0))
    return NULL;

  return g_strdup_printf ("%.*s/", (int) trim_len, prefix);
}

gboolean
gum_quick_vm_add_module_dir_alias (GumQuickVm * self,
                                   const gchar * prefix,
                                   const gchar * dir_path)
{
  gchar * norm_prefix;
  gsize norm_len;
  gchar * canon_dir;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self), FALSE);
  if (dir_path == NULL || dir_path[0] == '\0')
    return FALSE;
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
    return FALSE;

  norm_prefix = gum_quick_normalize_module_alias_prefix (prefix);
  if (norm_prefix == NULL)
    return FALSE;
  norm_len = strlen (norm_prefix);

  canon_dir = gum_quick_canonicalize_dir_with_parents (dir_path);
  if (canon_dir == NULL)
  {
    g_free (norm_prefix);
    return FALSE;
  }

  g_mutex_lock (&self->state_mutex);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    g_mutex_unlock (&self->state_mutex);
    g_free (norm_prefix);
    g_free (canon_dir);
    return FALSE;
  }

  for (guint i = 0; i < self->module_dir_aliases->len; i++)
  {
    GumQuickModuleDirAlias * existing = g_ptr_array_index (
        self->module_dir_aliases, i);
    if (strcmp (existing->prefix, norm_prefix) == 0)
    {
      g_free (existing->dir_path);
      existing->dir_path = canon_dir;
      g_free (norm_prefix);
      g_mutex_unlock (&self->state_mutex);
      return TRUE;
    }
  }

  /* Keep descending prefix_len order so linear scan performs longest-prefix match. */
  {
    GumQuickModuleDirAlias * entry = g_new0 (GumQuickModuleDirAlias, 1);
    guint insert_pos = self->module_dir_aliases->len;

    entry->prefix = norm_prefix;
    entry->prefix_len = norm_len;
    entry->dir_path = canon_dir;

    for (guint i = 0; i < self->module_dir_aliases->len; i++)
    {
      GumQuickModuleDirAlias * existing = g_ptr_array_index (
          self->module_dir_aliases, i);
      if (existing->prefix_len < norm_len)
      {
        insert_pos = i;
        break;
      }
    }
    g_ptr_array_insert (self->module_dir_aliases, (gint) insert_pos, entry);
  }
  g_mutex_unlock (&self->state_mutex);
  return TRUE;
}

gboolean
_gum_quick_host_lookup_module_dir_alias (GumQuickVm * self,
                                         const gchar * specifier,
                                         gchar ** out_dir,
                                         const gchar ** out_subpath)
{
  if (self == NULL || specifier == NULL || out_dir == NULL || out_subpath == NULL)
    return FALSE;

  g_mutex_lock (&self->state_mutex);
  for (guint i = 0; i < self->module_dir_aliases->len; i++)
  {
    GumQuickModuleDirAlias * alias = g_ptr_array_index (
        self->module_dir_aliases, i);
    if (g_str_has_prefix (specifier, alias->prefix))
    {
      *out_dir = g_strdup (alias->dir_path);
      *out_subpath = specifier + alias->prefix_len;
      g_mutex_unlock (&self->state_mutex);
      return TRUE;
    }
  }
  g_mutex_unlock (&self->state_mutex);
  return FALSE;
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
    gboolean def_ok = TRUE;

    /* Register bare-name alias only for explicit C-host preloaded modules so
     * relative JS imports of .so files never pollute global bare specifiers. */
    if (!g_hash_table_contains (self->native_module_aliases, def->name))
    {
      g_hash_table_insert (self->native_module_aliases, g_strdup (def->name),
          g_strdup (canon));
    }

    if (op->global_name != NULL && op->global_name[0] != '\0')
    {
      JSValue global_obj = JS_GetGlobalObject (core->ctx);
      if (JS_DefinePropertyValueStr (core->ctx, global_obj, op->global_name,
          JS_DupValue (core->ctx, exports),
          JS_PROP_C_W_E | JS_PROP_THROW) < 0)
      {
        JSValue exc = JS_GetException (core->ctx);
        _gum_quick_set_error_from_exception (core->ctx, exc, &op->error);
        JS_FreeValue (core->ctx, exc);
        def_ok = FALSE;
      }
      JS_FreeValue (core->ctx, global_obj);
    }
    JS_FreeValue (core->ctx, exports);
    op->ok = def_ok;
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

