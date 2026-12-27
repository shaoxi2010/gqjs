/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <string.h>

GUMJS_DECLARE_FUNCTION (gumjs_path_join)
GUMJS_DECLARE_FUNCTION (gumjs_path_basename)
GUMJS_DECLARE_FUNCTION (gumjs_path_dirname)
GUMJS_DECLARE_FUNCTION (gumjs_path_is_absolute)
GUMJS_DECLARE_FUNCTION (gumjs_path_canonicalize)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_home_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_tmp_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_user_config_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_user_data_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_user_cache_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_user_runtime_dir)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_system_config_dirs)
GUMJS_DECLARE_FUNCTION (gumjs_path_get_system_data_dirs)

static const JSCFunctionListEntry gumjs_path_entries[] =
{
  JS_CFUNC_DEF ("join", 1, gumjs_path_join),
  JS_CFUNC_DEF ("basename", 1, gumjs_path_basename),
  JS_CFUNC_DEF ("dirname", 1, gumjs_path_dirname),
  JS_CFUNC_DEF ("isAbsolute", 1, gumjs_path_is_absolute),
  JS_CFUNC_DEF ("canonicalize", 1, gumjs_path_canonicalize),
  JS_CFUNC_DEF ("getHomeDir", 0, gumjs_path_get_home_dir),
  JS_CFUNC_DEF ("getTmpDir", 0, gumjs_path_get_tmp_dir),
  JS_CFUNC_DEF ("getUserConfigDir", 0, gumjs_path_get_user_config_dir),
  JS_CFUNC_DEF ("getUserDataDir", 0, gumjs_path_get_user_data_dir),
  JS_CFUNC_DEF ("getUserCacheDir", 0, gumjs_path_get_user_cache_dir),
  JS_CFUNC_DEF ("getUserRuntimeDir", 0, gumjs_path_get_user_runtime_dir),
  JS_CFUNC_DEF ("getSystemConfigDirs", 0, gumjs_path_get_system_config_dirs),
  JS_CFUNC_DEF ("getSystemDataDirs", 0, gumjs_path_get_system_data_dirs),
};

void
_gum_quick_path_init (GumQuickGlib * self,
                      JSValue ns,
                      GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj = _gum_quick_define_namespace (ctx, ns, "Path",
      gumjs_path_entries, G_N_ELEMENTS (gumjs_path_entries));

  (void) self;
  JS_FreeValue (ctx, obj);
}

static JSValue
path_to_js_string (JSContext * ctx,
                   const gchar * path)
{
  return (path != NULL) ? JS_NewString (ctx, path) : JS_NULL;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_join)
{
  const char ** parts;
  int parsed = 0;
  gchar * joined;
  JSValue res;

  if (args->count == 0)
    return JS_NewString (ctx, "");

  parts = g_new0 (const char *, (gsize) args->count + 1);
  for (int i = 0; i < args->count; i++)
  {
    size_t len = 0;
    const char * s;

    if (!JS_IsString (args->elements[i]))
    {
      JS_ThrowTypeError (ctx, "Path.join arguments must be strings");
      goto fail;
    }
    s = JS_ToCStringLen (ctx, &len, args->elements[i]);
    if (s == NULL)
      goto fail;
    if (memchr (s, '\0', len) != NULL)
    {
      JS_FreeCString (ctx, s);
      _gum_quick_throw_literal (ctx,
          "path segment must not contain embedded NUL bytes");
      goto fail;
    }
    parts[parsed++] = s;
  }

  joined = g_build_filenamev ((gchar **) parts);
  for (int i = 0; i < parsed; i++)
    JS_FreeCString (ctx, parts[i]);
  g_free (parts);
  res = JS_NewString (ctx, joined);
  g_free (joined);
  return res;

fail:
  for (int i = 0; i < parsed; i++)
    JS_FreeCString (ctx, parts[i]);
  g_free (parts);
  return JS_EXCEPTION;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_basename)
{
  const gchar * path;
  gchar * base;
  JSValue res;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  base = g_path_get_basename (path);
  res = JS_NewString (ctx, base);
  g_free (base);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_dirname)
{
  const gchar * path;
  gchar * dir;
  JSValue res;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  dir = g_path_get_dirname (path);
  res = JS_NewString (ctx, dir);
  g_free (dir);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_is_absolute)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_path_is_absolute (path));
}

GUMJS_DEFINE_FUNCTION (gumjs_path_canonicalize)
{
  const gchar * path;
  const gchar * relative_to = NULL;
  gchar * canon;
  JSValue res;
  if (!_gum_quick_args_parse (args, "s|s?", &path, &relative_to))
    return JS_EXCEPTION;
  if (relative_to != NULL && !g_path_is_absolute (relative_to))
    return _gum_quick_throw_literal (ctx, "relativeTo must be an absolute path");
  canon = g_canonicalize_filename (path, relative_to);
  if (canon == NULL)
    return _gum_quick_throw_literal (ctx, "failed to canonicalize path");
  res = JS_NewString (ctx, canon);
  g_free (canon);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_home_dir)
{
  return path_to_js_string (ctx, g_get_home_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_tmp_dir)
{
  return path_to_js_string (ctx, g_get_tmp_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_user_config_dir)
{
  return path_to_js_string (ctx, g_get_user_config_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_user_data_dir)
{
  return path_to_js_string (ctx, g_get_user_data_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_user_cache_dir)
{
  return path_to_js_string (ctx, g_get_user_cache_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_user_runtime_dir)
{
  return path_to_js_string (ctx, g_get_user_runtime_dir ());
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_system_config_dirs)
{
  return _gum_quick_strv_to_js_array (ctx, g_get_system_config_dirs (), -1);
}

GUMJS_DEFINE_FUNCTION (gumjs_path_get_system_data_dirs)
{
  return _gum_quick_strv_to_js_array (ctx, g_get_system_data_dirs (), -1);
}
