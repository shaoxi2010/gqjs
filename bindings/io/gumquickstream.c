/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickstream.h"

#include "gumquickmacros.h"
#include "gumquickmem.h"

typedef guint GumQuickReadStrategy;
typedef guint GumQuickWriteStrategy;
typedef struct _GumQuickReadData GumQuickReadData;
typedef struct _GumQuickWriteData GumQuickWriteData;

enum _GumQuickReadStrategy
{
  GUM_QUICK_READ_SOME,
  GUM_QUICK_READ_ALL
};

enum _GumQuickWriteStrategy
{
  GUM_QUICK_WRITE_SOME,
  GUM_QUICK_WRITE_ALL
};

struct _GumQuickReadData
{
  GumQuickReadStrategy strategy;
  gpointer buffer;
  gsize buffer_size;
};

struct _GumQuickWriteData
{
  GumQuickWriteStrategy strategy;
  GBytes * bytes;
};

GUMJS_DECLARE_CONSTRUCTOR (gumjs_io_stream_construct)
GUMJS_DECLARE_GETTER (gumjs_io_stream_get_input)
GUMJS_DECLARE_GETTER (gumjs_io_stream_get_output)
GUMJS_DECLARE_FUNCTION (gumjs_io_stream_close)
static void gum_quick_io_stream_close_async (GumQuickResource * resource,
    gpointer handle);
static void gum_quick_io_stream_close_finish (GIOStream * stream,
    GAsyncResult * result, GumQuickResource * resource);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_input_stream_construct)
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_close)
static void gum_quick_input_stream_close_async (GumQuickResource * resource,
    gpointer handle);
static void gum_quick_input_stream_close_finish (GInputStream * stream,
    GAsyncResult * result, GumQuickResource * resource);
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_read)
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_read_all)
static JSValue gumjs_input_stream_read_with_strategy (JSContext * ctx,
    JSValueConst this_val, GumQuickArgs * args, GumQuickReadStrategy strategy,
    GumQuickCore * core);
static void gum_quick_read_data_free (gpointer ptr);
static void gum_quick_read_start (GumQuickResource * resource, gpointer handle,
    gpointer op_data, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer callback_data);
static JSValue gum_quick_read_finish (GumQuickPromise * promise,
    JSContext * ctx, GObject * source_object, GAsyncResult * result,
    gpointer op_data);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_output_stream_construct)
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_close)
static void gum_quick_output_stream_close_async (GumQuickResource * resource,
    gpointer handle);
static void gum_quick_output_stream_close_finish (GOutputStream * stream,
    GAsyncResult * result, GumQuickResource * resource);
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_write)
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_write_all)
static JSValue gumjs_output_stream_write_with_strategy (JSContext * ctx,
    JSValueConst this_val, GumQuickArgs * args, GumQuickWriteStrategy strategy,
    GumQuickCore * core);
static void gum_quick_write_data_free (gpointer ptr);
static void gum_quick_write_start (GumQuickResource * resource, gpointer handle,
    gpointer op_data, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer callback_data);
static JSValue gum_quick_write_finish (GumQuickPromise * promise,
    JSContext * ctx, GObject * source_object, GAsyncResult * result,
    gpointer op_data);

static const GumQuickResourceOps gum_quick_io_stream_ops =
{
  .close_async = gum_quick_io_stream_close_async,
  .destroy = g_object_unref,
};

static const GumQuickResourceOps gum_quick_input_stream_ops =
{
  .close_async = gum_quick_input_stream_close_async,
  .destroy = g_object_unref,
};

static const GumQuickResourceOps gum_quick_output_stream_ops =
{
  .close_async = gum_quick_output_stream_close_async,
  .destroy = g_object_unref,
};

static const JSClassDef gumjs_io_stream_def =
{
  .class_name = "IOStream",
  .finalizer = _gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_io_stream_entries[] =
{
  JS_CGETSET_DEF ("input", gumjs_io_stream_get_input, NULL),
  JS_CGETSET_DEF ("output", gumjs_io_stream_get_output, NULL),
  JS_CFUNC_DEF ("close", 0, gumjs_io_stream_close),
  JS_ALIAS_DEF ("[Symbol.asyncDispose]", "close"),
};

static const JSClassDef gumjs_input_stream_def =
{
  .class_name = "InputStream",
  .finalizer = _gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_input_stream_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_input_stream_close),
  JS_ALIAS_DEF ("[Symbol.asyncDispose]", "close"),
  JS_CFUNC_DEF ("read", 1, gumjs_input_stream_read),
  JS_CFUNC_DEF ("readAll", 1, gumjs_input_stream_read_all),
};

static const JSClassDef gumjs_output_stream_def =
{
  .class_name = "OutputStream",
  .finalizer = _gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_output_stream_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_output_stream_close),
  JS_ALIAS_DEF ("[Symbol.asyncDispose]", "close"),
  JS_CFUNC_DEF ("write", 1, gumjs_output_stream_write),
  JS_CFUNC_DEF ("writeAll", 1, gumjs_output_stream_write_all),
};

void
_gum_quick_stream_init (GumQuickStream * self,
                        JSValue ns,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;

  _gum_quick_core_set_module_data (core, "stream", self);

  _gum_quick_create_class (ctx, &gumjs_io_stream_def, core,
      &self->io_stream_class, &proto);
  self->io_stream_proto = JS_DupValue (ctx, proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_io_stream_construct,
      gumjs_io_stream_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_io_stream_entries,
      G_N_ELEMENTS (gumjs_io_stream_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_io_stream_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_input_stream_def, core,
      &self->input_stream_class, &proto);
  self->input_stream_proto = JS_DupValue (ctx, proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_input_stream_construct,
      gumjs_input_stream_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_input_stream_entries,
      G_N_ELEMENTS (gumjs_input_stream_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_input_stream_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_output_stream_def, core,
      &self->output_stream_class, &proto);
  self->output_stream_proto = JS_DupValue (ctx, proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_output_stream_construct,
      gumjs_output_stream_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_output_stream_entries,
      G_N_ELEMENTS (gumjs_output_stream_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_output_stream_def.class_name, ctor,
      JS_PROP_C_W_E);

  {
    JSValue sym_in = JS_NewPrivateSymbol (ctx, "gumqjs.cachedInput");
    JSValue sym_out = JS_NewPrivateSymbol (ctx, "gumqjs.cachedOutput");
    self->cached_input_atom = !JS_IsException (sym_in)
        ? JS_ValueToAtom (ctx, sym_in) : JS_ATOM_NULL;
    self->cached_output_atom = !JS_IsException (sym_out)
        ? JS_ValueToAtom (ctx, sym_out) : JS_ATOM_NULL;
    JS_FreeValue (ctx, sym_in);
    JS_FreeValue (ctx, sym_out);
  }
}

void
_gum_quick_stream_flush (GumQuickStream * self)
{
  (void) self;
}

void
_gum_quick_stream_dispose (GumQuickStream * self)
{
  JSContext * ctx = self->core->ctx;

  if (self->cached_input_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->cached_input_atom);
    self->cached_input_atom = JS_ATOM_NULL;
  }
  if (self->cached_output_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->cached_output_atom);
    self->cached_output_atom = JS_ATOM_NULL;
  }

  JS_FreeValue (ctx, self->io_stream_proto);
  JS_FreeValue (ctx, self->input_stream_proto);
  JS_FreeValue (ctx, self->output_stream_proto);
}

void
_gum_quick_stream_finalize (GumQuickStream * self)
{
  (void) self;
}

static GumQuickStream *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_get_module_data (core, "stream");
}

const GumQuickResourceOps *
_gum_quick_io_stream_get_ops (void)
{
  return &gum_quick_io_stream_ops;
}

const GumQuickResourceOps *
_gum_quick_input_stream_get_ops (void)
{
  return &gum_quick_input_stream_ops;
}

const GumQuickResourceOps *
_gum_quick_output_stream_get_ops (void)
{
  return &gum_quick_output_stream_ops;
}

static JSValue
gum_quick_stream_wrap_object (GumQuickCore * core,
                              gpointer handle,
                              JSClassID klass,
                              const GumQuickResourceOps * ops,
                              GumQuickResource * parent,
                              guint32 flags)
{
  JSContext * ctx = core->ctx;
  JSValue wrapper;

  if (handle == NULL)
    return JS_NULL;

  wrapper = JS_NewObjectClass (ctx, klass);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  _gum_quick_resource_new (core, wrapper, g_object_ref (handle), ops, parent,
      flags);
  return wrapper;
}

JSValue
_gum_quick_stream_wrap_input (GumQuickCore * core,
                              GInputStream * stream,
                              GumQuickResource * parent)
{
  GumQuickStream * mod = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      mod->input_stream_class, &gum_quick_input_stream_ops, parent,
      GUM_QUICK_RESOURCE_FLAG_SERIALIZED);
}

JSValue
_gum_quick_stream_wrap_output (GumQuickCore * core,
                               GOutputStream * stream,
                               GumQuickResource * parent)
{
  GumQuickStream * mod = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      mod->output_stream_class, &gum_quick_output_stream_ops, parent,
      GUM_QUICK_RESOURCE_FLAG_SERIALIZED);
}

/* ── IOStream ────────────────────────────────────────────────────────────── */

static gboolean
gum_quick_io_stream_get (JSContext * ctx,
                         JSValueConst val,
                         GumQuickCore * core,
                         GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->io_stream_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_io_stream_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

static JSValue
gum_quick_io_stream_get_substream (JSContext * ctx,
                                   JSValueConst this_val,
                                   GumQuickCore * core,
                                   gboolean is_output)
{
  GumQuickStream * parent = gumjs_get_parent_module (core);
  GumQuickResource * self;
  JSAtom cache_atom;
  gpointer handle;
  JSValue wrapper;

  if (!gum_quick_io_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  cache_atom = is_output
      ? parent->cached_output_atom
      : parent->cached_input_atom;

  if (cache_atom != JS_ATOM_NULL)
  {
    wrapper = JS_GetProperty (ctx, this_val, cache_atom);
    if (JS_IsException (wrapper) || !JS_IsUndefined (wrapper))
      return wrapper;
  }

  handle = is_output
      ? (gpointer) g_io_stream_get_output_stream (self->handle)
      : (gpointer) g_io_stream_get_input_stream (self->handle);
  if (handle == NULL)
    return JS_NULL;

  wrapper = is_output
      ? gum_quick_stream_wrap_object (core, handle, parent->output_stream_class,
          &gum_quick_output_stream_ops, self,
          GUM_QUICK_RESOURCE_FLAG_SERIALIZED)
      : gum_quick_stream_wrap_object (core, handle, parent->input_stream_class,
          &gum_quick_input_stream_ops, self,
          GUM_QUICK_RESOURCE_FLAG_SERIALIZED);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  if (cache_atom != JS_ATOM_NULL)
  {
    if (JS_DefinePropertyValue (ctx, this_val, cache_atom,
        JS_DupValue (ctx, wrapper), 0) < 0)
    {
      JS_FreeValue (ctx, wrapper);
      return JS_EXCEPTION;
    }
  }

  return wrapper;
}

GUMJS_DEFINE_GETTER (gumjs_io_stream_get_input)
{
  return gum_quick_io_stream_get_substream (ctx, this_val, core, FALSE);
}

GUMJS_DEFINE_GETTER (gumjs_io_stream_get_output)
{
  return gum_quick_io_stream_get_substream (ctx, this_val, core, TRUE);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_io_stream_close)
{
  GumQuickResource * self;

  if (!gum_quick_io_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return _gum_quick_resource_close_async (self, ctx, JS_TRUE);
}

static void
gum_quick_io_stream_close_async (GumQuickResource * resource,
                                 gpointer handle)
{
  g_io_stream_close_async (handle, G_PRIORITY_DEFAULT, NULL,
      (GAsyncReadyCallback) gum_quick_io_stream_close_finish, resource);
}

static void
gum_quick_io_stream_close_finish (GIOStream * stream,
                                  GAsyncResult * result,
                                  GumQuickResource * resource)
{
  GError * error = NULL;
  g_io_stream_close_finish (stream, result, &error);
  gum_quick_resource_finish_close (resource, error);
  g_clear_error (&error);
}

/* ── InputStream ─────────────────────────────────────────────────────────── */

static gboolean
gum_quick_input_stream_get (JSContext * ctx,
                            JSValueConst val,
                            GumQuickCore * core,
                            GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->input_stream_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_input_stream_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_input_stream_close)
{
  GumQuickResource * self;

  if (!gum_quick_input_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return _gum_quick_resource_close_async (self, ctx, JS_TRUE);
}

static void
gum_quick_input_stream_close_async (GumQuickResource * resource,
                                    gpointer handle)
{
  g_input_stream_close_async (handle, G_PRIORITY_DEFAULT, NULL,
      (GAsyncReadyCallback) gum_quick_input_stream_close_finish, resource);
}

static void
gum_quick_input_stream_close_finish (GInputStream * stream,
                                     GAsyncResult * result,
                                     GumQuickResource * resource)
{
  GError * error = NULL;
  g_input_stream_close_finish (stream, result, &error);
  gum_quick_resource_finish_close (resource, error);
  g_clear_error (&error);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_input_stream_read)
{
  return gumjs_input_stream_read_with_strategy (ctx, this_val, args,
      GUM_QUICK_READ_SOME, core);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_input_stream_read_all)
{
  return gumjs_input_stream_read_with_strategy (ctx, this_val, args,
      GUM_QUICK_READ_ALL, core);
}

/* ── InputStream serialized async read (via Layer 1 GIO bridge) ─────────── */

static guint32
gum_quick_stream_get_default_timeout_ms (GumQuickResource * self)
{
  if (self == NULL || self->handle == NULL)
    return 0;
  return (guint32) GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (self->handle), "gum-default-timeout-ms"));
}

static void
gum_quick_read_start (GumQuickResource * resource,
                      gpointer handle,
                      gpointer op_data,
                      GCancellable * cancellable,
                      GAsyncReadyCallback callback,
                      gpointer callback_data)
{
  GumQuickReadData * data = op_data;
  GInputStream * stream = G_INPUT_STREAM (handle);

  (void) resource;

  if (data->strategy == GUM_QUICK_READ_SOME)
  {
    g_input_stream_read_async (stream, data->buffer, data->buffer_size,
        G_PRIORITY_DEFAULT, cancellable, callback, callback_data);
  }
  else
  {
    g_assert (data->strategy == GUM_QUICK_READ_ALL);
    g_input_stream_read_all_async (stream, data->buffer, data->buffer_size,
        G_PRIORITY_DEFAULT, cancellable, callback, callback_data);
  }
}

static JSValue
gumjs_input_stream_read_with_strategy (JSContext * ctx,
                                       JSValueConst this_val,
                                       GumQuickArgs * args,
                                       GumQuickReadStrategy strategy,
                                       GumQuickCore * core)
{
  GumQuickResource * self;
  gsize size;
  JSValue options_val = JS_UNDEFINED;
  gpointer buffer;
  GumQuickReadData * data;

  GUMJS_MAKE_CALL (call);

  if (!gum_quick_input_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "Z|v", &size, &options_val))
    return JS_EXCEPTION;
  if (size == 0)
  {
    JS_ThrowRangeError (ctx, "read size must be positive");
    return JS_EXCEPTION;
  }
  if (!gum_quick_call_parse_options (call, options_val, NULL))
    return JS_EXCEPTION;
  if (size > (gsize) G_MAXINT32)
    return _gum_quick_throw_literal (ctx, "read size too large");

  buffer = g_try_malloc (size);
  if (buffer == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  data = g_slice_new0 (GumQuickReadData);
  data->strategy = strategy;
  data->buffer = buffer;
  data->buffer_size = size;

  {
    const GumQuickPromiseOptions popts = {
      .resource = self,
      .default_timeout_ms = gum_quick_stream_get_default_timeout_ms (self),
    };
    return gum_quick_call_submit_gio (call, &popts,
        gum_quick_read_start, gum_quick_read_finish, NULL,
        data, gum_quick_read_data_free);
  }
}

static void
gum_quick_read_data_free (gpointer ptr)
{
  GumQuickReadData * data = ptr;

  g_free (data->buffer);
  g_slice_free (GumQuickReadData, data);
}

static JSValue
gum_quick_read_finish (GumQuickPromise * promise,
                       JSContext * ctx,
                       GObject * source_object,
                       GAsyncResult * result,
                       gpointer op_data)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickReadData * data = op_data;
  GInputStream * stream = G_INPUT_STREAM (source_object);
  gsize bytes_read = 0;
  GError * error = NULL;

  if (data->strategy == GUM_QUICK_READ_SOME)
  {
    gssize n = g_input_stream_read_finish (stream, result, &error);
    if (n > 0)
      bytes_read = (gsize) n;
  }
  else
  {
    g_assert (data->strategy == GUM_QUICK_READ_ALL);
    g_input_stream_read_all_finish (stream, result, &bytes_read, &error);
  }

  if (data->strategy == GUM_QUICK_READ_ALL &&
      (error != NULL || bytes_read != data->buffer_size))
  {
    JSValue ab;

    if (error == NULL)
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "short read");

    ab = _gum_quick_array_buffer_new_take_slice (ctx, core, &data->buffer,
        data->buffer_size, bytes_read);
    return gum_quick_promise_throw_error_with_prop (promise, ctx, &error,
        "partialData", ab);
  }

  if (error != NULL)
    return gum_quick_throw_error (ctx, &error);

  return _gum_quick_array_buffer_new_take_slice (ctx, core, &data->buffer,
      data->buffer_size, bytes_read);
}

/* ── OutputStream ────────────────────────────────────────────────────────── */

static gboolean
gum_quick_output_stream_get (JSContext * ctx,
                             JSValueConst val,
                             GumQuickCore * core,
                             GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->output_stream_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_output_stream_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_output_stream_close)
{
  GumQuickResource * self;

  if (!gum_quick_output_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return _gum_quick_resource_close_async (self, ctx, JS_TRUE);
}

static void
gum_quick_output_stream_close_async (GumQuickResource * resource,
                                     gpointer handle)
{
  /* GLib's GSocketOutputStream close is a no-op; send TCP SHUT_WR so peers
   * observe EOF in half-closed protocols (leave TLS wrapper to send close_notify). */
  if (resource->parent != NULL && resource->parent->handle != NULL &&
      G_IS_SOCKET_CONNECTION (resource->parent->handle) &&
      !G_IS_TCP_WRAPPER_CONNECTION (resource->parent->handle))
  {
    GSocket * sock = g_socket_connection_get_socket (
        G_SOCKET_CONNECTION (resource->parent->handle));
    if (sock != NULL && !g_socket_is_closed (sock))
      g_socket_shutdown (sock, FALSE, TRUE, NULL);
  }

  g_output_stream_close_async (handle, G_PRIORITY_DEFAULT, NULL,
      (GAsyncReadyCallback) gum_quick_output_stream_close_finish, resource);
}

static void
gum_quick_output_stream_close_finish (GOutputStream * stream,
                                      GAsyncResult * result,
                                      GumQuickResource * resource)
{
  GError * error = NULL;
  g_output_stream_close_finish (stream, result, &error);
  gum_quick_resource_finish_close (resource, error);
  g_clear_error (&error);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_output_stream_write)
{
  return gumjs_output_stream_write_with_strategy (ctx, this_val, args,
      GUM_QUICK_WRITE_SOME, core);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_output_stream_write_all)
{
  return gumjs_output_stream_write_with_strategy (ctx, this_val, args,
      GUM_QUICK_WRITE_ALL, core);
}

static void
gum_quick_write_start (GumQuickResource * resource,
                       gpointer handle,
                       gpointer op_data,
                       GCancellable * cancellable,
                       GAsyncReadyCallback callback,
                       gpointer callback_data)
{
  GumQuickWriteData * data = op_data;
  GOutputStream * stream = G_OUTPUT_STREAM (handle);
  gsize size = 0;
  gconstpointer ptr = g_bytes_get_data (data->bytes, &size);

  (void) resource;
  if (ptr == NULL)
    ptr = "";

  if (data->strategy == GUM_QUICK_WRITE_SOME)
  {
    g_output_stream_write_async (stream, ptr, size,
        G_PRIORITY_DEFAULT, cancellable, callback, callback_data);
  }
  else
  {
    g_assert (data->strategy == GUM_QUICK_WRITE_ALL);
    g_output_stream_write_all_async (stream, ptr, size,
        G_PRIORITY_DEFAULT, cancellable, callback, callback_data);
  }
}

static JSValue
gumjs_output_stream_write_with_strategy (JSContext * ctx,
                                         JSValueConst this_val,
                                         GumQuickArgs * args,
                                         GumQuickWriteStrategy strategy,
                                         GumQuickCore * core)
{
  GumQuickResource * self;
  GBytes * bytes;
  JSValue options_val = JS_UNDEFINED;
  GumQuickWriteData * data;

  GUMJS_MAKE_CALL (call);

  if (!gum_quick_output_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "B|v", &bytes, &options_val))
    return JS_EXCEPTION;
  if (!gum_quick_call_parse_options (call, options_val, NULL))
    return JS_EXCEPTION;

  data = g_slice_new0 (GumQuickWriteData);
  data->strategy = strategy;
  data->bytes = _gum_quick_args_steal_bytes (args, bytes);

  {
    const GumQuickPromiseOptions popts = {
      .resource = self,
      .default_timeout_ms = gum_quick_stream_get_default_timeout_ms (self),
    };
    return gum_quick_call_submit_gio (call, &popts,
        gum_quick_write_start, gum_quick_write_finish, NULL,
        data, gum_quick_write_data_free);
  }
}

static void
gum_quick_write_data_free (gpointer ptr)
{
  GumQuickWriteData * data = ptr;

  g_bytes_unref (data->bytes);
  g_slice_free (GumQuickWriteData, data);
}

static JSValue
gum_quick_write_finish (GumQuickPromise * promise,
                        JSContext * ctx,
                        GObject * source_object,
                        GAsyncResult * result,
                        gpointer op_data)
{
  GumQuickWriteData * data = op_data;
  GOutputStream * stream = G_OUTPUT_STREAM (source_object);
  gsize bytes_written = 0;
  GError * error = NULL;

  if (data->strategy == GUM_QUICK_WRITE_SOME)
  {
    gssize n = g_output_stream_write_finish (stream, result, &error);
    if (n > 0)
      bytes_written = (gsize) n;
  }
  else
  {
    g_assert (data->strategy == GUM_QUICK_WRITE_ALL);
    g_output_stream_write_all_finish (stream, result, &bytes_written, &error);
  }

  if (data->strategy == GUM_QUICK_WRITE_ALL &&
      (error != NULL || bytes_written != g_bytes_get_size (data->bytes)))
  {
    if (error == NULL)
    {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
          "short write");
    }
    return gum_quick_promise_throw_error_with_prop (promise, ctx, &error,
        "partialSize", JS_NewInt64 (ctx, (int64_t) bytes_written));
  }

  if (error != NULL)
    return gum_quick_throw_error (ctx, &error);

  return JS_NewInt64 (ctx, (int64_t) bytes_written);
}
