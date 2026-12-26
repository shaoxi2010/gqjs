/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

GUMJS_DECLARE_FUNCTION (gumjs_system_get_host_name)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_user_name)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_real_name)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_cpu_count)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_os_info)
GUMJS_DECLARE_FUNCTION (gumjs_system_which)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_monotonic_time)
GUMJS_DECLARE_FUNCTION (gumjs_system_get_real_time)
GUMJS_DECLARE_FUNCTION (gumjs_system_format_size)

static const JSCFunctionListEntry gumjs_system_entries[] =
{
  JS_CFUNC_DEF ("getHostName", 0, gumjs_system_get_host_name),
  JS_CFUNC_DEF ("getUserName", 0, gumjs_system_get_user_name),
  JS_CFUNC_DEF ("getRealName", 0, gumjs_system_get_real_name),
  JS_CFUNC_DEF ("getCpuCount", 0, gumjs_system_get_cpu_count),
  JS_CFUNC_DEF ("getOsInfo", 1, gumjs_system_get_os_info),
  JS_CFUNC_DEF ("which", 1, gumjs_system_which),
  JS_CFUNC_DEF ("getMonotonicTime", 0, gumjs_system_get_monotonic_time),
  JS_CFUNC_DEF ("getRealTime", 0, gumjs_system_get_real_time),
  JS_CFUNC_DEF ("formatSize", 1, gumjs_system_format_size),
};

void
_gum_quick_system_init (GumQuickGlib * self,
                        JSValue ns,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj = _gum_quick_define_namespace (ctx, ns, "System",
      gumjs_system_entries, G_N_ELEMENTS (gumjs_system_entries));

  (void) self;
  JS_FreeValue (ctx, obj);
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_host_name)
{
  return JS_NewString (ctx, g_get_host_name ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_user_name)
{
  return JS_NewString (ctx, g_get_user_name ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_real_name)
{
  return JS_NewString (ctx, g_get_real_name ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_cpu_count)
{
  return JS_NewUint32 (ctx, g_get_num_processors ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_os_info)
{
  const gchar * key;
  gchar * val;
  JSValue res;
  if (!_gum_quick_args_parse (args, "s", &key))
    return JS_EXCEPTION;
  val = g_get_os_info (key);
  if (val == NULL)
    return JS_NULL;
  res = JS_NewString (ctx, val);
  g_free (val);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_system_which)
{
  const gchar * program;
  gchar * found;
  JSValue res;
  if (!_gum_quick_args_parse (args, "s", &program))
    return JS_EXCEPTION;
  found = g_find_program_in_path (program);
  if (found == NULL)
    return JS_NULL;
  res = JS_NewString (ctx, found);
  g_free (found);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_monotonic_time)
{
  return JS_NewInt64 (ctx, g_get_monotonic_time ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_get_real_time)
{
  return JS_NewInt64 (ctx, g_get_real_time ());
}

GUMJS_DEFINE_FUNCTION (gumjs_system_format_size)
{
  guint64 size;
  gchar * formatted;
  JSValue res;
  if (!_gum_quick_args_parse (args, "Q", &size))
    return JS_EXCEPTION;
  formatted = g_format_size (size);
  res = JS_NewString (ctx, formatted);
  g_free (formatted);
  return res;
}
