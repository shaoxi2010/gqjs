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
GUMJS_DECLARE_FUNCTION (gumjs_path_normalize)
GUMJS_DECLARE_FUNCTION (gumjs_path_resolve)
GUMJS_DECLARE_FUNCTION (gumjs_path_basename)
GUMJS_DECLARE_FUNCTION (gumjs_path_dirname)
GUMJS_DECLARE_FUNCTION (gumjs_path_extname)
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
  JS_CFUNC_DEF ("normalize", 1, gumjs_path_normalize),
  JS_CFUNC_DEF ("resolve", 1, gumjs_path_resolve),
  JS_CFUNC_DEF ("basename", 1, gumjs_path_basename),
  JS_CFUNC_DEF ("dirname", 1, gumjs_path_dirname),
  JS_CFUNC_DEF ("extname", 1, gumjs_path_extname),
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

static void
gum_path_append_canonical_root (GString * out,
                                const gchar * path,
                                gsize root_len)
{
  /* Drive-letter root (e.g. "C:\\" -> "C:\") */
  if (root_len >= 2 && path[1] == ':')
  {
    g_string_append_len (out, path, 2);
    g_string_append_c (out, G_DIR_SEPARATOR);
    return;
  }

  /* UNC root on '\\' platforms ("\\\\server\\share\\...") vs POSIX '/' root */
  if (G_DIR_SEPARATOR == '\\' && root_len > 2 &&
      G_IS_DIR_SEPARATOR (path[0]) && G_IS_DIR_SEPARATOR (path[1]) &&
      !G_IS_DIR_SEPARATOR (path[2]))
  {
    g_string_append (out, "\\\\");
    for (gsize i = 2; i < root_len; i++)
    {
      if (G_IS_DIR_SEPARATOR (path[i]))
      {
        g_string_append_c (out, '\\');
        while (i + 1 < root_len && G_IS_DIR_SEPARATOR (path[i + 1]))
          i++;
      }
      else
      {
        g_string_append_c (out, path[i]);
      }
    }
    if (out->str[out->len - 1] != '\\')
      g_string_append_c (out, '\\');
    return;
  }

  g_string_append_c (out, G_DIR_SEPARATOR);
}

static JSValue
gum_path_new_canonical_root (JSContext * ctx,
                             const gchar * path,
                             gsize root_len)
{
  GString * out = g_string_sized_new (root_len + 2);
  JSValue res;

  gum_path_append_canonical_root (out, path, root_len);
  res = JS_NewStringLen (ctx, out->str, out->len);
  g_string_free (out, TRUE);
  return res;
}

/* Pure GLib cross-platform path normalization (supports both POSIX '/' and
 * platform roots via g_path_skip_root / G_IS_DIR_SEPARATOR). */
static gchar *
gum_path_normalize (const gchar * path)
{
  gsize len;
  const gchar * after_root;
  gboolean is_abs;
  gsize root_len;
  gboolean trailing_sep;
  GPtrArray * segs;
  const gchar * p;
  GString * out;

  if (path == NULL || path[0] == '\0')
    return g_strdup (".");

  len = strlen (path);
  after_root = g_path_skip_root (path);
  is_abs = (after_root != NULL);
  root_len = is_abs ? (gsize) (after_root - path) : 0;
  trailing_sep = G_IS_DIR_SEPARATOR (path[len - 1]);
  segs = g_ptr_array_new ();

  p = is_abs ? after_root : path;
  while (*p != '\0')
  {
    const gchar * end;
    gsize slen;

    while (G_IS_DIR_SEPARATOR (*p))
      p++;
    if (*p == '\0')
      break;

    end = p;
    while (*end != '\0' && !G_IS_DIR_SEPARATOR (*end))
      end++;
    slen = (gsize) (end - p);

    if (slen == 1 && p[0] == '.')
    {
      /* skip '.' */
    }
    else if (slen == 2 && p[0] == '.' && p[1] == '.')
    {
      if (segs->len > 0)
      {
        const gchar * prev = g_ptr_array_index (segs, segs->len - 1);
        if (strcmp (prev, "..") != 0)
        {
          g_free ((gchar *) prev);
          g_ptr_array_set_size (segs, segs->len - 1);
        }
        else if (!is_abs)
        {
          g_ptr_array_add (segs, g_strdup (".."));
        }
      }
      else if (!is_abs)
      {
        g_ptr_array_add (segs, g_strdup (".."));
      }
    }
    else
    {
      g_ptr_array_add (segs, g_strndup (p, slen));
    }

    p = end;
  }

  out = g_string_sized_new (len + 2);
  if (is_abs)
    gum_path_append_canonical_root (out, path, root_len);
  for (guint i = 0; i < segs->len; i++)
  {
    gchar * s = g_ptr_array_index (segs, i);
    if (i > 0)
      g_string_append_c (out, G_DIR_SEPARATOR);
    g_string_append (out, s);
    g_free (s);
  }
  g_ptr_array_unref (segs);

  if (out->len == 0)
  {
    g_string_append_c (out, '.');
    if (trailing_sep)
      g_string_append_c (out, G_DIR_SEPARATOR);
  }
  else if (trailing_sep && !G_IS_DIR_SEPARATOR (out->str[out->len - 1]))
  {
    g_string_append_c (out, G_DIR_SEPARATOR);
  }

  return g_string_free (out, FALSE);
}

static gboolean
gum_path_read_str_arg (JSContext * ctx,
                       JSValueConst val,
                       const char ** out_str,
                       size_t * out_len)
{
  const char * s;
  size_t len = 0;

  if (!JS_IsString (val))
  {
    JS_ThrowTypeError (ctx, "path arguments must be strings");
    return FALSE;
  }
  s = JS_ToCStringLen (ctx, &len, val);
  if (s == NULL)
    return FALSE;
  if (memchr (s, '\0', len) != NULL)
  {
    JS_FreeCString (ctx, s);
    _gum_quick_throw_literal (ctx,
        "path segment must not contain embedded NUL bytes");
    return FALSE;
  }
  *out_str = s;
  if (out_len != NULL)
    *out_len = len;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_normalize)
{
  const gchar * path;
  gchar * norm;
  JSValue res;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  norm = gum_path_normalize (path);
  res = JS_NewString (ctx, norm);
  g_free (norm);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_join)
{
  GString * joined;
  gchar * norm;
  JSValue res;

  if (args->count == 0)
    return JS_NewString (ctx, ".");

  joined = g_string_new (NULL);
  for (int i = 0; i < args->count; i++)
  {
    const char * s = NULL;
    size_t len = 0;

    if (!gum_path_read_str_arg (ctx, args->elements[i], &s, &len))
    {
      g_string_free (joined, TRUE);
      return JS_EXCEPTION;
    }
    if (len > 0)
    {
      if (joined->len > 0)
        g_string_append_c (joined, G_DIR_SEPARATOR);
      g_string_append_len (joined, s, len);
    }
    JS_FreeCString (ctx, s);
  }

  if (joined->len == 0)
  {
    g_string_free (joined, TRUE);
    return JS_NewString (ctx, ".");
  }

  norm = gum_path_normalize (joined->str);
  g_string_free (joined, TRUE);
  res = JS_NewString (ctx, norm);
  g_free (norm);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_resolve)
{
  GString * resolved = g_string_new (NULL);
  gboolean resolved_abs = FALSE;
  gchar * norm;
  const gchar * after_root;
  gsize min_len;
  JSValue res;

  for (int i = args->count - 1; i >= 0 && !resolved_abs; i--)
  {
    const char * s = NULL;
    size_t len = 0;

    if (!gum_path_read_str_arg (ctx, args->elements[i], &s, &len))
    {
      g_string_free (resolved, TRUE);
      return JS_EXCEPTION;
    }
    if (len > 0)
    {
      if (resolved->len > 0)
        g_string_prepend_c (resolved, G_DIR_SEPARATOR);
      g_string_prepend_len (resolved, s, (gssize) len);
      resolved_abs = g_path_is_absolute (s);
    }
    JS_FreeCString (ctx, s);
  }

  if (!resolved_abs)
  {
    gchar * cwd = g_get_current_dir ();
    if (cwd != NULL)
    {
      if (resolved->len > 0)
        g_string_prepend_c (resolved, G_DIR_SEPARATOR);
      g_string_prepend (resolved, cwd);
      g_free (cwd);
    }
    else
    {
      g_string_prepend_c (resolved, G_DIR_SEPARATOR);
    }
  }

  norm = gum_path_normalize (resolved->str);
  g_string_free (resolved, TRUE);

  /* Strip trailing separator unless at the platform root prefix. */
  after_root = g_path_skip_root (norm);
  min_len = (after_root != NULL) ? (gsize) (after_root - norm) : 1;
  {
    gsize nlen = strlen (norm);
    while (nlen > min_len && G_IS_DIR_SEPARATOR (norm[nlen - 1]))
      norm[--nlen] = '\0';
  }

  res = JS_NewString (ctx, norm);
  g_free (norm);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_path_basename)
{
  const gchar * path;
  const gchar * ext = NULL;
  const gchar * after_root;
  gsize root_len, end, start, base_len;

  if (!_gum_quick_args_parse (args, "s|s?", &path, &ext))
    return JS_EXCEPTION;

  after_root = g_path_skip_root (path);
  root_len = (after_root != NULL) ? (gsize) (after_root - path) : 0;

  end = strlen (path);
  while (end > root_len && G_IS_DIR_SEPARATOR (path[end - 1]))
    end--;
  if (end <= root_len)
    return JS_NewString (ctx, "");

  start = end;
  while (start > root_len && !G_IS_DIR_SEPARATOR (path[start - 1]))
    start--;
  base_len = end - start;

  if (ext != NULL && ext[0] != '\0')
  {
    gsize ext_len = strlen (ext);
    if (ext_len <= base_len &&
        memcmp (path + start + base_len - ext_len, ext, ext_len) == 0)
    {
      base_len -= ext_len;
    }
  }

  return JS_NewStringLen (ctx, path + start, base_len);
}

GUMJS_DEFINE_FUNCTION (gumjs_path_dirname)
{
  const gchar * path;
  const gchar * after_root;
  gsize root_len, len, end;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  len = strlen (path);
  if (len == 0)
    return JS_NewString (ctx, ".");

  after_root = g_path_skip_root (path);
  root_len = (after_root != NULL) ? (gsize) (after_root - path) : 0;
  end = len;

  /* Strip trailing separators first so dirname('/a/b/') === '/a'. */
  while (end > root_len && G_IS_DIR_SEPARATOR (path[end - 1]))
    end--;
  if (end <= root_len)
  {
    return (root_len > 0) ? gum_path_new_canonical_root (ctx, path, root_len)
                          : JS_NewString (ctx, ".");
  }

  /* Strip final path component. */
  while (end > root_len && !G_IS_DIR_SEPARATOR (path[end - 1]))
    end--;
  /* Strip separators before it. */
  while (end > root_len && G_IS_DIR_SEPARATOR (path[end - 1]))
    end--;

  if (end <= root_len)
  {
    return (root_len > 0) ? gum_path_new_canonical_root (ctx, path, root_len)
                          : JS_NewString (ctx, ".");
  }

  return JS_NewStringLen (ctx, path, end);
}

GUMJS_DEFINE_FUNCTION (gumjs_path_extname)
{
  const gchar * path;
  const gchar * after_root;
  gsize root_len, end, start, dot;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  after_root = g_path_skip_root (path);
  root_len = (after_root != NULL) ? (gsize) (after_root - path) : 0;

  end = strlen (path);
  while (end > root_len && G_IS_DIR_SEPARATOR (path[end - 1]))
    end--;
  if (end <= root_len)
    return JS_NewString (ctx, "");

  start = end;
  while (start > root_len && !G_IS_DIR_SEPARATOR (path[start - 1]))
    start--;

  dot = end;
  while (dot > start && path[dot - 1] != '.')
    dot--;

  /* No dot, or leading dotfile (".bashrc"), or dot-only ("." / ".."). */
  if (dot <= start || dot - 1 == start)
    return JS_NewString (ctx, "");
  if (end - start == 2 && path[start] == '.' && path[start + 1] == '.')
    return JS_NewString (ctx, "");

  return JS_NewStringLen (ctx, path + (dot - 1), end - (dot - 1));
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
