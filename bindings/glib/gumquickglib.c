/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

void
_gum_quick_glib_init (GumQuickGlib * self,
                      JSValue ns,
                      GumQuickCore * core)
{
  self->core = core;
  _gum_quick_core_set_module_data (core, "glib", self);

  _gum_quick_process_init (self, ns, core);
  _gum_quick_system_init (self, ns, core);
  _gum_quick_path_init (self, ns, core);
  _gum_quick_encoding_init (self, ns, core);
  _gum_quick_key_file_init (self, ns, core);
  _gum_quick_xml_init (self, ns, core);
}

void
_gum_quick_glib_flush (GumQuickGlib * self)
{
  (void) self;
}

void
_gum_quick_glib_dispose (GumQuickGlib * self)
{
  (void) self;
}

void
_gum_quick_glib_finalize (GumQuickGlib * self)
{
  g_clear_pointer (&self->process_name, g_free);
}

JSValue
_gum_quick_define_namespace (JSContext * ctx,
                             JSValue ns,
                             const gchar * name,
                             const JSCFunctionListEntry * entries,
                             int count)
{
  JSValue obj = JS_NewObject (ctx);
  if (JS_IsException (obj))
    return JS_EXCEPTION;
  JS_SetPropertyFunctionList (ctx, obj, entries, count);
  if (JS_DefinePropertyValueStr (ctx, ns, name, JS_DupValue (ctx, obj),
      JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }
  return obj;
}

JSValue
_gum_quick_strv_to_js_array (JSContext * ctx,
                             const gchar * const * strv,
                             gssize length)
{
  JSValue arr = JS_NewArray (ctx);
  if (JS_IsException (arr) || strv == NULL)
    return arr;

  if (length < 0)
  {
    for (guint32 i = 0; strv[i] != NULL; i++)
    {
      JSValue s = JS_NewString (ctx, strv[i]);
      if (JS_IsException (s) ||
          JS_DefinePropertyValueUint32 (ctx, arr, i, s, JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, arr);
        return JS_EXCEPTION;
      }
    }
  }
  else
  {
    for (gssize i = 0; i < length; i++)
    {
      JSValue s = JS_NewString (ctx, strv[i]);
      if (JS_IsException (s) ||
          JS_DefinePropertyValueUint32 (ctx, arr, (uint32_t) i, s,
              JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, arr);
        return JS_EXCEPTION;
      }
    }
  }
  return arr;
}
