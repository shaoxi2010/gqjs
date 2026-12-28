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
typedef struct _GumQuickReadContentsOperation GumQuickReadContentsOperation;
typedef struct _GumQuickReplaceContentsOperation
    GumQuickReplaceContentsOperation;
typedef struct _GumQuickOpenReadOperation GumQuickOpenReadOperation;
typedef struct _GumQuickOpenWriteOperation GumQuickOpenWriteOperation;

struct _GumFile
{
  FILE * handle;
};

struct _GumQuickReadContentsOperation
{
  GumQuickModuleOperation operation;
  gchar * path;
  gboolean as_text;
};

struct _GumQuickReplaceContentsOperation
{
  GumQuickModuleOperation operation;
  gchar * path;
  GBytes * bytes;
  gboolean make_backup;
  GFileCreateFlags create_flags;
};

struct _GumQuickOpenReadOperation
{
  GumQuickModuleOperation operation;
  gchar * path;
};

struct _GumQuickOpenWriteOperation
{
  GumQuickModuleOperation operation;
  gchar * path;
  gboolean append;
  gboolean make_backup;
  GFileCreateFlags create_flags;
};

GUMJS_DECLARE_FUNCTION (gumjs_file_read_all_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_all_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_read_contents)
static void gum_quick_read_contents_op_dispose (
    GumQuickReadContentsOperation * self);
static void gum_quick_read_contents_op_start (
    GumQuickReadContentsOperation * self);
static void gum_quick_read_contents_op_finish (GObject * source,
    GAsyncResult * result, GumQuickReadContentsOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_file_write_all_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_file_write_all_text)
GUMJS_DECLARE_FUNCTION (gumjs_file_replace_contents)
static void gum_quick_replace_contents_op_dispose (
    GumQuickReplaceContentsOperation * self);
static void gum_quick_replace_contents_op_start (
    GumQuickReplaceContentsOperation * self);
static void gum_quick_replace_contents_op_finish (GObject * source,
    GAsyncResult * result, GumQuickReplaceContentsOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_file_open_read)
static void gum_quick_open_read_op_dispose (GumQuickOpenReadOperation * self);
static void gum_quick_open_read_op_start (GumQuickOpenReadOperation * self);
static void gum_quick_open_read_op_finish (GObject * source,
    GAsyncResult * result, GumQuickOpenReadOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_file_open_write)
static void gum_quick_open_write_op_dispose (GumQuickOpenWriteOperation * self);
static void gum_quick_open_write_op_start (GumQuickOpenWriteOperation * self);
static void gum_quick_open_write_op_finish (GObject * source,
    GAsyncResult * result, GumQuickOpenWriteOperation * self);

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
  JS_CFUNC_DEF ("_readContents", 3, gumjs_file_read_contents),
  JS_CFUNC_DEF ("writeAllBytes", 2, gumjs_file_write_all_bytes),
  JS_CFUNC_DEF ("writeAllText", 2, gumjs_file_write_all_text),
  JS_CFUNC_DEF ("_replaceContents", 5, gumjs_file_replace_contents),
  JS_CFUNC_DEF ("_openRead", 2, gumjs_file_open_read),
  JS_CFUNC_DEF ("_openWrite", 5, gumjs_file_open_write),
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

  _gum_quick_object_manager_init (&self->objects, self, core);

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
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_file_dispose (GumQuickFile * self)
{
  _gum_quick_object_manager_free (&self->objects);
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

GUMJS_DEFINE_FUNCTION (gumjs_file_read_contents)
{
  GumQuickFile * self = gumjs_get_parent_module (core);
  const gchar * path;
  gboolean as_text = FALSE;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickReadContentsOperation * op;

  if (!_gum_quick_args_parse (args, "stF|V?", &path, &as_text, &callback,
      &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  op = _gum_quick_module_operation_new (GumQuickReadContentsOperation, self,
      callback, gum_quick_read_contents_op_start,
      gum_quick_read_contents_op_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->path = g_strdup (path);
  op->as_text = as_text;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_read_contents_op_dispose (GumQuickReadContentsOperation * self)
{
  g_free (self->path);
}

static void
gum_quick_read_contents_op_start (GumQuickReadContentsOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GFile * file;

  file = g_file_new_for_path (self->path);
  g_file_load_contents_async (file, op->cancellable,
      (GAsyncReadyCallback) gum_quick_read_contents_op_finish, self);
  g_object_unref (file);
}

static void
gum_quick_read_contents_op_finish (GObject * source,
                                   GAsyncResult * result,
                                   GumQuickReadContentsOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  gchar * contents = NULL;
  gsize length = 0;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  g_file_load_contents_finish (G_FILE (source), result, &contents, &length,
      NULL, &error);

  _gum_quick_scope_enter (&scope, core);

  if (error != NULL)
  {
    g_free (contents);
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }
  else if (self->as_text)
  {
    argv[1] = gum_file_bytes_to_utf8_string (ctx,
        contents != NULL ? contents : "", length);
    g_free (contents);
    if (JS_IsException (argv[1]))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
    }
  }
  else
  {
    if (length == 0)
    {
      g_free (contents);
      argv[1] = JS_NewArrayBufferCopy (ctx, NULL, 0);
    }
    else
    {
      argv[1] = JS_NewArrayBuffer (ctx, (uint8_t *) contents, length,
          _gum_quick_array_buffer_free, contents, FALSE);
      if (JS_IsException (argv[1]))
        g_free (contents);
    }
    if (JS_IsException (argv[1]))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
    }
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 2, argv);
  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_file_replace_contents)
{
  GumQuickFile * self = gumjs_get_parent_module (core);
  const gchar * path;
  GBytes * bytes;
  gboolean make_backup = FALSE;
  guint flags_mask = 0;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GFileCreateFlags create_flags = G_FILE_CREATE_REPLACE_DESTINATION;
  GumQuickReplaceContentsOperation * op;

  if (!_gum_quick_args_parse (args, "sB~tuF|V?", &path, &bytes, &make_backup,
      &flags_mask, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  if ((flags_mask & 1u) != 0)
    create_flags |= G_FILE_CREATE_PRIVATE;

  op = _gum_quick_module_operation_new (GumQuickReplaceContentsOperation, self,
      callback, gum_quick_replace_contents_op_start,
      gum_quick_replace_contents_op_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->path = g_strdup (path);
  op->bytes = _gum_quick_args_steal_bytes (args, bytes);
  op->make_backup = make_backup;
  op->create_flags = create_flags;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_replace_contents_op_dispose (GumQuickReplaceContentsOperation * self)
{
  g_bytes_unref (self->bytes);
  g_free (self->path);
}

static void
gum_quick_replace_contents_op_start (GumQuickReplaceContentsOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GFile * file;

  file = g_file_new_for_path (self->path);
  g_file_replace_contents_bytes_async (file, self->bytes, NULL,
      self->make_backup, self->create_flags, op->cancellable,
      (GAsyncReadyCallback) gum_quick_replace_contents_op_finish, self);
  g_object_unref (file);
}

static void
gum_quick_replace_contents_op_finish (GObject * source,
                                      GAsyncResult * result,
                                      GumQuickReplaceContentsOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue err_val;

  g_file_replace_contents_finish (G_FILE (source), result, NULL, &error);

  _gum_quick_scope_enter (&scope, core);

  err_val = (error != NULL)
      ? _gum_quick_error_new_take_error (ctx, &error, core)
      : JS_NULL;
  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 1, &err_val);
  JS_FreeValue (ctx, err_val);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_file_open_read)
{
  GumQuickFile * self = gumjs_get_parent_module (core);
  const gchar * path;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickOpenReadOperation * op;

  if (!_gum_quick_args_parse (args, "sF|V?", &path, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  op = _gum_quick_module_operation_new (GumQuickOpenReadOperation, self,
      callback, gum_quick_open_read_op_start, gum_quick_open_read_op_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->path = g_strdup (path);
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_open_read_op_dispose (GumQuickOpenReadOperation * self)
{
  g_free (self->path);
}

static void
gum_quick_open_read_op_start (GumQuickOpenReadOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GFile * file;

  file = g_file_new_for_path (self->path);
  g_file_read_async (file, G_PRIORITY_DEFAULT, op->cancellable,
      (GAsyncReadyCallback) gum_quick_open_read_op_finish, self);
  g_object_unref (file);
}

static void
gum_quick_open_read_op_finish (GObject * source,
                               GAsyncResult * result,
                               GumQuickOpenReadOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GFileInputStream * fis;
  GumQuickScope scope;
  JSValue argv[2];

  fis = g_file_read_finish (G_FILE (source), result, &error);

  _gum_quick_scope_enter (&scope, core);

  if (error != NULL)
  {
    g_clear_object (&fis);
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }
  else
  {
    argv[1] = _gum_quick_stream_wrap_input (core, G_INPUT_STREAM (fis));
    g_object_unref (fis);
    if (JS_IsException (argv[1]))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
    }
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 2, argv);
  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_file_open_write)
{
  GumQuickFile * self = gumjs_get_parent_module (core);
  const gchar * path;
  gboolean append = FALSE;
  gboolean make_backup = FALSE;
  guint flags_mask = 0;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GFileCreateFlags create_flags;
  GumQuickOpenWriteOperation * op;

  if (!_gum_quick_args_parse (args, "sttuF|V?", &path, &append, &make_backup,
      &flags_mask, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (append && make_backup)
  {
    g_clear_object (&user_cancellable);
    return _gum_quick_throw_literal (ctx,
        "append mode does not support makeBackup");
  }

  create_flags = append
      ? G_FILE_CREATE_NONE
      : G_FILE_CREATE_REPLACE_DESTINATION;
  if ((flags_mask & 1u) != 0)
    create_flags |= G_FILE_CREATE_PRIVATE;

  op = _gum_quick_module_operation_new (GumQuickOpenWriteOperation, self,
      callback, gum_quick_open_write_op_start, gum_quick_open_write_op_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->path = g_strdup (path);
  op->append = append;
  op->make_backup = make_backup;
  op->create_flags = create_flags;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_open_write_op_dispose (GumQuickOpenWriteOperation * self)
{
  g_free (self->path);
}

static void
gum_quick_open_write_op_start (GumQuickOpenWriteOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GFile * file;

  file = g_file_new_for_path (self->path);
  if (self->append)
  {
    g_file_append_to_async (file, self->create_flags, G_PRIORITY_DEFAULT,
        op->cancellable, (GAsyncReadyCallback) gum_quick_open_write_op_finish,
        self);
  }
  else
  {
    g_file_replace_async (file, NULL, self->make_backup, self->create_flags,
        G_PRIORITY_DEFAULT, op->cancellable,
        (GAsyncReadyCallback) gum_quick_open_write_op_finish, self);
  }
  g_object_unref (file);
}

static void
gum_quick_open_write_op_finish (GObject * source,
                                GAsyncResult * result,
                                GumQuickOpenWriteOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GFileOutputStream * fos;
  GumQuickScope scope;
  JSValue argv[2];

  fos = self->append
      ? g_file_append_to_finish (G_FILE (source), result, &error)
      : g_file_replace_finish (G_FILE (source), result, &error);

  _gum_quick_scope_enter (&scope, core);

  if (error != NULL)
  {
    g_clear_object (&fos);
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }
  else
  {
    argv[1] = _gum_quick_stream_wrap_output (core, G_OUTPUT_STREAM (fos));
    g_object_unref (fos);
    if (JS_IsException (argv[1]))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
    }
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 2, argv);
  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}
