/*
 * Copyright (C) 2020-2023 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickfile.h"

#include "gumquickmacros.h"
#include "gumquickstream.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <limits.h>
#include <string.h>
#ifdef G_OS_UNIX
# include <fcntl.h>
#endif

#ifdef _MSC_VER
typedef __int64 GumFileOffset;
# define gum_ftello(fp) _ftelli64 (fp)
# define gum_fseeko(fp, off, whence) _fseeki64 ((fp), (off), (whence))
#else
typedef off_t GumFileOffset;
# define gum_ftello(fp) ftello (fp)
# define gum_fseeko(fp, off, whence) fseeko ((fp), (off), (whence))
#endif

typedef struct _GumFile GumFile;

struct _GumFile
{
  FILE * handle;
};

GUMJS_DECLARE_FUNCTION (gumjs_file_read_all_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_all_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_contents)
static void gum_quick_read_contents_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_file_write_all_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_write_all_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_replace_contents)
static void gum_quick_replace_contents_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_file_open_read)
static void gum_quick_open_read_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_file_open_write)
static void gum_quick_open_write_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_file_construct)
GUMJS_DECLARE_FUNCTION (gumjs_file_tell)
GUMJS_DECLARE_FUNCTION (gumjs_file_seek)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_line)
GUMJS_DECLARE_FUNCTION (gumjs_file_write)
GUMJS_DECLARE_FUNCTION (gumjs_file_flush)
GUMJS_DECLARE_FUNCTION (gumjs_file_close)
GUMJS_DECLARE_FUNCTION (gumjs_file_dispose)

static gboolean gum_file_close_sync (gpointer handle, GError ** error);
static void gum_file_destroy (gpointer handle);
static gsize gum_file_query_num_bytes_available (GumFile * self);

static const GumQuickResourceOps gum_quick_file_ops =
{
  .close_sync = gum_file_close_sync,
  .destroy = gum_file_destroy,
};

static const JSClassDef gumjs_file_def =
{
  .class_name = "File",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_file_module_entries[] =
{
  JS_PROP_INT32_DEF ("SEEK_SET", SEEK_SET, JS_PROP_C_W_E),
  JS_PROP_INT32_DEF ("SEEK_CUR", SEEK_CUR, JS_PROP_C_W_E),
  JS_PROP_INT32_DEF ("SEEK_END", SEEK_END, JS_PROP_C_W_E),

  JS_CFUNC_DEF ("readAllBytes", 1, gumjs_file_read_all_bytes),
  JS_CFUNC_DEF ("readAllText", 1, gumjs_file_read_all_text),
  JS_CFUNC_DEF ("readContents", 1, gumjs_file_read_contents),
  JS_CFUNC_DEF ("writeAllBytes", 2, gumjs_file_write_all_bytes),
  JS_CFUNC_DEF ("writeAllText", 2, gumjs_file_write_all_text),
  JS_CFUNC_DEF ("replaceContents", 2, gumjs_file_replace_contents),
  JS_CFUNC_DEF ("openRead", 1, gumjs_file_open_read),
  JS_CFUNC_DEF ("openWrite", 1, gumjs_file_open_write),
};

static const JSCFunctionListEntry gumjs_file_entries[] =
{
  JS_CFUNC_DEF ("tell", 0, gumjs_file_tell),
  JS_CFUNC_DEF ("seek", 1, gumjs_file_seek),
  JS_CFUNC_DEF ("readBytes", 0, gumjs_file_read_bytes),
  JS_CFUNC_DEF ("readText", 0, gumjs_file_read_text),
  JS_CFUNC_DEF ("readLine", 0, gumjs_file_read_line),
  JS_CFUNC_DEF ("write", 1, gumjs_file_write),
  JS_CFUNC_DEF ("flush", 0, gumjs_file_flush),
  JS_CFUNC_DEF ("close", 0, gumjs_file_close),
  /* Separate idempotent dispose so manual double close() still throws. */
  JS_CFUNC_DEF ("[Symbol.dispose]", 0, gumjs_file_dispose),
};

void
_gum_quick_file_init (GumQuickFile * self,
                      JSValue ns,
                      GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;

  _gum_quick_core_store_module_data (core, "file", self);

  _gum_quick_create_class (ctx, &gumjs_file_def, core, &self->file_class,
      &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_file_construct,
      gumjs_file_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_file_module_entries,
      G_N_ELEMENTS (gumjs_file_module_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_file_entries,
      G_N_ELEMENTS (gumjs_file_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_file_def.class_name, ctor,
      JS_PROP_C_W_E);
}

void
_gum_quick_file_flush (GumQuickFile * self)
{
  (void) self;
}

void
_gum_quick_file_dispose (GumQuickFile * self)
{
  (void) self;
}

void
_gum_quick_file_finalize (GumQuickFile * self)
{
  (void) self;
}

static GumQuickFile *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "file");
}

GUMJS_DEFINE_FUNCTION (gumjs_file_read_all_bytes)
{
  const gchar * filename;
  gchar * contents;
  gsize length;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "s", &filename))
    return JS_EXCEPTION;

  if (!g_file_get_contents (filename, &contents, &length, &error))
    return _gum_quick_throw_error (ctx, &error);

  return _gum_quick_array_buffer_new_external (ctx, core, (uint8_t *) contents,
      length, _gum_quick_array_buffer_free, contents, TRUE, TRUE);
}

static JSValue
gum_file_bytes_to_utf8_string (JSContext * ctx,
                               const gchar * data,
                               gsize len)
{
  const guint8 * end = NULL;

  if (_gum_quick_utf8_validate ((const guint8 *) data, len,
      GUM_UTF8_VALIDATE_DEFAULT, &end))
  {
    return JS_NewStringLen (ctx, data, len);
  }

  return _gum_quick_throw (ctx,
      "can't decode byte 0x%02x in position %" G_GSIZE_FORMAT,
      *end, (gsize) (end - (const guint8 *) data));
}

GUMJS_DEFINE_FUNCTION (gumjs_file_read_all_text)
{
  JSValue result;
  const gchar * filename;
  gchar * contents;
  gsize length;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "s", &filename))
    return JS_EXCEPTION;

  if (!g_file_get_contents (filename, &contents, &length, &error))
    return _gum_quick_throw_error (ctx, &error);

  result = gum_file_bytes_to_utf8_string (ctx, contents, length);
  g_free (contents);
  return result;
}

static gboolean
gum_file_write_buffer (const gchar * filename,
                       const guint8 * data,
                       gsize size,
                       gboolean atomic,
                       GError ** error)
{
  if (atomic)
  {
    if (size > (gsize) G_MAXSSIZE)
    {
      g_set_error_literal (error, G_FILE_ERROR, G_FILE_ERROR_NOSPC,
          "file write size exceeds maximum supported length");
      return FALSE;
    }
    return g_file_set_contents (filename,
        (data != NULL) ? (const gchar *) data : "", (gssize) size, error);
  }

  {
    FILE * fp = g_fopen (filename, "wb");
    if (fp == NULL)
    {
      int saved = errno;
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
          "Failed to open file '%s' for writing: %s", filename,
          g_strerror (saved));
      return FALSE;
    }
    if (size > 0 && fwrite (data, 1, size, fp) != size)
    {
      int saved = errno;
      fclose (fp);
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
          "Failed to write file '%s': %s", filename, g_strerror (saved));
      return FALSE;
    }
    if (fclose (fp) != 0)
    {
      int saved = errno;
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
          "Failed to close file '%s': %s", filename, g_strerror (saved));
      return FALSE;
    }
    return TRUE;
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_file_write_all_bytes)
{
  const gchar * filename;
  GBytes * bytes;
  JSValue opts_val = JS_NULL;
  gboolean atomic = FALSE;
  gconstpointer data;
  gsize size;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "sB|O?", &filename, &bytes, &opts_val))
    return JS_EXCEPTION;
  if (!_gum_quick_opt_bool (ctx, opts_val, "atomic", &atomic))
    return JS_EXCEPTION;

  data = g_bytes_get_data (bytes, &size);

  if (!gum_file_write_buffer (filename, data, size, atomic, &error))
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_write_all_text)
{
  const gchar * filename;
  JSValue text_val;
  JSValue opts_val = JS_NULL;
  gboolean atomic = FALSE;
  const char * text;
  size_t len = 0;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "sv|O?", &filename, &text_val, &opts_val))
    return JS_EXCEPTION;
  if (!JS_IsString (text_val))
    return _gum_quick_throw_literal (ctx, "expected a string");
  if (!_gum_quick_opt_bool (ctx, opts_val, "atomic", &atomic))
    return JS_EXCEPTION;

  text = JS_ToCStringLen (ctx, &len, text_val);
  if (text == NULL)
    return JS_EXCEPTION;

  if (!_gum_quick_utf8_validate ((const guint8 *) text, len,
      GUM_UTF8_VALIDATE_DEFAULT, NULL))
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_literal (ctx, "invalid UTF-8 string");
  }

  if (!gum_file_write_buffer (filename, (const guint8 *) text, len, atomic,
      &error))
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_error (ctx, &error);
  }

  JS_FreeCString (ctx, text);
  return JS_UNDEFINED;
}

static gboolean
gum_file_get (JSContext * ctx,
              JSValueConst val,
              GumQuickCore * core,
              GumQuickResource ** out_res,
              GumFile ** file)
{
  GumQuickResource * res = NULL;
  GumFile * f = NULL;

  if (!_gum_quick_resource_unwrap (ctx, val,
      gumjs_get_parent_module (core)->file_class, core, TRUE, &res,
      (gpointer *) &f))
    return FALSE;

  if (f == NULL || f->handle == NULL)
  {
    _gum_quick_throw_literal (ctx, "file is closed");
    return FALSE;
  }

  if (out_res != NULL)
    *out_res = res;
  if (file != NULL)
    *file = f;
  return TRUE;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_file_construct)
{
  JSValue wrapper = JS_NULL;
  const gchar * filename, * mode;
  FILE * handle;
  GumFile * file;

  if (!_gum_quick_args_parse (args, "ss", &filename, &mode))
    goto propagate_exception;

  wrapper = _gum_quick_create_instance (ctx, new_target,
      gumjs_get_parent_module (core)->file_class, core);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  if (g_file_test (filename, G_FILE_TEST_IS_DIR))
  {
    _gum_quick_throw_errno (ctx, EISDIR, "%s", g_strerror (EISDIR));
    goto propagate_exception;
  }

  handle = g_fopen (filename, mode);
  if (handle == NULL)
    goto fopen_failed;

#ifdef FD_CLOEXEC
  {
    int fd = fileno (handle);
    if (fd >= 0)
    {
      int flags = fcntl (fd, F_GETFD);
      if (flags >= 0)
        fcntl (fd, F_SETFD, flags | FD_CLOEXEC);
    }
  }
#endif

  file = g_new0 (GumFile, 1);
  file->handle = handle;

  _gum_quick_resource_new (core, wrapper, file, &gum_quick_file_ops, NULL,
      GUM_QUICK_RESOURCE_FLAG_NONE);

  return wrapper;

fopen_failed:
  {
    int saved = errno;
    _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
    goto propagate_exception;
  }
propagate_exception:
  {
    JS_FreeValue (ctx, wrapper);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_file_tell)
{
  GumFile * self;
  GumFileOffset pos;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  pos = gum_ftello (self->handle);
  if (pos < 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  return JS_NewInt64 (ctx, (int64_t) pos);
}

GUMJS_DEFINE_FUNCTION (gumjs_file_seek)
{
  GumFile * self;
  gint64 offset;
  gint whence = SEEK_SET;
  GumFileOffset pos;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "q|i", &offset, &whence))
    return JS_EXCEPTION;
  if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
    return _gum_quick_throw_literal (ctx, "invalid seek whence");

  if (gum_fseeko (self->handle, (GumFileOffset) offset, whence) == -1)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  pos = gum_ftello (self->handle);
  return JS_NewInt64 (ctx, (int64_t) (pos >= 0 ? pos : 0));
}

#define GUM_FILE_READ_CHUNK_INIT 65536
#define GUM_FILE_PIPE_CHUNK_INIT 4096

static gboolean
gum_file_read_data (GumFile * self,
                    gboolean read_all,
                    gsize max_bytes,
                    guint8 ** out_data,
                    gsize * out_len,
                    gsize * out_cap,
                    int * out_errno)
{
  FILE * handle = self->handle;
  gsize cap, len = 0;
  gsize limit;
  guint8 * buf;

  *out_data = NULL;
  *out_len = 0;
  *out_cap = 0;
  *out_errno = 0;

  if (!read_all && max_bytes == 0)
    return TRUE;

  if (read_all)
  {
    gsize avail = gum_file_query_num_bytes_available (self);
    limit = (gsize) G_MAXINT32;
    if (avail > limit)
    {
      *out_errno = ENOMEM;
      return FALSE;
    }
    cap = (avail > 0) ? avail : GUM_FILE_PIPE_CHUNK_INIT;
  }
  else
  {
    if (max_bytes > (gsize) G_MAXINT32)
    {
      *out_errno = ENOMEM;
      return FALSE;
    }
    limit = max_bytes;
    cap = MIN (max_bytes, (gsize) GUM_FILE_READ_CHUNK_INIT);
  }

  buf = g_try_malloc (cap);
  if (buf == NULL)
  {
    *out_errno = ENOMEM;
    return FALSE;
  }

  clearerr (handle);
  while (len < limit)
  {
    gsize want, n;

    if (len == cap)
    {
      gsize next_cap = (cap <= limit / 2) ? cap * 2 : limit;
      guint8 * grown = g_try_realloc (buf, next_cap);
      if (grown == NULL)
      {
        g_free (buf);
        *out_errno = ENOMEM;
        return FALSE;
      }
      buf = grown;
      cap = next_cap;
    }

    want = MIN (cap - len, limit - len);
    n = fread (buf + len, 1, want, handle);
    len += n;

    if (ferror (handle))
    {
      *out_errno = errno;
      g_free (buf);
      return FALSE;
    }
    if (n < want)
      break;
  }

  *out_data = buf;
  *out_len = len;
  *out_cap = cap;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_read_bytes)
{
  JSValue result;
  GumFile * self;
  gboolean read_all;
  gsize n = 0;
  guint8 * data = NULL;
  gsize len = 0, cap = 0;
  int err = 0;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  read_all = (args->count == 0 || JS_IsUndefined (args->elements[0]));
  if (!read_all)
  {
    if (!_gum_quick_args_parse (args, "Z", &n))
      return JS_EXCEPTION;
    if (n > (gsize) G_MAXINT32)
      return _gum_quick_throw_literal (ctx, "read size too large");
  }

  if (!gum_file_read_data (self, read_all, n, &data, &len, &cap, &err))
    return _gum_quick_throw_errno (ctx, err, "%s",
        err == ENOMEM ? "out of memory" : g_strerror (err));

  {
    gpointer buf_slot = data;
    result = _gum_quick_array_buffer_new_take_slice (ctx, core, &buf_slot, cap,
        len);
    g_free (buf_slot);
  }

  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_read_text)
{
  JSValue result;
  GumFile * self;
  gboolean read_all;
  gsize n = 0;
  GumFileOffset start_pos;
  guint8 * data = NULL;
  gsize len = 0, cap = 0;
  int err = 0;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  read_all = (args->count == 0 || JS_IsUndefined (args->elements[0]));
  if (!read_all)
  {
    if (!_gum_quick_args_parse (args, "Z", &n))
      return JS_EXCEPTION;
    if (n > (gsize) G_MAXINT32)
      return _gum_quick_throw_literal (ctx, "read size too large");
  }

  start_pos = gum_ftello (self->handle);
  if (!gum_file_read_data (self, read_all, n, &data, &len, &cap, &err))
    return _gum_quick_throw_errno (ctx, err, "%s",
        err == ENOMEM ? "out of memory" : g_strerror (err));

  if (len == 0)
  {
    g_free (data);
    return JS_NewString (ctx, "");
  }

  result = gum_file_bytes_to_utf8_string (ctx, (const gchar *) data, len);
  if (JS_IsException (result) && start_pos >= 0)
    gum_fseeko (self->handle, start_pos, SEEK_SET);

  g_free (data);
  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_read_line)
{
  JSValue result;
  GumFile * self;
  GumFileOffset start_pos;
  gsize offset = 0, capacity = 256;
  gchar * buffer;
  int ch;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  buffer = g_try_malloc (capacity);
  if (buffer == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  start_pos = gum_ftello (self->handle);
  clearerr (self->handle);

  /* Byte-wise scan preserves embedded NUL bytes instead of fgets+strlen truncation. */
  while ((ch = fgetc (self->handle)) != EOF)
  {
    if (offset == capacity)
    {
      gsize next_cap;
      gchar * grown;

      if (capacity >= (gsize) G_MAXINT32)
      {
        g_free (buffer);
        return _gum_quick_throw_literal (ctx, "line exceeds maximum length");
      }
      next_cap = (capacity <= (gsize) G_MAXINT32 / 2)
          ? capacity * 2
          : (gsize) G_MAXINT32;
      grown = g_try_realloc (buffer, next_cap);
      if (grown == NULL)
      {
        g_free (buffer);
        return _gum_quick_throw_literal (ctx, "out of memory");
      }
      buffer = grown;
      capacity = next_cap;
    }

    buffer[offset++] = (gchar) ch;
    if (ch == '\n')
      break;
  }

  if (ferror (self->handle))
  {
    int saved = errno;
    g_free (buffer);
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  if (offset == 0)
  {
    g_free (buffer);
    return JS_NULL;
  }

  result = gum_file_bytes_to_utf8_string (ctx, buffer, offset);
  if (JS_IsException (result) && start_pos >= 0)
    gum_fseeko (self->handle, start_pos, SEEK_SET);

  g_free (buffer);
  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_write)
{
  GumFile * self;
  GBytes * bytes;
  gconstpointer data;
  gsize size;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "B~", &bytes))
    return JS_EXCEPTION;

  data = g_bytes_get_data (bytes, &size);
  if (size > 0 && fwrite (data, size, 1, self->handle) != 1)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_flush)
{
  GumFile * self;

  if (!gum_file_get (ctx, this_val, core, NULL, &self))
    return JS_EXCEPTION;

  if (fflush (self->handle) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_close)
{
  GumQuickResource * res;
  GError * error = NULL;

  if (!gum_file_get (ctx, this_val, core, &res, NULL))
    return JS_EXCEPTION;

  if (!gum_quick_resource_close_sync (res, &error))
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_dispose)
{
  GumQuickResource * res = NULL;
  GError * error = NULL;

  if (!_gum_quick_resource_unwrap (ctx, this_val,
      gumjs_get_parent_module (core)->file_class, core, FALSE, &res, NULL))
    return JS_EXCEPTION;

  if (!gum_quick_resource_close_sync (res, &error))
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}

static gboolean
gum_file_close_sync (gpointer handle,
                     GError ** error)
{
  GumFile * self = handle;
  FILE * fp = g_steal_pointer (&self->handle);

  if (fp != NULL && fclose (fp) != 0)
  {
    int saved = errno;
    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
        "%s", g_strerror (saved));
    return FALSE;
  }
  return TRUE;
}

static void
gum_file_destroy (gpointer handle)
{
  GumFile * self = handle;
  g_clear_pointer (&self->handle, fclose);
  g_free (self);
}

static gsize
gum_file_query_num_bytes_available (GumFile * self)
{
  FILE * handle = self->handle;
  GumFileOffset offset, size;

  offset = gum_ftello (handle);
  if (offset < 0)
    return 0;

  if (gum_fseeko (handle, 0, SEEK_END) != 0)
    return 0;
  size = gum_ftello (handle);
  gum_fseeko (handle, offset, SEEK_SET);

  if (size < 0 || size <= offset)
    return 0;

  return (gsize) (size - offset);
}

static gboolean
gum_file_parse_encoding (JSContext * ctx,
                         JSValueConst val,
                         gboolean * out_as_text)
{
  const gchar * enc = NULL;
  gboolean ok = FALSE;

  if (!JS_IsString (val))
  {
    JS_ThrowTypeError (ctx, "encoding must be a string");
    return FALSE;
  }
  if (!_gum_quick_string_get (ctx, val, &enc))
    return FALSE;

  if (g_ascii_strcasecmp (enc, "utf8") == 0 ||
      g_ascii_strcasecmp (enc, "utf-8") == 0)
  {
    *out_as_text = TRUE;
    ok = TRUE;
  }
  else if (g_ascii_strcasecmp (enc, "binary") == 0)
  {
    *out_as_text = FALSE;
    ok = TRUE;
  }
  else
  {
    JS_ThrowTypeError (ctx,
        "unsupported encoding '%s' (expected 'utf8' or 'binary')", enc);
  }

  JS_FreeCString (ctx, enc);
  return ok;
}

static gboolean
gum_file_parse_write_options (JSContext * ctx,
                              JSValueConst opts_val,
                              gboolean * out_make_backup,
                              GFileCreateFlags * out_create_flags)
{
  gboolean make_backup = FALSE;
  gboolean is_private = FALSE;

  if (!_gum_quick_opt_bool (ctx, opts_val, "makeBackup", &make_backup) ||
      !_gum_quick_opt_bool (ctx, opts_val, "private", &is_private))
    return FALSE;

  *out_make_backup = make_backup;
  if (is_private)
    *out_create_flags |= G_FILE_CREATE_PRIVATE;
  return TRUE;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_file_read_contents)
{
  const gchar * path;
  JSValue options_val = JS_UNDEFINED;
  gboolean as_text = FALSE;
  GumQuickAsyncCancel cancel = { JS_UNDEFINED, NULL, FALSE };
  GumQuickPromise * p;
  JSValue promise;
  GFile * file;

  if (!_gum_quick_args_parse (args, "s|v", &path, &options_val))
    return JS_EXCEPTION;

  if (JS_IsString (options_val))
  {
    if (!gum_file_parse_encoding (ctx, options_val, &as_text))
      return JS_EXCEPTION;
  }
  else
  {
    JSValueConst plain_opts;

    if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
      return JS_EXCEPTION;

    plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
        &cancel);
    if (!JS_IsUndefined (plain_opts))
    {
      JSValue enc_val = JS_GetPropertyStr (ctx, plain_opts, "encoding");
      if (JS_IsException (enc_val))
      {
        _gum_quick_cancel_options_clear (ctx, core, &cancel);
        return JS_EXCEPTION;
      }
      if (!JS_IsUndefined (enc_val) && !JS_IsNull (enc_val))
      {
        gboolean ok = gum_file_parse_encoding (ctx, enc_val, &as_text);
        JS_FreeValue (ctx, enc_val);
        if (!ok)
        {
          _gum_quick_cancel_options_clear (ctx, core, &cancel);
          return JS_EXCEPTION;
        }
      }
      else
      {
        JS_FreeValue (ctx, enc_val);
      }
    }
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  gum_quick_promise_set_user_data (p, GINT_TO_POINTER (as_text), NULL);

  file = g_file_new_for_path (path);
  g_file_load_contents_async (file, gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_read_contents_finish, p);
  g_object_unref (file);

  return promise;
}

typedef struct
{
  gboolean as_text;
  gchar * contents;
  gsize length;
} GumReadContentsBuild;

static JSValue
gum_quick_read_contents_build (JSContext * ctx,
                               GumQuickCore * core,
                               gpointer user_data)
{
  GumReadContentsBuild * b = user_data;
  JSValue val;

  if (b->as_text)
  {
    val = gum_file_bytes_to_utf8_string (ctx,
        b->contents != NULL ? b->contents : "", b->length);
    g_clear_pointer (&b->contents, g_free);
  }
  else if (b->length == 0)
  {
    g_clear_pointer (&b->contents, g_free);
    val = JS_NewArrayBufferCopy (ctx, NULL, 0);
  }
  else
  {
    gchar * stolen = g_steal_pointer (&b->contents);
    val = _gum_quick_array_buffer_new_external (ctx, core, (uint8_t *) stolen,
        b->length, _gum_quick_array_buffer_free, stolen, TRUE, TRUE);
  }

  return val;
}

static void
gum_quick_read_contents_finish (GObject * source,
                                GAsyncResult * result,
                                GumQuickPromise * p)
{
  GumReadContentsBuild b = {
    .as_text = GPOINTER_TO_INT (gum_quick_promise_get_user_data (p)),
    .contents = NULL,
    .length = 0,
  };
  GError * error = NULL;

  g_file_load_contents_finish (G_FILE (source), result, &b.contents, &b.length,
      NULL, &error);

  if (error != NULL)
  {
    g_free (b.contents);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_read_contents_build, &b);
  g_free (b.contents);
  gum_quick_promise_unref (p);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_file_replace_contents)
{
  const gchar * path;
  GBytes * bytes;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gboolean make_backup = FALSE;
  GFileCreateFlags create_flags = G_FILE_CREATE_REPLACE_DESTINATION;
  GumQuickPromise * p;
  JSValue promise;
  GFile * file;

  if (!_gum_quick_args_parse (args, "sB~|v", &path, &bytes, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
      &cancel);
  if (!gum_file_parse_write_options (ctx, plain_opts, &make_backup,
      &create_flags))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  file = g_file_new_for_path (path);
  g_file_replace_contents_bytes_async (file, bytes, NULL, make_backup,
      create_flags, gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_replace_contents_finish, p);
  g_object_unref (file);

  return promise;
}

static void
gum_quick_replace_contents_finish (GObject * source,
                                   GAsyncResult * result,
                                   GumQuickPromise * p)
{
  GError * error = NULL;

  g_file_replace_contents_finish (G_FILE (source), result, NULL, &error);

  if (error != NULL)
    _gum_quick_promise_reject_take_error (p, &error);
  else
    gum_quick_promise_resolve_js (p, JS_UNDEFINED);
  gum_quick_promise_unref (p);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_file_open_read)
{
  const gchar * path;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  JSValue promise;
  GFile * file;

  if (!_gum_quick_args_parse (args, "s|v", &path, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  file = g_file_new_for_path (path);
  g_file_read_async (file, G_PRIORITY_DEFAULT,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_open_read_finish, p);
  g_object_unref (file);

  return promise;
}

static JSValue
gum_quick_open_read_build (JSContext * ctx,
                           GumQuickCore * core,
                           gpointer user_data)
{
  GFileInputStream ** fis_slot = user_data;
  GFileInputStream * fis = g_steal_pointer (fis_slot);
  JSValue stream;

  (void) ctx;
  stream = _gum_quick_stream_wrap_input (core, G_INPUT_STREAM (fis), NULL);
  g_object_unref (fis);
  return stream;
}

static void
gum_quick_open_read_finish (GObject * source,
                            GAsyncResult * result,
                            GumQuickPromise * p)
{
  GError * error = NULL;
  GFileInputStream * fis;

  fis = g_file_read_finish (G_FILE (source), result, &error);
  if (error != NULL)
  {
    g_clear_object (&fis);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_open_read_build, &fis);
  if (fis != NULL)
  {
    g_input_stream_close (G_INPUT_STREAM (fis), NULL, NULL);
    g_object_unref (fis);
  }
  gum_quick_promise_unref (p);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_file_open_write)
{
  const gchar * path;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gboolean append = FALSE;
  gboolean make_backup = FALSE;
  GFileCreateFlags create_flags = G_FILE_CREATE_NONE;
  GumQuickPromise * p;
  JSValue promise;
  GFile * file;

  if (!_gum_quick_args_parse (args, "s|v", &path, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
      &cancel);
  if (!_gum_quick_opt_bool (ctx, plain_opts, "append", &append) ||
      !gum_file_parse_write_options (ctx, plain_opts, &make_backup,
          &create_flags))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }
  if (append && make_backup)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx,
        "append mode does not support makeBackup");
  }

  if (!append)
    create_flags |= G_FILE_CREATE_REPLACE_DESTINATION;

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  gum_quick_promise_set_user_data (p, GINT_TO_POINTER (append), NULL);

  file = g_file_new_for_path (path);
  if (append)
  {
    g_file_append_to_async (file, create_flags, G_PRIORITY_DEFAULT,
        gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_open_write_finish, p);
  }
  else
  {
    g_file_replace_async (file, NULL, make_backup, create_flags,
        G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_open_write_finish, p);
  }
  g_object_unref (file);

  return promise;
}

static JSValue
gum_quick_open_write_build (JSContext * ctx,
                            GumQuickCore * core,
                            gpointer user_data)
{
  GFileOutputStream ** fos_slot = user_data;
  GFileOutputStream * fos = g_steal_pointer (fos_slot);
  JSValue stream;

  (void) ctx;
  stream = _gum_quick_stream_wrap_output (core, G_OUTPUT_STREAM (fos), NULL);
  g_object_unref (fos);
  return stream;
}

static void
gum_quick_open_write_finish (GObject * source,
                             GAsyncResult * result,
                             GumQuickPromise * p)
{
  gboolean append = GPOINTER_TO_INT (gum_quick_promise_get_user_data (p));
  GError * error = NULL;
  GFileOutputStream * fos;

  fos = append
      ? g_file_append_to_finish (G_FILE (source), result, &error)
      : g_file_replace_finish (G_FILE (source), result, &error);
  if (error != NULL)
  {
    g_clear_object (&fos);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_open_write_build, &fos);
  if (fos != NULL)
  {
    /* If VM flushed before wrap, close with a cancelled cancellable so
     * g_file_replace_async does not commit or leak a .goutputstream-* file. */
    GCancellable * aborted = g_cancellable_new ();
    g_cancellable_cancel (aborted);
    g_output_stream_close (G_OUTPUT_STREAM (fos), aborted, NULL);
    g_object_unref (aborted);
    g_object_unref (fos);
  }
  gum_quick_promise_unref (p);
}
