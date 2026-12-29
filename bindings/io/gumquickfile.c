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
GUMJS_DECLARE_FINALIZER (gumjs_file_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_file_tell)
GUMJS_DECLARE_FUNCTION (gumjs_file_seek)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_line)
GUMJS_DECLARE_FUNCTION (gumjs_file_write)
GUMJS_DECLARE_FUNCTION (gumjs_file_flush)
GUMJS_DECLARE_FUNCTION (gumjs_file_close)

static GumFile * gum_file_new (FILE * handle);
static void gum_file_free (GumFile * self);
static gsize gum_file_query_num_bytes_available (GumFile * self);

static const JSClassDef gumjs_file_def =
{
  .class_name = "File",
  .finalizer = gumjs_file_finalize,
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
  JSValue ab;

  if (!_gum_quick_args_parse (args, "s", &filename))
    return JS_EXCEPTION;

  if (!g_file_get_contents (filename, &contents, &length, &error))
    return _gum_quick_throw_error (ctx, &error);

  ab = JS_NewArrayBuffer (ctx, (uint8_t *) contents, length,
      _gum_quick_array_buffer_free, contents, FALSE);
  if (JS_IsException (ab))
    g_free (contents);
  return ab;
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

GUMJS_DEFINE_FUNCTION (gumjs_file_write_all_bytes)
{
  const gchar * filename;
  GBytes * bytes;
  gconstpointer data;
  gsize size;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "sB", &filename, &bytes))
    return JS_EXCEPTION;

  data = g_bytes_get_data (bytes, &size);

  /* Avoid g_file_set_contents_full(NONE): GLib 2.66 omits O_TRUNC (glib#2325). */
  if (!g_file_set_contents (filename, data, (gssize) size, &error))
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_write_all_text)
{
  const gchar * filename;
  JSValue text_val;
  const char * text;
  size_t len = 0;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "sv", &filename, &text_val))
    return JS_EXCEPTION;
  if (!JS_IsString (text_val))
    return _gum_quick_throw_literal (ctx, "expected a string");

  text = JS_ToCStringLen (ctx, &len, text_val);
  if (text == NULL)
    return JS_EXCEPTION;

  if (!_gum_quick_utf8_validate ((const guint8 *) text, len,
      GUM_UTF8_VALIDATE_DEFAULT, NULL))
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_literal (ctx, "invalid UTF-8 string");
  }

  if (!g_file_set_contents (filename, text, (gssize) len, &error))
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
              GumFile ** file)
{
  GumFile * f;

  if (!_gum_quick_unwrap (ctx, val, gumjs_get_parent_module (core)->file_class,
      core, (gpointer *) &f))
    return FALSE;

  if (f->handle == NULL)
  {
    _gum_quick_throw_literal (ctx, "file is closed");
    return FALSE;
  }

  *file = f;
  return TRUE;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_file_construct)
{
  JSValue wrapper = JS_NULL;
  const gchar * filename, * mode;
  JSValue proto;
  FILE * handle;
  GumFile * file;

  if (!_gum_quick_args_parse (args, "ss", &filename, &mode))
    goto propagate_exception;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  if (JS_IsException (proto))
    goto propagate_exception;
  wrapper = JS_NewObjectProtoClass (ctx, proto,
      gumjs_get_parent_module (core)->file_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    goto propagate_exception;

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

  file = gum_file_new (handle);

  JS_SetOpaque (wrapper, file);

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

GUMJS_DEFINE_FINALIZER (gumjs_file_finalize)
{
  GumFile * f;

  f = JS_GetOpaque (val, gumjs_get_parent_module (core)->file_class);
  if (f == NULL)
    return;

  gum_file_free (f);
}

GUMJS_DEFINE_FUNCTION (gumjs_file_tell)
{
  GumFile * self;
  GumFileOffset pos;

  if (!gum_file_get (ctx, this_val, core, &self))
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
  gssize offset;
  gint whence;

  if (!gum_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  whence = SEEK_SET;
  if (!_gum_quick_args_parse (args, "z|i", &offset, &whence))
    return JS_EXCEPTION;

  if (gum_fseeko (self->handle, (GumFileOffset) offset, whence) == -1)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  return JS_NewInt64 (ctx, 0);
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

  if (!gum_file_get (ctx, this_val, core, &self))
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

  if (len == 0)
  {
    g_free (data);
    return JS_NewArrayBufferCopy (ctx, NULL, 0);
  }

  if (len < cap / 2)
  {
    result = JS_NewArrayBufferCopy (ctx, data, len);
    g_free (data);
    return result;
  }

  result = JS_NewArrayBuffer (ctx, data, len, _gum_quick_array_buffer_free,
      data, FALSE);
  if (JS_IsException (result))
    g_free (data);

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

  if (!gum_file_get (ctx, this_val, core, &self))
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

  if (!gum_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  buffer = g_try_malloc (capacity);
  if (buffer == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  start_pos = gum_ftello (self->handle);
  clearerr (self->handle);

  while (TRUE)
  {
    gsize avail = capacity - offset;
    int chunk = (avail > (gsize) INT_MAX) ? INT_MAX : (int) avail;
    gsize num_bytes_read;

    if (fgets (buffer + offset, chunk, self->handle) == NULL)
      break;

    num_bytes_read = strlen (buffer + offset);
    offset += num_bytes_read;

    if (offset > 0 && buffer[offset - 1] == '\n')
      break;

    if (offset == capacity - 1)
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
    else
    {
      break;
    }
  }

  if (ferror (self->handle))
  {
    int saved = errno;
    g_free (buffer);
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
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

  if (!gum_file_get (ctx, this_val, core, &self))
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

  if (!gum_file_get (ctx, this_val, core, &self))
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
  GumFile * self;
  FILE * handle;

  if (!gum_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  handle = g_steal_pointer (&self->handle);
  if (fclose (handle) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "%s", g_strerror (saved));
  }

  return JS_UNDEFINED;
}

static GumFile *
gum_file_new (FILE * handle)
{
  GumFile * file;

  file = g_new (GumFile, 1);
  file->handle = handle;

  return file;
}

static void
gum_file_free (GumFile * self)
{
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

static void
gum_quick_read_contents_finish (GObject * source,
                                GAsyncResult * result,
                                GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  gboolean as_text = GPOINTER_TO_INT (gum_quick_promise_get_user_data (p));
  gchar * contents = NULL;
  gsize length = 0;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue val;

  g_file_load_contents_finish (G_FILE (source), result, &contents, &length,
      NULL, &error);

  if (error != NULL)
  {
    g_free (contents);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  if (ctx == NULL)
  {
    g_free (contents);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);

  if (as_text)
  {
    val = gum_file_bytes_to_utf8_string (ctx,
        contents != NULL ? contents : "", length);
    g_free (contents);
  }
  else if (length == 0)
  {
    g_free (contents);
    val = JS_NewArrayBufferCopy (ctx, NULL, 0);
  }
  else
  {
    val = JS_NewArrayBuffer (ctx, (uint8_t *) contents, length,
        _gum_quick_array_buffer_free, contents, FALSE);
    if (JS_IsException (val))
      g_free (contents);
  }

  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_reject_js (p, exc);
  }
  else
  {
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_resolve_js (p, val);
  }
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

static void
gum_quick_open_read_finish (GObject * source,
                            GAsyncResult * result,
                            GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  GError * error = NULL;
  GFileInputStream * fis;
  GumQuickScope scope;
  JSValue stream;

  fis = g_file_read_finish (G_FILE (source), result, &error);
  if (error != NULL)
  {
    g_clear_object (&fis);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  if (core == NULL || core->ctx == NULL)
  {
    g_clear_object (&fis);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  stream = _gum_quick_stream_wrap_input (core, G_INPUT_STREAM (fis), NULL);
  g_clear_object (&fis);
  if (JS_IsException (stream))
  {
    JSValue exc = JS_GetException (core->ctx);
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_reject_js (p, exc);
  }
  else
  {
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_resolve_js (p, stream);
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

static void
gum_quick_open_write_finish (GObject * source,
                             GAsyncResult * result,
                             GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  gboolean append = GPOINTER_TO_INT (gum_quick_promise_get_user_data (p));
  GError * error = NULL;
  GFileOutputStream * fos;
  GumQuickScope scope;
  JSValue stream;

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

  if (core == NULL || core->ctx == NULL)
  {
    g_clear_object (&fos);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  stream = _gum_quick_stream_wrap_output (core, G_OUTPUT_STREAM (fos), NULL);
  g_clear_object (&fos);
  if (JS_IsException (stream))
  {
    JSValue exc = JS_GetException (core->ctx);
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_reject_js (p, exc);
  }
  else
  {
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_resolve_js (p, stream);
  }
  gum_quick_promise_unref (p);
}
