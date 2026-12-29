/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickstream.h"

#include "gumquickmacros.h"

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
static void gum_quick_read_finish (GInputStream * stream, GAsyncResult * result,
    GumQuickPromise * p);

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
static void gum_quick_write_finish (GOutputStream * stream,
    GAsyncResult * result, GumQuickPromise * p);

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
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_io_stream_entries[] =
{
  JS_CGETSET_DEF ("input", gumjs_io_stream_get_input, NULL),
  JS_CGETSET_DEF ("output", gumjs_io_stream_get_output, NULL),
  JS_CFUNC_DEF ("close", 0, gumjs_io_stream_close),
};

static const JSClassDef gumjs_input_stream_def =
{
  .class_name = "InputStream",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_input_stream_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_input_stream_close),
  JS_CFUNC_DEF ("read", 1, gumjs_input_stream_read),
  JS_CFUNC_DEF ("readAll", 1, gumjs_input_stream_read_all),
};

static const JSClassDef gumjs_output_stream_def =
{
  .class_name = "OutputStream",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_output_stream_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_output_stream_close),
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

  _gum_quick_core_store_module_data (core, "stream", self);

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
    JSValue sym_in = JS_NewSymbol (ctx, "gumqjs.cachedInput", false);
    JSValue sym_out = JS_NewSymbol (ctx, "gumqjs.cachedOutput", false);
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
  return _gum_quick_core_load_module_data (core, "stream");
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
                              GumQuickResource * parent)
{
  JSContext * ctx = core->ctx;
  JSValue wrapper;

  if (handle == NULL)
    return JS_NULL;

  wrapper = JS_NewObjectClass (ctx, klass);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  _gum_quick_resource_new (core, wrapper, g_object_ref (handle), ops, parent,
      GUM_QUICK_RESOURCE_FLAG_NONE);
  return wrapper;
}

JSValue
_gum_quick_stream_wrap_input (GumQuickCore * core,
                              GInputStream * stream,
                              GumQuickResource * parent)
{
  GumQuickStream * mod = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      mod->input_stream_class, &gum_quick_input_stream_ops, parent);
}

JSValue
_gum_quick_stream_wrap_output (GumQuickCore * core,
                               GOutputStream * stream,
                               GumQuickResource * parent)
{
  GumQuickStream * mod = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      mod->output_stream_class, &gum_quick_output_stream_ops, parent);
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
          &gum_quick_output_stream_ops, self)
      : gum_quick_stream_wrap_object (core, handle, parent->input_stream_class,
          &gum_quick_input_stream_ops, self);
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
  GumQuickAsyncCancel cancel;
  gpointer buffer;
  GumQuickPromise * p;
  GumQuickReadData * data;
  JSValue promise;

  if (!gum_quick_input_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "Z|v", &size, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;
  if (size > (gsize) G_MAXINT32)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "read size too large");
  }

  /* GLib g_malloc(0) returns NULL, which fails GIO's non-null buffer assertion. */
  buffer = g_try_malloc (MAX (size, 1));
  if (buffer == NULL)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "out of memory");
  }

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_free (buffer);
    return JS_EXCEPTION;
  }

  data = g_slice_new (GumQuickReadData);
  data->strategy = strategy;
  data->buffer = buffer;
  data->buffer_size = size;
  gum_quick_promise_set_user_data (p, data, gum_quick_read_data_free);

  if (strategy == GUM_QUICK_READ_SOME)
  {
    g_input_stream_read_async (self->handle, buffer, size,
        G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_read_finish, p);
  }
  else
  {
    g_assert (strategy == GUM_QUICK_READ_ALL);
    g_input_stream_read_all_async (self->handle, buffer, size,
        G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_read_finish, p);
  }

  return promise;
}

static void
gum_quick_read_data_free (gpointer ptr)
{
  GumQuickReadData * data = ptr;

  g_free (data->buffer);
  g_slice_free (GumQuickReadData, data);
}

static JSValue
gum_quick_read_take_buffer (JSContext * ctx,
                            GumQuickReadData * data,
                            gsize bytes_read)
{
  if (bytes_read > 0 && bytes_read >= data->buffer_size / 2)
  {
    gpointer stolen = g_steal_pointer (&data->buffer);
    JSValue ab = JS_NewArrayBuffer (ctx, stolen, bytes_read,
        _gum_quick_array_buffer_free, stolen, FALSE);
    if (JS_IsException (ab))
      g_free (stolen);
    return ab;
  }

  return JS_NewArrayBufferCopy (ctx, data->buffer, bytes_read);
}

static void
gum_quick_read_finish (GInputStream * stream,
                       GAsyncResult * result,
                       GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GumQuickReadData * data = gum_quick_promise_get_user_data (p);
  gsize bytes_read = 0;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue ab;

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

  if (ctx == NULL)
  {
    g_clear_error (&error);
    gum_quick_promise_unref (p);
    return;
  }

  if (data->strategy == GUM_QUICK_READ_ALL &&
      (error != NULL || bytes_read != data->buffer_size))
  {
    if (error == NULL)
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "short read");

    _gum_quick_scope_enter (&scope, core);
    ab = gum_quick_read_take_buffer (ctx, data, bytes_read);
    if (JS_IsException (ab))
    {
      JSValue exc = JS_GetException (ctx);
      g_clear_error (&error);
      _gum_quick_scope_leave (&scope);
      gum_quick_promise_reject_js (p, exc);
      gum_quick_promise_unref (p);
      return;
    }
    _gum_quick_scope_leave (&scope);

    _gum_quick_promise_reject_error_with_prop (p, &error,
        GUM_QUICK_CORE_ATOM (core, partialData), ab);
    gum_quick_promise_unref (p);
    return;
  }

  if (error != NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  ab = gum_quick_read_take_buffer (ctx, data, bytes_read);
  if (JS_IsException (ab))
  {
    JSValue exc = JS_GetException (ctx);
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_reject_js (p, exc);
  }
  else
  {
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_resolve_js (p, ab);
  }
  gum_quick_promise_unref (p);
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
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  GumQuickWriteData * data;
  JSValue promise;
  gsize size;
  gconstpointer ptr;

  if (!gum_quick_output_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "B|v", &bytes, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  data = g_slice_new (GumQuickWriteData);
  data->strategy = strategy;
  data->bytes = _gum_quick_args_steal_bytes (args, bytes);
  gum_quick_promise_set_user_data (p, data, gum_quick_write_data_free);

  ptr = g_bytes_get_data (data->bytes, &size);
  if (ptr == NULL)
    ptr = "";

  if (strategy == GUM_QUICK_WRITE_SOME)
  {
    g_output_stream_write_async (self->handle, ptr, size,
        G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_write_finish, p);
  }
  else
  {
    g_assert (strategy == GUM_QUICK_WRITE_ALL);
    g_output_stream_write_all_async (self->handle, ptr, size,
        G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_write_finish, p);
  }

  return promise;
}

static void
gum_quick_write_data_free (gpointer ptr)
{
  GumQuickWriteData * data = ptr;

  g_bytes_unref (data->bytes);
  g_slice_free (GumQuickWriteData, data);
}

static void
gum_quick_write_finish (GOutputStream * stream,
                        GAsyncResult * result,
                        GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GumQuickWriteData * data = gum_quick_promise_get_user_data (p);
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

  if (ctx == NULL)
  {
    g_clear_error (&error);
    gum_quick_promise_unref (p);
    return;
  }

  if (data->strategy == GUM_QUICK_WRITE_ALL &&
      (error != NULL || bytes_written != g_bytes_get_size (data->bytes)))
  {
    if (error == NULL)
    {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
          "short write");
    }
    _gum_quick_promise_reject_error_with_prop (p, &error,
        GUM_QUICK_CORE_ATOM (core, partialSize),
        JS_NewInt64 (ctx, (int64_t) bytes_written));
    gum_quick_promise_unref (p);
    return;
  }

  if (error != NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  gum_quick_promise_resolve_js (p,
      JS_NewInt64 (ctx, (int64_t) bytes_written));
  gum_quick_promise_unref (p);
}
