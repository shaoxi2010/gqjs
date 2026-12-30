/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickfs.h"

#include "gumquickmacros.h"
#include "gumquickresource.h"

#include <errno.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

typedef struct _GumQuickDir GumQuickDir;

struct _GumQuickDir
{
  GDir * handle;
};

GUMJS_DECLARE_FUNCTION (gumjs_fs_list_dir)
GUMJS_DECLARE_FUNCTION (gumjs_fs_mkdir)
GUMJS_DECLARE_FUNCTION (gumjs_fs_mkdtemp)
GUMJS_DECLARE_FUNCTION (gumjs_fs_rmdir)
GUMJS_DECLARE_FUNCTION (gumjs_fs_exists)
GUMJS_DECLARE_FUNCTION (gumjs_fs_is_file)
GUMJS_DECLARE_FUNCTION (gumjs_fs_is_dir)
GUMJS_DECLARE_FUNCTION (gumjs_fs_is_symlink)
GUMJS_DECLARE_FUNCTION (gumjs_fs_is_executable)
GUMJS_DECLARE_FUNCTION (gumjs_fs_stat)
GUMJS_DECLARE_FUNCTION (gumjs_fs_statfs)
GUMJS_DECLARE_FUNCTION (gumjs_fs_unlink)
GUMJS_DECLARE_FUNCTION (gumjs_fs_remove)
GUMJS_DECLARE_FUNCTION (gumjs_fs_rename)
GUMJS_DECLARE_FUNCTION (gumjs_fs_copy_file)
GUMJS_DECLARE_FUNCTION (gumjs_fs_chmod)
GUMJS_DECLARE_FUNCTION (gumjs_fs_read_link)
GUMJS_DECLARE_FUNCTION (gumjs_fs_symlink)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_dir_construct)
GUMJS_DECLARE_FUNCTION (gumjs_dir_open)
GUMJS_DECLARE_FUNCTION (gumjs_dir_read_name)
GUMJS_DECLARE_FUNCTION (gumjs_dir_rewind)
GUMJS_DECLARE_FUNCTION (gumjs_dir_close)

static gboolean gum_quick_dir_close_sync (gpointer handle, GError ** error);
static void gum_quick_dir_destroy (gpointer handle);

static const GumQuickResourceOps gum_quick_dir_ops =
{
  .close_sync = gum_quick_dir_close_sync,
  .destroy = gum_quick_dir_destroy,
};

static const JSCFunctionListEntry gumjs_fs_entries[] =
{
  JS_CFUNC_DEF ("listDir", 1, gumjs_fs_list_dir),
  JS_CFUNC_DEF ("openDir", 1, gumjs_dir_open),
  JS_CFUNC_DEF ("mkdir", 1, gumjs_fs_mkdir),
  JS_CFUNC_DEF ("mkdtemp", 0, gumjs_fs_mkdtemp),
  JS_CFUNC_DEF ("rmdir", 1, gumjs_fs_rmdir),
  JS_CFUNC_DEF ("exists", 1, gumjs_fs_exists),
  JS_CFUNC_DEF ("isFile", 1, gumjs_fs_is_file),
  JS_CFUNC_DEF ("isDir", 1, gumjs_fs_is_dir),
  JS_CFUNC_DEF ("isSymlink", 1, gumjs_fs_is_symlink),
  JS_CFUNC_DEF ("isExecutable", 1, gumjs_fs_is_executable),
  JS_CFUNC_DEF ("stat", 1, gumjs_fs_stat),
  JS_CFUNC_DEF ("statfs", 1, gumjs_fs_statfs),
  JS_CFUNC_DEF ("unlink", 1, gumjs_fs_unlink),
  JS_CFUNC_DEF ("remove", 1, gumjs_fs_remove),
  JS_CFUNC_DEF ("rename", 2, gumjs_fs_rename),
  JS_CFUNC_DEF ("copyFile", 2, gumjs_fs_copy_file),
  JS_CFUNC_DEF ("chmod", 2, gumjs_fs_chmod),
  JS_CFUNC_DEF ("readLink", 1, gumjs_fs_read_link),
  JS_CFUNC_DEF ("symlink", 2, gumjs_fs_symlink),
};

static const JSClassDef gumjs_dir_def =
{
  .class_name = "Dir",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_dir_static_entries[] =
{
  JS_CFUNC_DEF ("open", 1, gumjs_dir_open),
};

static const JSCFunctionListEntry gumjs_dir_entries[] =
{
  JS_CFUNC_DEF ("readName", 0, gumjs_dir_read_name),
  JS_CFUNC_DEF ("rewind", 0, gumjs_dir_rewind),
  JS_CFUNC_DEF ("close", 0, gumjs_dir_close),
  JS_ALIAS_DEF ("[Symbol.dispose]", "close"),
};

void
_gum_quick_fs_init (GumQuickFs * self,
                    JSValue ns,
                    GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue fs_obj, proto, ctor;

  self->core = core;
  _gum_quick_core_store_module_data (core, "fs", self);

  fs_obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, fs_obj, gumjs_fs_entries,
      G_N_ELEMENTS (gumjs_fs_entries));

  _gum_quick_create_class (ctx, &gumjs_dir_def, core, &self->dir_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_dir_construct, gumjs_dir_def.class_name,
      1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_dir_static_entries,
      G_N_ELEMENTS (gumjs_dir_static_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_dir_entries,
      G_N_ELEMENTS (gumjs_dir_entries));
  JS_DefinePropertyValueStr (ctx, fs_obj, "Dir", ctor, JS_PROP_C_W_E);

  JS_DefinePropertyValueStr (ctx, ns, "Fs", fs_obj, JS_PROP_C_W_E);
}

void
_gum_quick_fs_dispose (GumQuickFs * self)
{
  (void) self;
}

void
_gum_quick_fs_finalize (GumQuickFs * self)
{
  (void) self;
}

static GumQuickFs *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "fs");
}

/* ── Directory & filesystem operations ───────────────────────────────────── */

GUMJS_DEFINE_FUNCTION (gumjs_fs_list_dir)
{
  const gchar * path;
  GError * error = NULL;
  GDir * dir;
  JSValue arr;
  const gchar * name;
  guint32 idx = 0;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  dir = g_dir_open (path, 0, &error);
  if (dir == NULL)
    return _gum_quick_throw_error (ctx, &error);

  arr = JS_NewArray (ctx);
  if (JS_IsException (arr))
  {
    g_dir_close (dir);
    return JS_EXCEPTION;
  }
  while (TRUE)
  {
    JSValue entry;
    errno = 0;
    name = g_dir_read_name (dir);
    if (name == NULL)
    {
      if (errno != 0)
      {
        int saved = errno;
        g_dir_close (dir);
        JS_FreeValue (ctx, arr);
        return _gum_quick_throw_errno (ctx, saved, "listDir '%s' failed: %s",
            path, g_strerror (saved));
      }
      break;
    }
    entry = JS_NewString (ctx, name);
    if (JS_IsException (entry) ||
        JS_DefinePropertyValueUint32 (ctx, arr, idx++, entry,
            JS_PROP_C_W_E) < 0)
    {
      g_dir_close (dir);
      JS_FreeValue (ctx, arr);
      return JS_EXCEPTION;
    }
  }
  g_dir_close (dir);
  return arr;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_mkdir)
{
  const gchar * path;
  gint mode = 0755;
  if (!_gum_quick_args_parse (args, "s|i", &path, &mode))
    return JS_EXCEPTION;
  if (mode < 0 || mode > 07777)
    return _gum_quick_throw_literal (ctx, "mode must be in [0, 0o7777]");
  if (g_mkdir_with_parents (path, mode) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "mkdir '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_mkdtemp)
{
  const gchar * tmpl = NULL;
  GError * error = NULL;
  gchar * created = NULL;
  JSValue res;

  if (!_gum_quick_args_parse (args, "|s?", &tmpl))
    return JS_EXCEPTION;

  if (tmpl == NULL)
  {
    created = g_dir_make_tmp (NULL, &error);
    if (created == NULL)
      return _gum_quick_throw_error (ctx, &error);
  }
  else if (strchr (tmpl, '/') != NULL)
  {
    gchar * full = g_str_has_suffix (tmpl, "XXXXXX")
        ? g_strdup (tmpl)
        : g_strconcat (tmpl, "XXXXXX", NULL);
    if (g_mkdtemp (full) == NULL)
    {
      int saved = errno;
      g_free (full);
      return _gum_quick_throw_errno (ctx, saved, "mkdtemp '%s' failed: %s",
          tmpl, g_strerror (saved));
    }
    created = full;
  }
  else
  {
    gchar * with_x = g_str_has_suffix (tmpl, "XXXXXX")
        ? g_strdup (tmpl)
        : g_strconcat (tmpl, "XXXXXX", NULL);
    created = g_dir_make_tmp (with_x, &error);
    g_free (with_x);
    if (created == NULL)
      return _gum_quick_throw_error (ctx, &error);
  }

  res = JS_NewString (ctx, created);
  g_free (created);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_rmdir)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  if (g_rmdir (path) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "rmdir '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_exists)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_file_test (path, G_FILE_TEST_EXISTS));
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_is_file)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_file_test (path, G_FILE_TEST_IS_REGULAR));
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_is_dir)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_file_test (path, G_FILE_TEST_IS_DIR));
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_is_symlink)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_file_test (path, G_FILE_TEST_IS_SYMLINK));
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_is_executable)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_file_test (path, G_FILE_TEST_IS_EXECUTABLE));
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_stat)
{
  const gchar * path;
  gboolean follow_symlinks = TRUE;
  GStatBuf st;
  int rc;
  JSValue obj;

  if (!_gum_quick_args_parse (args, "s|t", &path, &follow_symlinks))
    return JS_EXCEPTION;

  rc = follow_symlinks ? g_stat (path, &st) : g_lstat (path, &st);
  if (rc != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "stat '%s' failed: %s", path,
        g_strerror (saved));
  }

  obj = JS_NewObject (ctx);
  if (JS_IsException (obj))
    return JS_EXCEPTION;
  if (JS_DefinePropertyValueStr (ctx, obj, "size",
          JS_NewInt64 (ctx, (int64_t) st.st_size), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "mode",
          JS_NewUint32 (ctx, (uint32_t) st.st_mode), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "uid",
          JS_NewUint32 (ctx, (uint32_t) st.st_uid), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "gid",
          JS_NewUint32 (ctx, (uint32_t) st.st_gid), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "nlink",
          JS_NewInt64 (ctx, (int64_t) st.st_nlink), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isFile",
          JS_NewBool (ctx, S_ISREG (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isDir",
          JS_NewBool (ctx, S_ISDIR (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isSymlink",
          JS_NewBool (ctx, S_ISLNK (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isChar",
          JS_NewBool (ctx, S_ISCHR (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isBlock",
          JS_NewBool (ctx, S_ISBLK (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isFifo",
          JS_NewBool (ctx, S_ISFIFO (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "isSocket",
          JS_NewBool (ctx, S_ISSOCK (st.st_mode)), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "atime",
          JS_NewInt64 (ctx, (int64_t) st.st_atime), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "mtime",
          JS_NewInt64 (ctx, (int64_t) st.st_mtime), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "ctime",
          JS_NewInt64 (ctx, (int64_t) st.st_ctime), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "atimeMs",
          JS_NewFloat64 (ctx, (double) st.st_atime * 1000.0),
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "mtimeMs",
          JS_NewFloat64 (ctx, (double) st.st_mtime * 1000.0),
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "ctimeMs",
          JS_NewFloat64 (ctx, (double) st.st_ctime * 1000.0),
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }
  return obj;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_statfs)
{
  const gchar * path;
  GFile * file;
  GFileInfo * info;
  GError * error = NULL;
  guint64 total = 0, free_bytes = 0, used = 0;
  const gchar * fs_type;
  gboolean readonly = FALSE;
  JSValue obj;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  file = g_file_new_for_path (path);
  info = g_file_query_filesystem_info (file,
      G_FILE_ATTRIBUTE_FILESYSTEM_SIZE ","
      G_FILE_ATTRIBUTE_FILESYSTEM_FREE ","
      G_FILE_ATTRIBUTE_FILESYSTEM_USED ","
      G_FILE_ATTRIBUTE_FILESYSTEM_TYPE ","
      G_FILE_ATTRIBUTE_FILESYSTEM_READONLY,
      NULL, &error);
  g_object_unref (file);
  if (info == NULL)
    return _gum_quick_throw_error (ctx, &error);

  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE))
    total = g_file_info_get_attribute_uint64 (info,
        G_FILE_ATTRIBUTE_FILESYSTEM_SIZE);
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
    free_bytes = g_file_info_get_attribute_uint64 (info,
        G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_USED))
    used = g_file_info_get_attribute_uint64 (info,
        G_FILE_ATTRIBUTE_FILESYSTEM_USED);
  else if (total >= free_bytes)
    used = total - free_bytes;
  fs_type = g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_TYPE)
      ? g_file_info_get_attribute_string (info,
            G_FILE_ATTRIBUTE_FILESYSTEM_TYPE)
      : NULL;
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_READONLY))
    readonly = g_file_info_get_attribute_boolean (info,
        G_FILE_ATTRIBUTE_FILESYSTEM_READONLY);

  obj = JS_NewObject (ctx);
  if (JS_IsException (obj))
  {
    g_object_unref (info);
    return JS_EXCEPTION;
  }

  if (JS_DefinePropertyValueStr (ctx, obj, "total",
          total <= (guint64) G_MAXINT64
              ? JS_NewInt64 (ctx, (int64_t) total)
              : JS_NewFloat64 (ctx, (double) total),
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "free",
          free_bytes <= (guint64) G_MAXINT64
              ? JS_NewInt64 (ctx, (int64_t) free_bytes)
              : JS_NewFloat64 (ctx, (double) free_bytes),
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "used",
          used <= (guint64) G_MAXINT64
              ? JS_NewInt64 (ctx, (int64_t) used)
              : JS_NewFloat64 (ctx, (double) used),
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "type",
          fs_type != NULL ? JS_NewString (ctx, fs_type) : JS_NULL,
          JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, obj, "readonly",
          JS_NewBool (ctx, readonly), JS_PROP_C_W_E) < 0)
  {
    g_object_unref (info);
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }

  g_object_unref (info);
  return obj;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_unlink)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  if (g_unlink (path) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "unlink '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_remove)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  if (g_remove (path) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "remove '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_rename)
{
  const gchar * old_path, * new_path;
  if (!_gum_quick_args_parse (args, "ss", &old_path, &new_path))
    return JS_EXCEPTION;
  if (g_rename (old_path, new_path) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "rename '%s' -> '%s' failed: %s",
        old_path, new_path, g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_copy_file)
{
  const gchar * src_path, * dst_path;
  gboolean overwrite = TRUE;
  GFile * src, * dst;
  GError * error = NULL;
  gboolean ok;

  if (!_gum_quick_args_parse (args, "ss|t", &src_path, &dst_path, &overwrite))
    return JS_EXCEPTION;

  src = g_file_new_for_path (src_path);
  dst = g_file_new_for_path (dst_path);
  ok = g_file_copy (src, dst,
      overwrite ? G_FILE_COPY_OVERWRITE : G_FILE_COPY_NONE,
      NULL, NULL, NULL, &error);
  g_object_unref (src);
  g_object_unref (dst);

  if (!ok)
    return _gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_chmod)
{
  const gchar * path;
  gint mode;
  if (!_gum_quick_args_parse (args, "si", &path, &mode))
    return JS_EXCEPTION;
  if (mode < 0 || mode > 07777)
    return _gum_quick_throw_literal (ctx, "mode must be in [0, 0o7777]");
  if (g_chmod (path, mode) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "chmod '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_read_link)
{
  const gchar * path;
  GError * error = NULL;
  gchar * target;
  JSValue res;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  target = g_file_read_link (path, &error);
  if (target == NULL)
    return _gum_quick_throw_error (ctx, &error);

  res = JS_NewString (ctx, target);
  g_free (target);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_fs_symlink)
{
  const gchar * target, * link_path;
  GFile * file;
  GError * error = NULL;
  gboolean ok;

  if (!_gum_quick_args_parse (args, "ss", &target, &link_path))
    return JS_EXCEPTION;

  file = g_file_new_for_path (link_path);
  ok = g_file_make_symbolic_link (file, target, NULL, &error);
  g_object_unref (file);
  if (!ok)
    return _gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

/* ── Fs.Dir class ────────────────────────────────────────────────────────── */

static gboolean
gum_quick_dir_close_sync (gpointer handle,
                          GError ** error)
{
  GumQuickDir * d = handle;
  (void) error;
  g_clear_pointer (&d->handle, g_dir_close);
  return TRUE;
}

static void
gum_quick_dir_destroy (gpointer handle)
{
  GumQuickDir * d = handle;
  g_clear_pointer (&d->handle, g_dir_close);
  g_slice_free (GumQuickDir, d);
}

static JSValue
gum_quick_dir_create (JSContext * ctx,
                      JSValueConst new_target,
                      GumQuickFs * parent,
                      const gchar * path)
{
  GError * error = NULL;
  GDir * handle = g_dir_open (path, 0, &error);
  JSValue wrapper;
  GumQuickDir * dir;

  if (handle == NULL)
    return _gum_quick_throw_error (ctx, &error);

  wrapper = JS_IsUndefined (new_target)
      ? JS_NewObjectClass (ctx, parent->dir_class)
      : _gum_quick_create_instance (ctx, new_target, parent->dir_class,
          parent->core);
  if (JS_IsException (wrapper))
  {
    g_dir_close (handle);
    return JS_EXCEPTION;
  }

  dir = g_slice_new (GumQuickDir);
  dir->handle = handle;
  _gum_quick_resource_new (parent->core, wrapper, dir, &gum_quick_dir_ops, NULL,
      GUM_QUICK_RESOURCE_FLAG_NONE);
  return wrapper;
}

static gboolean
gum_quick_dir_get (JSContext * ctx,
                   JSValueConst val,
                   GumQuickCore * core,
                   GumQuickResource ** out_res,
                   GumQuickDir ** dir,
                   gboolean require_open)
{
  GumQuickResource * res = NULL;
  GumQuickDir * d = NULL;

  if (!_gum_quick_resource_unwrap (ctx, val,
      gumjs_get_parent_module (core)->dir_class, core, FALSE, &res,
      (gpointer *) &d))
    return FALSE;

  if (require_open && (!gum_quick_resource_is_open (res) || d->handle == NULL))
  {
    _gum_quick_throw_literal (ctx, "directory is closed");
    return FALSE;
  }

  if (out_res != NULL)
    *out_res = res;
  if (dir != NULL)
    *dir = d;
  return TRUE;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_dir_construct)
{
  GumQuickFs * parent = gumjs_get_parent_module (core);
  const gchar * path;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  return gum_quick_dir_create (ctx, new_target, parent, path);
}

GUMJS_DEFINE_FUNCTION (gumjs_dir_open)
{
  GumQuickFs * parent = gumjs_get_parent_module (core);
  const gchar * path;

  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;

  return gum_quick_dir_create (ctx, JS_UNDEFINED, parent, path);
}

GUMJS_DEFINE_FUNCTION (gumjs_dir_read_name)
{
  GumQuickDir * self;
  const gchar * name;
  if (!gum_quick_dir_get (ctx, this_val, core, NULL, &self, TRUE))
    return JS_EXCEPTION;
  errno = 0;
  name = g_dir_read_name (self->handle);
  if (name == NULL)
  {
    if (errno != 0)
    {
      int saved = errno;
      return _gum_quick_throw_errno (ctx, saved, "readName failed: %s",
          g_strerror (saved));
    }
    return JS_NULL;
  }
  return JS_NewString (ctx, name);
}

GUMJS_DEFINE_FUNCTION (gumjs_dir_rewind)
{
  GumQuickDir * self;
  if (!gum_quick_dir_get (ctx, this_val, core, NULL, &self, TRUE))
    return JS_EXCEPTION;
  g_dir_rewind (self->handle);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_dir_close)
{
  GumQuickResource * res;
  if (!gum_quick_dir_get (ctx, this_val, core, &res, NULL, FALSE))
    return JS_EXCEPTION;
  gum_quick_resource_close_sync (res, NULL);
  return JS_UNDEFINED;
}
