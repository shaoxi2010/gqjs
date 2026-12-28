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
  _gum_quick_core_store_module_data (core, "glib", self);
  _gum_quick_object_manager_init (&self->objects, self, core);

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
  _gum_quick_signal_flush (self);
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_glib_dispose (GumQuickGlib * self)
{
  _gum_quick_signal_flush (self);
}

void
_gum_quick_glib_finalize (GumQuickGlib * self)
{
  _gum_quick_signal_finalize (self);
  _gum_quick_object_manager_free (&self->objects);
}

gboolean
_gum_quick_glib_has_pending_activity (GumQuickGlib * self)
{
  return _gum_quick_signal_has_pending_activity (self);
}

gboolean
_gum_quick_glib_has_signal_handler (GumQuickGlib * self,
                                    gint signum,
                                    guint * out_dispatch_count)
{
  return _gum_quick_signal_has_handler (self, signum, out_dispatch_count);
}

gint
_gum_quick_glib_signal_slot_index (gint signum)
{
  return _gum_quick_signal_slot_index (signum);
}

void
_gum_quick_glib_set_external_signal (GumQuickGlib * self,
                                     gint signum,
                                     gboolean external)
{
  _gum_quick_signal_set_external (self, signum, external);
}

void
_gum_quick_glib_sync_signal_source (GumQuickGlib * self,
                                    gint signum)
{
  _gum_quick_signal_sync_source (self, signum);
}

gboolean
_gum_quick_glib_dispatch_signal (GumQuickGlib * self,
                                 gint signum)
{
  return _gum_quick_signal_dispatch (self, signum);
}

JSValue
_gum_quick_define_namespace (JSContext * ctx,
                             JSValue ns,
                             const gchar * name,
                             const JSCFunctionListEntry * entries,
                             int count)
{
  JSValue obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, entries, count);
  JS_DefinePropertyValueStr (ctx, ns, name, JS_DupValue (ctx, obj),
      JS_PROP_C_W_E);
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
