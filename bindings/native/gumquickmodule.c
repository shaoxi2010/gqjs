/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickmodule.h"

#include "gumquickmacros.h"

GUMJS_DECLARE_FUNCTION (gumjs_module_load)
GUMJS_DECLARE_FUNCTION (gumjs_module_find_global_export_by_name)
GUMJS_DECLARE_CONSTRUCTOR (gumjs_module_construct)
GUMJS_DECLARE_FINALIZER (gumjs_module_finalize)
GUMJS_DECLARE_GETTER (gumjs_module_get_name)
GUMJS_DECLARE_GETTER (gumjs_module_get_path)
GUMJS_DECLARE_FUNCTION (gumjs_module_find_export_by_name)

static const JSClassDef gumjs_module_def =
{
  .class_name = "Module",
  .finalizer = gumjs_module_finalize,
};

static const JSCFunctionListEntry gumjs_module_static_entries[] =
{
  JS_CFUNC_DEF ("load", 1, gumjs_module_load),
  JS_CFUNC_DEF ("findGlobalExportByName", 1,
      gumjs_module_find_global_export_by_name),
};

static const JSCFunctionListEntry gumjs_module_entries[] =
{
  JS_CGETSET_DEF ("name", gumjs_module_get_name, NULL),
  JS_CGETSET_DEF ("path", gumjs_module_get_path, NULL),
  JS_CFUNC_DEF ("findExportByName", 1, gumjs_module_find_export_by_name),
};

void
_gum_quick_module_init (GumQuickModule * self,
                        JSValue ns,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;

  _gum_quick_core_store_module_data (core, "module", self);

  _gum_quick_create_class (ctx, &gumjs_module_def, core, &self->module_class,
      &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_module_construct,
      gumjs_module_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_module_static_entries,
      G_N_ELEMENTS (gumjs_module_static_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_module_entries,
      G_N_ELEMENTS (gumjs_module_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_module_def.class_name, ctor,
      JS_PROP_C_W_E);
}

void
_gum_quick_module_dispose (GumQuickModule * self)
{
  (void) self;
}

void
_gum_quick_module_finalize (GumQuickModule * self)
{
  (void) self;
}

static JSValue
gum_quick_module_new_take_handle (JSContext * ctx,
                                  GumModule * module,
                                  GumQuickModule * parent)
{
  JSValue wrapper = JS_NewObjectClass (ctx, parent->module_class);
  if (JS_IsException (wrapper))
  {
    g_object_unref (module);
    return JS_EXCEPTION;
  }
  JS_SetOpaque (wrapper, module);
  return wrapper;
}

static GumQuickModule *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "module");
}

static gboolean
gum_quick_module_get (JSContext * ctx,
                      JSValueConst val,
                      GumQuickCore * core,
                      GumModule ** module)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->module_class, core, (gpointer *) module);
}

GUMJS_DEFINE_FUNCTION (gumjs_module_load)
{
  GumModule * module;
  const gchar * name;
  GumQuickScope scope = GUM_QUICK_SCOPE_INIT (core);
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;

  _gum_quick_scope_suspend (&scope);
  module = gum_module_load (name, &error);
  _gum_quick_scope_resume (&scope);

  if (error != NULL)
    return _gum_quick_throw_error (ctx, &error);

  return gum_quick_module_new_take_handle (ctx, module,
      gumjs_get_parent_module (core));
}

GUMJS_DEFINE_FUNCTION (gumjs_module_find_global_export_by_name)
{
  const gchar * symbol_name;
  GumQuickScope scope = GUM_QUICK_SCOPE_INIT (core);
  GumAddress address;

  if (!_gum_quick_args_parse (args, "s", &symbol_name))
    return JS_EXCEPTION;

  _gum_quick_scope_suspend (&scope);
  address = gum_module_find_global_export_by_name (symbol_name);
  _gum_quick_scope_resume (&scope);

  if (address == 0)
    return JS_NULL;

  return _gum_quick_native_pointer_new (ctx, GSIZE_TO_POINTER (address), core);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_module_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FINALIZER (gumjs_module_finalize)
{
  GumModule * m = JS_GetOpaque (val, gumjs_get_parent_module (core)->module_class);
  g_clear_object (&m);
}

GUMJS_DEFINE_GETTER (gumjs_module_get_name)
{
  GumModule * self;
  if (!gum_quick_module_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  return JS_NewString (ctx, gum_module_get_name (self));
}

GUMJS_DEFINE_GETTER (gumjs_module_get_path)
{
  GumModule * self;
  if (!gum_quick_module_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  return JS_NewString (ctx, gum_module_get_path (self));
}

GUMJS_DEFINE_FUNCTION (gumjs_module_find_export_by_name)
{
  GumModule * self;
  const gchar * symbol_name;
  GumAddress address;

  if (!gum_quick_module_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &symbol_name))
    return JS_EXCEPTION;

  address = gum_module_find_export_by_name (self, symbol_name);
  if (address == 0)
    return JS_NULL;

  return _gum_quick_native_pointer_new (ctx, GSIZE_TO_POINTER (address), core);
}
