/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * GumQJS / gqjs — Unix OS bindings (Os.Unix: credentials, tty, mmap, fd streams)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickos.h"

#include "gumquickmacros.h"

#ifdef G_OS_UNIX

#include <errno.h>
#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

GUMJS_DECLARE_FUNCTION (gumjs_unix_get_uid)
GUMJS_DECLARE_FUNCTION (gumjs_unix_get_euid)
GUMJS_DECLARE_FUNCTION (gumjs_unix_get_gid)
GUMJS_DECLARE_FUNCTION (gumjs_unix_get_egid)
GUMJS_DECLARE_FUNCTION (gumjs_unix_is_tty)
GUMJS_DECLARE_FUNCTION (gumjs_unix_mmap)
static void gum_quick_unix_mmap_region_free (gpointer user_data);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_unix_input_stream_construct)
GUMJS_DECLARE_CONSTRUCTOR (gumjs_unix_output_stream_construct)
static gboolean gum_quick_unix_stream_ctor_args_parse (GumQuickArgs * args,
    gint * fd, gboolean * auto_close);

static const JSCFunctionListEntry gumjs_unix_entries[] =
{
  JS_CFUNC_DEF ("getUid", 0, gumjs_unix_get_uid),
  JS_CFUNC_DEF ("getEuid", 0, gumjs_unix_get_euid),
  JS_CFUNC_DEF ("getGid", 0, gumjs_unix_get_gid),
  JS_CFUNC_DEF ("getEgid", 0, gumjs_unix_get_egid),
  JS_CFUNC_DEF ("isTty", 1, gumjs_unix_is_tty),
  JS_CFUNC_DEF ("mmap", 1, gumjs_unix_mmap),
};

static const JSClassDef gumjs_unix_input_stream_def =
{
  .class_name = "UnixInputStream",
  .finalizer = _gum_quick_resource_finalizer,
};

static const JSClassDef gumjs_unix_output_stream_def =
{
  .class_name = "UnixOutputStream",
  .finalizer = _gum_quick_resource_finalizer,
};

static GumQuickOs *
gumjs_get_os_module (GumQuickCore * core)
{
  return _gum_quick_core_get_module_data (core, "os");
}

void
_gum_quick_unix_init (GumQuickOs * self,
                      JSValue os_obj,
                      GumQuickStream * stream,
                      GumQuickSocket * socket,
                      GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue unix_obj, proto, ctor;

  unix_obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, unix_obj, gumjs_unix_entries,
      G_N_ELEMENTS (gumjs_unix_entries));

  _gum_quick_create_subclass (ctx, &gumjs_unix_input_stream_def,
      stream->input_stream_class, stream->input_stream_proto, core,
      &self->unix_input_stream_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_unix_input_stream_construct,
      gumjs_unix_input_stream_def.class_name, 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_DefinePropertyValueStr (ctx, unix_obj, "InputStream", ctor, JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_unix_output_stream_def,
      stream->output_stream_class, stream->output_stream_proto, core,
      &self->unix_output_stream_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_unix_output_stream_construct,
      gumjs_unix_output_stream_def.class_name, 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_DefinePropertyValueStr (ctx, unix_obj, "OutputStream", ctor,
      JS_PROP_C_W_E);

  _gum_quick_unix_socket_init (self, unix_obj, socket, core);
  _gum_quick_unix_signal_init (self, unix_obj, core);

  JS_DefinePropertyValueStr (ctx, os_obj, "Unix", unix_obj, JS_PROP_C_W_E);
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_get_uid)
{
  return JS_NewUint32 (ctx, (guint32) getuid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_get_euid)
{
  return JS_NewUint32 (ctx, (guint32) geteuid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_get_gid)
{
  return JS_NewUint32 (ctx, (guint32) getgid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_get_egid)
{
  return JS_NewUint32 (ctx, (guint32) getegid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_is_tty)
{
  gint fd;

  if (!_gum_quick_args_parse (args, "i", &fd))
    return JS_EXCEPTION;
  if (fd < 0)
    return JS_FALSE;
  return JS_NewBool (ctx, isatty (fd) != 0);
}

typedef struct
{
  void * addr;
  gsize len;
} GumQuickMmapRegion;

static void
gum_quick_unix_mmap_region_free (gpointer user_data)
{
  GumQuickMmapRegion * region = user_data;
  if (region->addr != NULL && region->len > 0)
    munmap (region->addr, region->len);
  g_slice_free (GumQuickMmapRegion, region);
}

static JSValue
gum_quick_unix_mmap_finalize_ab (JSContext * ctx,
                                 JSValue ab,
                                 gboolean readonly)
{
  if (readonly && !JS_IsException (ab) &&
      JS_SetImmutableArrayBuffer (ab, true) < 0)
  {
    JS_FreeValue (ctx, ab);
    return JS_ThrowTypeError (ctx, "failed to mark ArrayBuffer immutable");
  }
  return ab;
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_mmap)
{
  const gchar * path;
  JSValue opts_val = JS_NULL;
  gboolean readonly = FALSE;
  int fd;
  struct stat st;
  size_t len;
  void * mapped;

  GUMJS_MAKE_CALL (call);

  if (!_gum_quick_args_parse (args, "s|O?", &path, &opts_val))
    return JS_EXCEPTION;
  if (!gum_quick_call_opt_bool (call, opts_val, "readonly", &readonly))
    return JS_EXCEPTION;

  /* O_NONBLOCK prevents hanging forever when opening an unconnected FIFO. */
  do
  {
    fd = open (path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  }
  while (fd < 0 && errno == EINTR);
  if (fd < 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "mmap '%s' failed: %s", path,
        g_strerror (saved));
  }

  if (fstat (fd, &st) != 0)
  {
    int saved = errno;
    close (fd);
    return _gum_quick_throw_errno (ctx, saved, "mmap '%s' failed: %s", path,
        g_strerror (saved));
  }

  if (S_ISDIR (st.st_mode))
  {
    close (fd);
    return _gum_quick_throw_errno (ctx, EISDIR, "mmap '%s' failed: %s", path,
        g_strerror (EISDIR));
  }

  if (!S_ISREG (st.st_mode))
  {
    close (fd);
    return _gum_quick_throw_errno (ctx, EINVAL, "mmap '%s' failed: %s", path,
        g_strerror (EINVAL));
  }

  if (st.st_size <= 0)
  {
    close (fd);
    return gum_quick_unix_mmap_finalize_ab (ctx,
        JS_NewArrayBufferCopy (ctx, NULL, 0), readonly);
  }

  if ((uint64_t) st.st_size > (uint64_t) G_MAXINT32)
  {
    close (fd);
    return _gum_quick_throw_errno (ctx, EOVERFLOW,
        "mmap '%s' failed: file too large", path);
  }

  len = (size_t) st.st_size;
  /* O_RDONLY + MAP_PRIVATE COW avoids IN_CLOSE_WRITE/ETXTBSY and isolates writes. */
  mapped = mmap (NULL, len, readonly ? PROT_READ : (PROT_READ | PROT_WRITE),
      MAP_PRIVATE, fd, 0);
  if (mapped == MAP_FAILED)
  {
    int saved = errno;
    close (fd);
    return _gum_quick_throw_errno (ctx, saved, "mmap '%s' failed: %s", path,
        g_strerror (saved));
  }
  close (fd);

  {
    GumQuickMmapRegion * region = g_slice_new (GumQuickMmapRegion);
    guint32 flags = GUM_QUICK_AB_FLAG_PINNED;
    if (readonly)
      flags |= GUM_QUICK_AB_FLAG_READONLY;
    region->addr = mapped;
    region->len = len;
    return gum_quick_array_buffer_new_external (ctx, mapped, len,
        gum_quick_unix_mmap_region_free, region, flags);
  }
}

static JSValue
gum_quick_unix_stream_construct (JSContext * ctx,
                                 JSValueConst new_target,
                                 GumQuickArgs * args,
                                 GumQuickCore * core,
                                 gboolean is_output)
{
  GumQuickOs * parent = gumjs_get_os_module (core);
  JSValue wrapper;
  gint fd;
  gboolean auto_close;
  int fl;
  gpointer stream;

  JSClassID klass = is_output
      ? parent->unix_output_stream_class
      : parent->unix_input_stream_class;

  if (!gum_quick_unix_stream_ctor_args_parse (args, &fd, &auto_close))
    return JS_EXCEPTION;

  if (fcntl (fd, F_GETFD) < 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved,
        "invalid file descriptor %d: %s", fd, g_strerror (saved));
  }

  /* Ensure non-blocking mode so GIO polling never stalls the JS event loop. */
  fl = fcntl (fd, F_GETFL);
  if (fl >= 0 && (fl & O_NONBLOCK) == 0)
    fcntl (fd, F_SETFL, fl | O_NONBLOCK);

  wrapper = _gum_quick_create_instance (ctx, new_target, klass, core);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  stream = is_output
      ? (gpointer) g_unix_output_stream_new (fd, auto_close)
      : (gpointer) g_unix_input_stream_new (fd, auto_close);
  _gum_quick_resource_new (core, wrapper, stream,
      is_output ? _gum_quick_output_stream_get_ops ()
                : _gum_quick_input_stream_get_ops (),
      NULL, GUM_QUICK_RESOURCE_FLAG_SERIALIZED);

  return wrapper;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_unix_input_stream_construct)
{
  return gum_quick_unix_stream_construct (ctx, new_target, args, core, FALSE);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_unix_output_stream_construct)
{
  return gum_quick_unix_stream_construct (ctx, new_target, args, core, TRUE);
}

static gboolean
gum_quick_unix_stream_ctor_args_parse (GumQuickArgs * args,
                                       gint * fd,
                                       gboolean * auto_close)
{
  JSValue options = JS_NULL;

  if (!_gum_quick_args_parse (args, "i|O?", fd, &options))
    return FALSE;
  if (*fd < 0)
  {
    _gum_quick_throw_literal (args->ctx, "invalid file descriptor");
    return FALSE;
  }

  *auto_close = FALSE;
  if (!_gum_quick_args_opt_bool (args, options, "autoClose", auto_close))
    return FALSE;

  return TRUE;
}

#endif /* G_OS_UNIX */
