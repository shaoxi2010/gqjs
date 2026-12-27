/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickstream.h"

#include "gumquickmacros.h"

#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>

typedef struct _GumQuickCloseIOStreamOperation GumQuickCloseIOStreamOperation;

typedef struct _GumQuickCloseInputOperation GumQuickCloseInputOperation;
typedef struct _GumQuickReadOperation GumQuickReadOperation;
typedef guint GumQuickReadStrategy;

typedef struct _GumQuickCloseOutputOperation GumQuickCloseOutputOperation;
typedef struct _GumQuickWriteOperation GumQuickWriteOperation;
typedef guint GumQuickWriteStrategy;

struct _GumQuickCloseIOStreamOperation
{
  GumQuickObjectOperation operation;
};

struct _GumQuickCloseInputOperation
{
  GumQuickObjectOperation operation;
};

struct _GumQuickReadOperation
{
  GumQuickObjectOperation operation;
  GumQuickReadStrategy strategy;
  gpointer buffer;
  gsize buffer_size;
};

enum _GumQuickReadStrategy
{
  GUM_QUICK_READ_SOME,
  GUM_QUICK_READ_ALL
};

struct _GumQuickCloseOutputOperation
{
  GumQuickObjectOperation operation;
};

struct _GumQuickWriteOperation
{
  GumQuickObjectOperation operation;
  GumQuickWriteStrategy strategy;
  GBytes * bytes;
};

enum _GumQuickWriteStrategy
{
  GUM_QUICK_WRITE_SOME,
  GUM_QUICK_WRITE_ALL
};

static void gum_quick_stream_finish_close (GumQuickObjectOperation * op,
    gboolean success, GError ** error);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_io_stream_construct)
GUMJS_DECLARE_GETTER (gumjs_io_stream_get_input)
GUMJS_DECLARE_GETTER (gumjs_io_stream_get_output)
GUMJS_DECLARE_FUNCTION (gumjs_io_stream_close)
static void gum_quick_close_io_stream_operation_start (
    GumQuickCloseIOStreamOperation * self);
static void gum_quick_close_io_stream_operation_finish (GIOStream * stream,
    GAsyncResult * result, GumQuickCloseIOStreamOperation * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_input_stream_construct)
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_close)
static void gum_quick_close_input_operation_start (
    GumQuickCloseInputOperation * self);
static void gum_quick_close_input_operation_finish (GInputStream * stream,
    GAsyncResult * result, GumQuickCloseInputOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_read)
GUMJS_DECLARE_FUNCTION (gumjs_input_stream_read_all)
static JSValue gumjs_input_stream_read_with_strategy (JSContext * ctx,
    JSValueConst this_val, GumQuickArgs * args, GumQuickReadStrategy strategy,
    GumQuickCore * core);
static void gum_quick_read_operation_dispose (GumQuickReadOperation * self);
static void gum_quick_read_operation_start (GumQuickReadOperation * self);
static void gum_quick_read_operation_finish (GInputStream * stream,
    GAsyncResult * result, GumQuickReadOperation * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_output_stream_construct)
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_close)
static void gum_quick_close_output_operation_start (
    GumQuickCloseOutputOperation * self);
static void gum_quick_close_output_operation_finish (GOutputStream * stream,
    GAsyncResult * result, GumQuickCloseOutputOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_write)
GUMJS_DECLARE_FUNCTION (gumjs_output_stream_write_all)
static JSValue gumjs_output_stream_write_with_strategy (JSContext * ctx,
    JSValueConst this_val, GumQuickArgs * args, GumQuickWriteStrategy strategy,
    GumQuickCore * core);
static void gum_quick_write_operation_dispose (GumQuickWriteOperation * self);
static void gum_quick_write_operation_start (GumQuickWriteOperation * self);
static void gum_quick_write_operation_finish (GOutputStream * stream,
    GAsyncResult * result, GumQuickWriteOperation * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_unix_input_stream_construct)
GUMJS_DECLARE_CONSTRUCTOR (gumjs_unix_output_stream_construct)

static gboolean gum_quick_unix_stream_ctor_args_parse (GumQuickArgs * args,
    gint * fd, gboolean * auto_close);

static const JSClassDef gumjs_io_stream_def =
{
  .class_name = "IOStream",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_io_stream_entries[] =
{
  JS_CGETSET_DEF ("input", gumjs_io_stream_get_input, NULL),
  JS_CGETSET_DEF ("output", gumjs_io_stream_get_output, NULL),
  JS_CFUNC_DEF ("_close", 0, gumjs_io_stream_close),
};

static const JSClassDef gumjs_input_stream_def =
{
  .class_name = "InputStream",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_input_stream_entries[] =
{
  JS_CFUNC_DEF ("_close", 0, gumjs_input_stream_close),
  JS_CFUNC_DEF ("_read", 0, gumjs_input_stream_read),
  JS_CFUNC_DEF ("_readAll", 0, gumjs_input_stream_read_all),
};

static const JSClassDef gumjs_output_stream_def =
{
  .class_name = "OutputStream",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_output_stream_entries[] =
{
  JS_CFUNC_DEF ("_close", 0, gumjs_output_stream_close),
  JS_CFUNC_DEF ("_write", 0, gumjs_output_stream_write),
  JS_CFUNC_DEF ("_writeAll", 0, gumjs_output_stream_write_all),
};

static const JSClassDef gumjs_unix_input_stream_def =
{
  .class_name = "UnixInputStream",
  .finalizer = _gum_quick_object_finalize,
};

static const JSClassDef gumjs_unix_output_stream_def =
{
  .class_name = "UnixOutputStream",
  .finalizer = _gum_quick_object_finalize,
};

void
_gum_quick_stream_init (GumQuickStream * self,
                        JSValue ns,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor, input_stream_proto, output_stream_proto;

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
  input_stream_proto = proto;
  ctor = JS_NewCFunction2 (ctx, gumjs_input_stream_construct,
      gumjs_input_stream_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_input_stream_entries,
      G_N_ELEMENTS (gumjs_input_stream_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_input_stream_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_output_stream_def, core,
      &self->output_stream_class, &proto);
  output_stream_proto = proto;
  ctor = JS_NewCFunction2 (ctx, gumjs_output_stream_construct,
      gumjs_output_stream_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_output_stream_entries,
      G_N_ELEMENTS (gumjs_output_stream_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_output_stream_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_unix_input_stream_def,
      self->input_stream_class, input_stream_proto, core,
      &self->native_input_stream_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_unix_input_stream_construct,
      gumjs_unix_input_stream_def.class_name, 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_DefinePropertyValueStr (ctx, ns, gumjs_unix_input_stream_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_unix_output_stream_def,
      self->output_stream_class, output_stream_proto, core,
      &self->native_output_stream_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_unix_output_stream_construct,
      gumjs_unix_output_stream_def.class_name, 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_DefinePropertyValueStr (ctx, ns, gumjs_unix_output_stream_def.class_name,
      ctor, JS_PROP_C_W_E);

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

  _gum_quick_object_manager_init (&self->objects, self, core);
}

void
_gum_quick_stream_flush (GumQuickStream * self)
{
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_stream_dispose (GumQuickStream * self)
{
  JSContext * ctx = self->core->ctx;

  _gum_quick_object_manager_free (&self->objects);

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

static JSValue
gum_quick_stream_wrap_object (GumQuickCore * core,
                              gpointer handle,
                              JSClassID klass)
{
  GumQuickStream * parent = gumjs_get_parent_module (core);
  JSContext * ctx = core->ctx;
  GumQuickObject * cached;
  JSValue wrapper;

  if (handle == NULL)
    return JS_NULL;

  cached = _gum_quick_object_manager_lookup (&parent->objects, handle);
  if (cached != NULL)
    return JS_DupValue (ctx, cached->wrapper);

  wrapper = JS_NewObjectClass (ctx, klass);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper,
      g_object_ref (handle));
  return wrapper;
}

JSValue
_gum_quick_stream_wrap_input (GumQuickCore * core,
                              GInputStream * stream)
{
  GumQuickStream * parent = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      parent->input_stream_class);
}

JSValue
_gum_quick_stream_wrap_output (GumQuickCore * core,
                               GOutputStream * stream)
{
  GumQuickStream * parent = gumjs_get_parent_module (core);
  return gum_quick_stream_wrap_object (core, stream,
      parent->output_stream_class);
}

static gboolean
gum_quick_io_stream_get (JSContext * ctx,
                         JSValueConst val,
                         GumQuickCore * core,
                         GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->io_stream_class, core,
      (gpointer *) object);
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
  GumQuickObject * self;
  JSAtom cache_atom;
  gpointer handle;
  GumQuickObject * cached;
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

  cached = _gum_quick_object_manager_lookup (&parent->objects, handle);
  if (cached != NULL)
    return JS_DupValue (ctx, cached->wrapper);

  wrapper = JS_NewObjectClass (ctx,
      is_output ? parent->output_stream_class : parent->input_stream_class);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper,
      g_object_ref (handle));

  if (cache_atom != JS_ATOM_NULL)
  {
    JS_DefinePropertyValue (ctx, this_val, cache_atom,
        JS_DupValue (ctx, wrapper), 0);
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

GUMJS_DEFINE_FUNCTION (gumjs_io_stream_close)
{
  GumQuickStream * parent;
  GumQuickObject * self;
  JSValue callback;
  GumQuickCloseIOStreamOperation * op;
  GPtrArray * dependencies;
  GumQuickObject * input, * output;

  parent = gumjs_get_parent_module (core);

  if (!gum_quick_io_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  op = _gum_quick_object_operation_new (GumQuickCloseIOStreamOperation, self,
      callback, gum_quick_close_io_stream_operation_start, NULL);

  dependencies = g_ptr_array_sized_new (2);

  input = _gum_quick_object_manager_lookup (&parent->objects,
      g_io_stream_get_input_stream (self->handle));
  if (input != NULL)
  {
    g_cancellable_cancel (input->cancellable);
    g_ptr_array_add (dependencies, input);
  }

  output = _gum_quick_object_manager_lookup (&parent->objects,
      g_io_stream_get_output_stream (self->handle));
  if (output != NULL)
  {
    g_cancellable_cancel (output->cancellable);
    g_ptr_array_add (dependencies, output);
  }

  g_cancellable_cancel (self->cancellable);

  _gum_quick_object_operation_schedule_when_idle (op, dependencies);

  g_ptr_array_unref (dependencies);

  return JS_UNDEFINED;
}

static void
gum_quick_close_io_stream_operation_start (
    GumQuickCloseIOStreamOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  g_io_stream_close_async (op->object->handle, G_PRIORITY_DEFAULT, NULL,
      (GAsyncReadyCallback) gum_quick_close_io_stream_operation_finish, self);
}

static void
gum_quick_stream_finish_close (GumQuickObjectOperation * op,
                               gboolean success,
                               GError ** error)
{
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GumQuickScope scope;
  JSValue argv[2];

  _gum_quick_scope_enter (&scope, core);

  argv[0] = _gum_quick_error_new_take_error (ctx, error, core);
  argv[1] = JS_NewBool (ctx, success);

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

static void
gum_quick_close_io_stream_operation_finish (
    GIOStream * stream,
    GAsyncResult * result,
    GumQuickCloseIOStreamOperation * self)
{
  GError * error = NULL;
  gboolean success = g_io_stream_close_finish (stream, result, &error);

  gum_quick_stream_finish_close (GUM_QUICK_OBJECT_OPERATION (self), success,
      &error);
}

static gboolean
gum_quick_input_stream_get (JSContext * ctx,
                            JSValueConst val,
                            GumQuickCore * core,
                            GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->input_stream_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_input_stream_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_input_stream_close)
{
  GumQuickObject * self;
  JSValue callback;
  GumQuickCloseInputOperation * op;

  if (!gum_quick_input_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  g_cancellable_cancel (self->cancellable);

  op = _gum_quick_object_operation_new (GumQuickCloseInputOperation, self,
      callback, gum_quick_close_input_operation_start, NULL);
  _gum_quick_object_operation_schedule_when_idle (op, NULL);

  return JS_UNDEFINED;
}

static void
gum_quick_close_input_operation_start (GumQuickCloseInputOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  g_input_stream_close_async (op->object->handle, G_PRIORITY_DEFAULT,
      NULL, (GAsyncReadyCallback) gum_quick_close_input_operation_finish, self);
}

static void
gum_quick_close_input_operation_finish (GInputStream * stream,
                                        GAsyncResult * result,
                                        GumQuickCloseInputOperation * self)
{
  GError * error = NULL;
  gboolean success = g_input_stream_close_finish (stream, result, &error);

  gum_quick_stream_finish_close (GUM_QUICK_OBJECT_OPERATION (self), success,
      &error);
}

GUMJS_DEFINE_FUNCTION (gumjs_input_stream_read)
{
  return gumjs_input_stream_read_with_strategy (ctx, this_val, args,
      GUM_QUICK_READ_SOME, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_input_stream_read_all)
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
  GumQuickObject * self;
  gsize size;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  gpointer buffer;
  GumQuickReadOperation * op;

  if (!gum_quick_input_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "ZF|V?", &size, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (size > (gsize) G_MAXINT32)
    return _gum_quick_throw_literal (ctx, "read size too large");

  /* GLib g_malloc(0) returns NULL, which fails GIO's non-null buffer assertion */
  buffer = g_try_malloc (MAX (size, 1));
  if (buffer == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  op = _gum_quick_object_operation_new (GumQuickReadOperation, self, callback,
      gum_quick_read_operation_start, gum_quick_read_operation_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->strategy = strategy;
  op->buffer = buffer;
  op->buffer_size = size;
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_read_operation_dispose (GumQuickReadOperation * self)
{
  g_free (self->buffer);
}

static void
gum_quick_read_operation_start (GumQuickReadOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickObject * stream = op->object;

  if (self->strategy == GUM_QUICK_READ_SOME)
  {
    g_input_stream_read_async (stream->handle, self->buffer, self->buffer_size,
        G_PRIORITY_DEFAULT, op->cancellable,
        (GAsyncReadyCallback) gum_quick_read_operation_finish, self);
  }
  else
  {
    g_assert (self->strategy == GUM_QUICK_READ_ALL);

    g_input_stream_read_all_async (stream->handle, self->buffer,
        self->buffer_size, G_PRIORITY_DEFAULT, op->cancellable,
        (GAsyncReadyCallback) gum_quick_read_operation_finish, self);
  }
}

static void
gum_quick_read_operation_finish (GInputStream * stream,
                                 GAsyncResult * result,
                                 GumQuickReadOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  gsize bytes_read = 0;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];
  gboolean emit_data;

  if (self->strategy == GUM_QUICK_READ_SOME)
  {
    gssize n;

    n = g_input_stream_read_finish (stream, result, &error);
    if (n > 0)
      bytes_read = (gsize) n;
  }
  else
  {
    g_assert (self->strategy == GUM_QUICK_READ_ALL);

    g_input_stream_read_all_finish (stream, result, &bytes_read, &error);
  }

  _gum_quick_scope_enter (&scope, op->core);

  if (self->strategy == GUM_QUICK_READ_ALL && bytes_read != self->buffer_size)
  {
    argv[0] = (error != NULL)
        ? _gum_quick_error_new_take_error (ctx, &error, core)
        : _gum_quick_error_new (ctx, "short read", core);
    emit_data = TRUE;
  }
  else if (error == NULL)
  {
    argv[0] = JS_NULL;
    emit_data = TRUE;
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    emit_data = FALSE;
  }

  if (emit_data)
  {
    if (bytes_read > 0 && bytes_read >= self->buffer_size / 2)
    {
      gpointer stolen = g_steal_pointer (&self->buffer);
      argv[1] = JS_NewArrayBuffer (ctx, stolen, bytes_read,
          _gum_quick_array_buffer_free, stolen, FALSE);
      if (JS_IsException (argv[1]))
        g_free (stolen);
    }
    else
    {
      argv[1] = JS_NewArrayBufferCopy (ctx, self->buffer, bytes_read);
    }

    if (JS_IsException (argv[1]))
    {
      JS_FreeValue (ctx, argv[0]);
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
  }
  else
  {
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);
  JS_FreeValue (ctx, argv[1]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

static gboolean
gum_quick_output_stream_get (JSContext * ctx,
                             JSValueConst val,
                             GumQuickCore * core,
                             GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->output_stream_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_output_stream_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_output_stream_close)
{
  GumQuickObject * self;
  JSValue callback;
  GumQuickCloseOutputOperation * op;

  if (!gum_quick_output_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  g_cancellable_cancel (self->cancellable);

  op = _gum_quick_object_operation_new (GumQuickCloseOutputOperation, self,
      callback, gum_quick_close_output_operation_start, NULL);
  _gum_quick_object_operation_schedule_when_idle (op, NULL);

  return JS_UNDEFINED;
}

static void
gum_quick_close_output_operation_start (GumQuickCloseOutputOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  g_output_stream_close_async (op->object->handle, G_PRIORITY_DEFAULT, NULL,
      (GAsyncReadyCallback) gum_quick_close_output_operation_finish, self);
}

static void
gum_quick_close_output_operation_finish (GOutputStream * stream,
                                         GAsyncResult * result,
                                         GumQuickCloseOutputOperation * self)
{
  GError * error = NULL;
  gboolean success = g_output_stream_close_finish (stream, result, &error);

  gum_quick_stream_finish_close (GUM_QUICK_OBJECT_OPERATION (self), success,
      &error);
}

GUMJS_DEFINE_FUNCTION (gumjs_output_stream_write)
{
  return gumjs_output_stream_write_with_strategy (ctx, this_val, args,
      GUM_QUICK_WRITE_SOME, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_output_stream_write_all)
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
  GumQuickObject * self;
  GBytes * bytes;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickWriteOperation * op;

  if (!gum_quick_output_stream_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "BF|V?", &bytes, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  op = _gum_quick_object_operation_new (GumQuickWriteOperation, self, callback,
      gum_quick_write_operation_start, gum_quick_write_operation_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->strategy = strategy;
  op->bytes = _gum_quick_args_steal_bytes (args, bytes);
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_write_operation_dispose (GumQuickWriteOperation * self)
{
  g_bytes_unref (self->bytes);
}

static void
gum_quick_write_operation_start (GumQuickWriteOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickObject * stream = op->object;
  gsize size;
  gconstpointer data = g_bytes_get_data (self->bytes, &size);
  gconstpointer buf = (data != NULL) ? data : "";

  if (self->strategy == GUM_QUICK_WRITE_SOME)
  {
    g_output_stream_write_async (stream->handle, buf, size,
        G_PRIORITY_DEFAULT, op->cancellable,
        (GAsyncReadyCallback) gum_quick_write_operation_finish, self);
  }
  else
  {
    g_assert (self->strategy == GUM_QUICK_WRITE_ALL);

    g_output_stream_write_all_async (stream->handle, buf, size,
        G_PRIORITY_DEFAULT, op->cancellable,
        (GAsyncReadyCallback) gum_quick_write_operation_finish, self);
  }
}

static void
gum_quick_write_operation_finish (GOutputStream * stream,
                                  GAsyncResult * result,
                                  GumQuickWriteOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  gsize bytes_written = 0;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  if (self->strategy == GUM_QUICK_WRITE_SOME)
  {
    gssize n;

    n = g_output_stream_write_finish (stream, result, &error);
    if (n > 0)
      bytes_written = (gsize) n;
  }
  else
  {
    g_assert (self->strategy == GUM_QUICK_WRITE_ALL);

    g_output_stream_write_all_finish (stream, result, &bytes_written, &error);
  }

  _gum_quick_scope_enter (&scope, op->core);

  if (self->strategy == GUM_QUICK_WRITE_ALL &&
      bytes_written != g_bytes_get_size (self->bytes))
  {
    argv[0] = (error != NULL)
        ? _gum_quick_error_new_take_error (ctx, &error, core)
        : _gum_quick_error_new (ctx, "short write", core);
  }
  else if (error == NULL)
  {
    argv[0] = JS_NULL;
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
  }

  argv[1] = JS_NewInt64 (ctx, bytes_written);

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

static JSValue
gum_quick_unix_stream_construct (JSContext * ctx,
                                 JSValueConst new_target,
                                 GumQuickArgs * args,
                                 GumQuickCore * core,
                                 gboolean is_output)
{
  GumQuickStream * parent = gumjs_get_parent_module (core);
  JSValue wrapper, proto;
  gint fd;
  gboolean auto_close;
  gpointer stream;

  if (!gum_quick_unix_stream_ctor_args_parse (args, &fd, &auto_close))
    return JS_EXCEPTION;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  if (JS_IsException (proto))
    return JS_EXCEPTION;
  wrapper = JS_NewObjectProtoClass (ctx, proto, is_output
      ? parent->native_output_stream_class
      : parent->native_input_stream_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  stream = is_output
      ? (gpointer) g_unix_output_stream_new (fd, auto_close)
      : (gpointer) g_unix_input_stream_new (fd, auto_close);
  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper, stream);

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
  if (!JS_IsNull (options))
  {
    JSContext * ctx = args->ctx;
    GumQuickCore * core = args->core;
    JSValue val;
    gboolean valid = TRUE;

    val = JS_GetProperty (ctx, options, GUM_QUICK_CORE_ATOM (core, autoClose));
    if (JS_IsException (val))
      return FALSE;
    if (!JS_IsUndefined (val))
      valid = _gum_quick_boolean_get (ctx, val, auto_close);
    JS_FreeValue (ctx, val);

    if (!valid)
      return FALSE;
  }

  return TRUE;
}
