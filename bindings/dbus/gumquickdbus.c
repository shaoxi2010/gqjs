/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickdbus.h"

#include "gumquickmacros.h"
#include "gumquickvariant.h"

#include <string.h>

typedef struct _GumQuickDBusGetOperation GumQuickDBusGetOperation;
typedef struct _GumQuickDBusCallOperation GumQuickDBusCallOperation;
typedef struct _GumQuickDBusSignalSub GumQuickDBusSignalSub;
typedef struct _GumQuickDBusOwnedName GumQuickDBusOwnedName;
typedef struct _GumQuickDBusExport GumQuickDBusExport;
typedef struct _GumQuickDBusAsyncInv GumQuickDBusAsyncInv;

struct _GumQuickDBusGetOperation
{
  GumQuickModuleOperation operation;
  GBusType bus_type;
};

struct _GumQuickDBusCallOperation
{
  GumQuickObjectOperation operation;
  gchar * bus_name;
  gchar * object_path;
  gchar * interface_name;
  gchar * method_name;
  GVariant * parameters;
};

struct _GumQuickDBusSignalSub
{
  gint ref_count;
  gint active;
  GumQuickDBus * module;
  GDBusConnection * conn;
  guint sub_id;
  JSValue callback;
};

struct _GumQuickDBusOwnedName
{
  gint ref_count;
  gint active;
  GumQuickDBus * module;
  GDBusConnection * conn;
  guint name_id;
  JSValue callback;
  gboolean settled;
};

struct _GumQuickDBusExport
{
  gint ref_count;
  gint active;
  GumQuickDBus * module;
  guint export_id;
  GDBusConnection * conn;
  GDBusNodeInfo * node;
  GArray * reg_ids;
  JSValue handlers;
};

struct _GumQuickDBusAsyncInv
{
  GDBusMethodInvocation * invocation;
  const GDBusMethodInfo * method_info;
  gboolean done;
};

static void gum_quick_dbus_async_inv_box_finalize (JSRuntime * rt, JSValue val);
static void gum_quick_dbus_clear_registrations (GumQuickDBus * self);

GUMJS_DECLARE_FUNCTION (gumjs_dbus_get)
static void gum_quick_dbus_get_op_start (GumQuickDBusGetOperation * self);
static void gum_quick_dbus_get_op_finish (GObject * source,
    GAsyncResult * result, GumQuickDBusGetOperation * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_dbus_connection_construct)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_call)
static void gum_quick_dbus_call_op_dispose (GumQuickDBusCallOperation * self);
static void gum_quick_dbus_call_op_start (GumQuickDBusCallOperation * self);
static void gum_quick_dbus_call_op_finish (GObject * source,
    GAsyncResult * result, GumQuickDBusCallOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unsubscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_own_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unown_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_export_object)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unexport_object)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_emit_signal)

static const JSCFunctionListEntry gumjs_dbus_entries[] =
{
  JS_CFUNC_DEF ("_get", 2, gumjs_dbus_get),
};

static const JSClassDef gumjs_dbus_connection_def =
{
  .class_name = "DBusConnection",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_dbus_connection_entries[] =
{
  JS_CFUNC_DEF ("_call", 7, gumjs_dbus_connection_call),
  JS_CFUNC_DEF ("subscribeSignal", 5, gumjs_dbus_connection_subscribe_signal),
  JS_CFUNC_DEF ("unsubscribeSignal", 1,
      gumjs_dbus_connection_unsubscribe_signal),
  JS_CFUNC_DEF ("_ownName", 2, gumjs_dbus_connection_own_name),
  JS_CFUNC_DEF ("unownName", 1, gumjs_dbus_connection_unown_name),
  JS_CFUNC_DEF ("exportObject", 3, gumjs_dbus_connection_export_object),
  JS_CFUNC_DEF ("unexportObject", 1, gumjs_dbus_connection_unexport_object),
  JS_CFUNC_DEF ("emitSignal", 6, gumjs_dbus_connection_emit_signal),
};

static const JSClassDef gumjs_dbus_async_inv_box_def =
{
  .class_name = "DBusAsyncInvBox",
  .finalizer = gum_quick_dbus_async_inv_box_finalize,
};

static GumQuickDBusSignalSub *
dbus_signal_sub_ref (GumQuickDBusSignalSub * s)
{
  g_atomic_int_inc (&s->ref_count);
  return s;
}

static void
dbus_signal_sub_unref (GumQuickDBusSignalSub * s)
{
  if (!g_atomic_int_dec_and_test (&s->ref_count))
    return;
  g_clear_object (&s->conn);
  g_free (s);
}

static void
dbus_signal_sub_detach (GumQuickDBusSignalSub * s)
{
  if (g_atomic_int_compare_and_exchange (&s->active, TRUE, FALSE))
  {
    GumQuickDBus * module = s->module;
    s->module = NULL;
    if (s->sub_id != 0 && s->conn != NULL)
    {
      guint id = s->sub_id;
      s->sub_id = 0;
      g_dbus_connection_signal_unsubscribe (s->conn, id);
    }
    if (!JS_IsUndefined (s->callback))
    {
      JS_FreeValue (module->core->ctx, s->callback);
      s->callback = JS_UNDEFINED;
    }
  }
  dbus_signal_sub_unref (s);
}

static GumQuickDBusOwnedName *
dbus_owned_name_ref (GumQuickDBusOwnedName * o)
{
  g_atomic_int_inc (&o->ref_count);
  return o;
}

static void
dbus_owned_name_unref (GumQuickDBusOwnedName * o)
{
  if (!g_atomic_int_dec_and_test (&o->ref_count))
    return;
  g_clear_object (&o->conn);
  g_free (o);
}

static void
dbus_owned_name_detach (GumQuickDBusOwnedName * o)
{
  if (g_atomic_int_compare_and_exchange (&o->active, TRUE, FALSE))
  {
    GumQuickDBus * module = o->module;
    o->module = NULL;
    if (o->name_id != 0)
    {
      guint id = o->name_id;
      o->name_id = 0;
      g_bus_unown_name (id);
    }
    if (!JS_IsUndefined (o->callback))
    {
      JS_FreeValue (module->core->ctx, o->callback);
      o->callback = JS_UNDEFINED;
    }
  }
  dbus_owned_name_unref (o);
}

static GumQuickDBusExport *
dbus_export_ref (GumQuickDBusExport * ex)
{
  g_atomic_int_inc (&ex->ref_count);
  return ex;
}

static void
dbus_export_unref (GumQuickDBusExport * ex)
{
  if (!g_atomic_int_dec_and_test (&ex->ref_count))
    return;
  g_clear_pointer (&ex->reg_ids, g_array_unref);
  g_clear_pointer (&ex->node, g_dbus_node_info_unref);
  g_clear_object (&ex->conn);
  g_free (ex);
}

static void
dbus_export_detach (GumQuickDBusExport * ex)
{
  if (g_atomic_int_compare_and_exchange (&ex->active, TRUE, FALSE))
  {
    GumQuickDBus * module = ex->module;
    ex->module = NULL;
    if (ex->reg_ids != NULL && ex->conn != NULL)
    {
      for (guint i = 0; i < ex->reg_ids->len; i++)
      {
        g_dbus_connection_unregister_object (ex->conn,
            g_array_index (ex->reg_ids, guint, i));
      }
      g_array_set_size (ex->reg_ids, 0);
    }
    if (!JS_IsUndefined (ex->handlers))
    {
      JS_FreeValue (module->core->ctx, ex->handlers);
      ex->handlers = JS_UNDEFINED;
    }
  }
  dbus_export_unref (ex);
}

void
_gum_quick_dbus_init (GumQuickDBus * self,
                      JSValue ns,
                      GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj, proto, ctor;

  self->core = core;
  self->flushing = FALSE;
  self->next_export_id = 0;
  self->exports = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_export_detach);
  self->subscriptions = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_signal_sub_detach);
  self->owned_names = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_owned_name_detach);

  _gum_quick_core_store_module_data (core, "dbus", self);
  _gum_quick_object_manager_init (&self->objects, self, core);

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_dbus_entries,
      G_N_ELEMENTS (gumjs_dbus_entries));
  JS_DefinePropertyValueStr (ctx, ns, "DBus", obj, JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_dbus_connection_def, core,
      &self->connection_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_dbus_connection_construct,
      gumjs_dbus_connection_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_dbus_connection_entries,
      G_N_ELEMENTS (gumjs_dbus_connection_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_dbus_connection_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_dbus_async_inv_box_def, core,
      &self->async_inv_box_class, &proto);
}

static void
gum_quick_dbus_clear_registrations (GumQuickDBus * self)
{
  self->flushing = TRUE;

  if (self->exports != NULL)
    g_hash_table_remove_all (self->exports);
  if (self->subscriptions != NULL)
    g_hash_table_remove_all (self->subscriptions);
  if (self->owned_names != NULL)
    g_hash_table_remove_all (self->owned_names);
}

void
_gum_quick_dbus_flush (GumQuickDBus * self)
{
  gum_quick_dbus_clear_registrations (self);
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_dbus_dispose (GumQuickDBus * self)
{
  gum_quick_dbus_clear_registrations (self);
}

void
_gum_quick_dbus_finalize (GumQuickDBus * self)
{
  _gum_quick_object_manager_free (&self->objects);
  g_clear_pointer (&self->exports, g_hash_table_unref);
  g_clear_pointer (&self->subscriptions, g_hash_table_unref);
  g_clear_pointer (&self->owned_names, g_hash_table_unref);
}

gboolean
_gum_quick_dbus_has_pending_activity (GumQuickDBus * self)
{
  return (self->exports != NULL && g_hash_table_size (self->exports) > 0) ||
      (self->subscriptions != NULL &&
          g_hash_table_size (self->subscriptions) > 0) ||
      (self->owned_names != NULL && g_hash_table_size (self->owned_names) > 0);
}

static GumQuickDBus *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "dbus");
}

static gboolean
gum_dbus_connection_get (JSContext * ctx,
                         JSValueConst val,
                         GumQuickCore * core,
                         GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->connection_class, core,
      (gpointer *) object);
}

static gboolean
gum_dbus_is_valid_single_signature (const gchar * sig)
{
  return sig != NULL && sig[0] != '\0' &&
      g_variant_is_signature (sig) &&
      g_variant_type_string_is_valid (sig);
}

static gchar *
dbus_sanitize_utf8_message (const gchar * msg,
                            gsize len,
                            const gchar * fallback)
{
  if (msg == NULL)
    return g_strdup (fallback);
  if (_gum_quick_utf8_validate ((const guint8 *) msg, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
    return g_strndup (msg, len);
  return g_utf8_make_valid (msg, (gssize) len);
}

static gchar *
dbus_js_value_to_utf8_message (JSContext * ctx,
                               JSValueConst val,
                               const gchar * fallback)
{
  size_t len = 0;
  const char * msg = JS_ToCStringLen (ctx, &len, val);
  gchar * sanitized;

  if (msg == NULL && JS_HasException (ctx))
    JS_FreeValue (ctx, JS_GetException (ctx));

  sanitized = dbus_sanitize_utf8_message (msg, len, fallback);
  if (msg != NULL)
    JS_FreeCString (ctx, msg);
  return sanitized;
}

static GVariant *
build_dbus_tuple (JSContext * ctx,
                  const gchar * sig,
                  JSValueConst args_val,
                  GumQuickCore * core,
                  GError ** error)
{
  gchar * tsig;
  JSValue wrapped = JS_UNDEFINED;
  JSValueConst target = args_val;
  GVariant * v;

  if (sig == NULL || sig[0] == '\0')
    return NULL;

  if (!g_variant_is_signature (sig))
  {
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "invalid D-Bus signature '%s'", sig);
    return NULL;
  }

  if (JS_IsUndefined (args_val) || JS_IsNull (args_val))
  {
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "missing arguments for D-Bus signature '%s'", sig);
    return NULL;
  }

  tsig = g_strdup_printf ("(%s)", sig);
  if (!g_variant_type_string_is_valid (tsig))
  {
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "invalid D-Bus signature '%s'", sig);
    g_free (tsig);
    return NULL;
  }

  if (!JS_IsArray (args_val))
  {
    wrapped = JS_NewArray (ctx);
    if (JS_IsException (wrapped) ||
        JS_DefinePropertyValueUint32 (ctx, wrapped, 0,
            JS_DupValue (ctx, args_val), JS_PROP_C_W_E) < 0)
    {
      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, wrapped);
      g_free (tsig);
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "out of memory");
      return NULL;
    }
    target = wrapped;
  }

  v = _gum_quick_js_to_variant_typed (ctx, target, G_VARIANT_TYPE (tsig), core,
      error);
  if (!JS_IsUndefined (wrapped))
    JS_FreeValue (ctx, wrapped);
  g_free (tsig);
  return v;
}

static JSValue
unpack_dbus_tuple (JSContext * ctx,
                   GVariant * v)
{
  if (v == NULL)
    return JS_UNDEFINED;
  if (g_variant_is_of_type (v, G_VARIANT_TYPE_TUPLE))
  {
    gsize n = g_variant_n_children (v);
    if (n == 0)
      return JS_UNDEFINED;
    if (n == 1)
    {
      GVariant * c = g_variant_get_child_value (v, 0);
      JSValue r = gum_quick_variant_to_js (ctx, c);
      g_variant_unref (c);
      return r;
    }
  }
  return gum_quick_variant_to_js (ctx, v);
}

/* ---- DBus._get ---- */

GUMJS_DEFINE_FUNCTION (gumjs_dbus_get)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  const gchar * bus_name;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GBusType bus_type;
  GumQuickDBusGetOperation * op;

  if (!_gum_quick_args_parse (args, "sF|V?", &bus_name, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  if (strcmp (bus_name, "session") == 0)
    bus_type = G_BUS_TYPE_SESSION;
  else if (strcmp (bus_name, "system") == 0)
    bus_type = G_BUS_TYPE_SYSTEM;
  else
    return _gum_quick_throw_literal (ctx, "bus must be 'session' or 'system'");

  op = _gum_quick_module_operation_new (GumQuickDBusGetOperation, parent,
      callback, gum_quick_dbus_get_op_start, NULL);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->bus_type = bus_type;
  _gum_quick_module_operation_schedule (op);
  return JS_UNDEFINED;
}

static void
gum_quick_dbus_get_op_start (GumQuickDBusGetOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);

  g_bus_get (self->bus_type, op->cancellable,
      (GAsyncReadyCallback) gum_quick_dbus_get_op_finish, self);
}

static void
gum_quick_dbus_get_op_finish (GObject * source,
                              GAsyncResult * result,
                              GumQuickDBusGetOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickDBus * module = (GumQuickDBus *) op->module;
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GDBusConnection * conn;
  GumQuickScope scope;
  JSValue argv[2];

  (void) source;
  conn = g_bus_get_finish (result, &error);

  _gum_quick_scope_enter (&scope, core);

  if (conn != NULL && module->flushing)
  {
    g_object_unref (conn);
    conn = NULL;
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "script is unloading");
  }

  if (conn != NULL)
  {
    /* g_bus_get() returns a process-wide singleton; reuse existing wrapper if already tracked. */
    GumQuickObject * existing =
        _gum_quick_object_manager_lookup (&module->objects, conn);
    JSValue wrapper;

    if (existing != NULL)
    {
      g_object_unref (conn);
      wrapper = JS_DupValue (ctx, existing->wrapper);
    }
    else
    {
      wrapper = JS_NewObjectClass (ctx, module->connection_class);
      if (JS_IsException (wrapper))
      {
        g_object_unref (conn);
        argv[0] = JS_GetException (ctx);
        argv[1] = JS_NULL;
        goto deliver;
      }
      _gum_quick_object_manager_add (&module->objects, ctx, wrapper, conn);
    }

    argv[0] = JS_NULL;
    argv[1] = wrapper;
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

deliver:
  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);
  _gum_quick_module_operation_finish (op);
}

/* ---- DBusConnection ---- */

GUMJS_DEFINE_CONSTRUCTOR (gumjs_dbus_connection_construct)
{
  return _gum_quick_throw_literal (ctx, "use DBus.session() or DBus.system()");
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_call)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  const gchar * bus_name, * object_path, * interface_name, * method_name;
  const gchar * sig;
  JSValue args_val, callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GError * error = NULL;
  GVariant * params;
  GumQuickDBusCallOperation * op;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?ssss?vF|V?", &bus_name, &object_path,
      &interface_name, &method_name, &sig, &args_val, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  /* Validate D-Bus identifiers before GDBus calls to prevent g_return_if_fail hangs. */
  if (bus_name != NULL && !g_dbus_is_name (bus_name))
    return _gum_quick_throw (ctx, "invalid D-Bus bus name '%s'", bus_name);
  if (!g_variant_is_object_path (object_path))
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", object_path);
  if (!g_dbus_is_interface_name (interface_name))
    return _gum_quick_throw (ctx, "invalid D-Bus interface name '%s'", interface_name);
  if (!g_dbus_is_member_name (method_name))
    return _gum_quick_throw (ctx, "invalid D-Bus method name '%s'", method_name);

  params = build_dbus_tuple (ctx, sig, args_val, core, &error);
  if (error != NULL)
    return _gum_quick_throw_error (ctx, &error);

  op = _gum_quick_object_operation_new (GumQuickDBusCallOperation, self,
      callback, gum_quick_dbus_call_op_start, gum_quick_dbus_call_op_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->bus_name = g_strdup (bus_name);
  op->object_path = g_strdup (object_path);
  op->interface_name = g_strdup (interface_name);
  op->method_name = g_strdup (method_name);
  op->parameters = params;
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_dbus_call_op_dispose (GumQuickDBusCallOperation * self)
{
  g_clear_pointer (&self->parameters, g_variant_unref);
  g_free (self->method_name);
  g_free (self->interface_name);
  g_free (self->object_path);
  g_free (self->bus_name);
}

static void
gum_quick_dbus_call_op_start (GumQuickDBusCallOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  g_dbus_connection_call (G_DBUS_CONNECTION (op->object->handle),
      self->bus_name, self->object_path, self->interface_name,
      self->method_name, self->parameters, NULL, G_DBUS_CALL_FLAGS_NONE, -1,
      op->cancellable,
      (GAsyncReadyCallback) gum_quick_dbus_call_op_finish, self);
}

static void
gum_quick_dbus_call_op_finish (GObject * source,
                               GAsyncResult * result,
                               GumQuickDBusCallOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GVariant * ret;
  GumQuickScope scope;
  JSValue argv[2];

  ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result,
      &error);

  _gum_quick_scope_enter (&scope, core);

  if (ret != NULL)
  {
    argv[1] = unpack_dbus_tuple (ctx, ret);
    g_variant_unref (ret);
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
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);
  _gum_quick_object_operation_finish (op);
}

/* ---- Signals ---- */

static void
on_dbus_signal (GDBusConnection * conn,
                const gchar * sender,
                const gchar * path,
                const gchar * iface,
                const gchar * member,
                GVariant * params,
                gpointer user_data)
{
  GumQuickDBusSignalSub * s = dbus_signal_sub_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn; (void) sender; (void) path; (void) iface; (void) member;
  if (!g_atomic_int_get (&s->active) || (parent = s->module) == NULL ||
      parent->flushing)
  {
    dbus_signal_sub_unref (s);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (g_atomic_int_get (&s->active) && s->module != NULL && !parent->flushing &&
      !JS_IsUndefined (s->callback))
  {
    JSContext * ctx = core->ctx;
    JSValue cb = JS_DupValue (ctx, s->callback);
    JSValue val = unpack_dbus_tuple (ctx, params);
    if (JS_IsException (val))
    {
      _gum_quick_scope_catch_and_emit (&scope);
    }
    else
    {
      _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 1, &val);
      JS_FreeValue (ctx, val);
    }
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_signal_sub_unref (s);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  const gchar * sender, * iface, * member, * path;
  JSValue callback;
  GumQuickDBusSignalSub * sub;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?s?s?s?F", &sender, &iface, &member,
      &path, &callback))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  if (sender != NULL && !g_dbus_is_name (sender))
    return _gum_quick_throw (ctx, "invalid D-Bus sender '%s'", sender);
  if (iface != NULL && !g_dbus_is_interface_name (iface))
    return _gum_quick_throw (ctx, "invalid D-Bus interface name '%s'", iface);
  if (member != NULL && !g_dbus_is_member_name (member))
    return _gum_quick_throw (ctx, "invalid D-Bus signal member '%s'", member);
  if (path != NULL && !g_variant_is_object_path (path))
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", path);

  sub = g_new0 (GumQuickDBusSignalSub, 1);
  sub->ref_count = 1;
  sub->active = TRUE;
  sub->module = parent;
  sub->conn = g_object_ref (G_DBUS_CONNECTION (self->handle));
  sub->callback = JS_DupValue (ctx, callback);

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  sub->sub_id = g_dbus_connection_signal_subscribe (sub->conn, sender, iface,
      member, path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_dbus_signal,
      dbus_signal_sub_ref (sub), (GDestroyNotify) dbus_signal_sub_unref);
  g_main_context_pop_thread_default (js_ctx);

  if (sub->sub_id == 0)
  {
    dbus_signal_sub_detach (sub);
    dbus_signal_sub_unref (sub);
    return _gum_quick_throw_literal (ctx, "failed to subscribe to D-Bus signal");
  }

  g_hash_table_insert (parent->subscriptions, GUINT_TO_POINTER (sub->sub_id),
      sub);
  return JS_NewUint32 (ctx, sub->sub_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unsubscribe_signal)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  guint sub_id;
  GumQuickDBusSignalSub * s;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &sub_id))
    return JS_EXCEPTION;

  s = g_hash_table_lookup (parent->subscriptions, GUINT_TO_POINTER (sub_id));
  if (s != NULL && s->conn == self->handle)
  {
    g_hash_table_remove (parent->subscriptions, GUINT_TO_POINTER (sub_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}

/* ---- Bus name ownership ---- */

static void
on_dbus_name_acquired (GDBusConnection * conn,
                       const gchar * name,
                       gpointer user_data)
{
  GumQuickDBusOwnedName * o = dbus_owned_name_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn; (void) name;
  if (!g_atomic_int_get (&o->active) || (parent = o->module) == NULL ||
      parent->flushing)
  {
    dbus_owned_name_unref (o);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (g_atomic_int_get (&o->active) && o->module != NULL && !parent->flushing &&
      !o->settled)
  {
    JSContext * ctx = core->ctx;
    JSValue cb = o->callback;
    JSValue argv[2];

    o->settled = TRUE;
    o->callback = JS_UNDEFINED;
    argv[0] = JS_NULL;
    argv[1] = JS_NewUint32 (ctx, o->name_id);
    _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 2, argv);
    JS_FreeValue (ctx, argv[1]);
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_owned_name_unref (o);
}

static void
on_dbus_name_lost (GDBusConnection * conn,
                   const gchar * name,
                   gpointer user_data)
{
  GumQuickDBusOwnedName * o = dbus_owned_name_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!g_atomic_int_get (&o->active) || (parent = o->module) == NULL ||
      parent->flushing)
  {
    dbus_owned_name_unref (o);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (g_atomic_int_get (&o->active) && o->module != NULL && !parent->flushing)
  {
    JSContext * ctx = core->ctx;
    guint name_id = o->name_id;

    if (!o->settled)
    {
      GError * err = g_error_new (GUM_ERROR, GUM_ERROR_FAILED,
          "Lost or failed to acquire D-Bus name '%s'", name);
      JSValue cb = o->callback;
      JSValue argv[2];

      o->settled = TRUE;
      o->callback = JS_UNDEFINED;
      argv[0] = _gum_quick_error_new_take_error (ctx, &err, core);
      argv[1] = JS_NULL;
      _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 2, argv);
      JS_FreeValue (ctx, argv[0]);
      JS_FreeValue (ctx, cb);
    }
    /* Release entry so failed or lost bus names never keep the event loop alive. */
    if (parent->owned_names != NULL &&
        g_hash_table_lookup (parent->owned_names, GUINT_TO_POINTER (name_id)) == o)
    {
      g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (name_id));
    }
  }
  _gum_quick_scope_leave (&scope);
  dbus_owned_name_unref (o);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_own_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  const gchar * name;
  JSValue callback;
  GumQuickDBusOwnedName * o;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "sF", &name, &callback))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  if (!g_dbus_is_name (name) || g_dbus_is_unique_name (name))
    return _gum_quick_throw (ctx, "invalid D-Bus well-known bus name '%s'", name);

  o = g_new0 (GumQuickDBusOwnedName, 1);
  o->ref_count = 1;
  o->active = TRUE;
  o->module = parent;
  o->conn = g_object_ref (G_DBUS_CONNECTION (self->handle));
  o->callback = JS_DupValue (ctx, callback);

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  o->name_id = g_bus_own_name_on_connection (o->conn, name,
      G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
      on_dbus_name_acquired, on_dbus_name_lost, dbus_owned_name_ref (o),
      (GDestroyNotify) dbus_owned_name_unref);
  g_main_context_pop_thread_default (js_ctx);

  if (o->name_id == 0)
  {
    dbus_owned_name_detach (o);
    dbus_owned_name_unref (o);
    return _gum_quick_throw (ctx, "failed to own D-Bus name '%s'", name);
  }

  g_hash_table_insert (parent->owned_names, GUINT_TO_POINTER (o->name_id), o);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unown_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  guint name_id;
  GumQuickDBusOwnedName * o;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &name_id))
    return JS_EXCEPTION;

  o = g_hash_table_lookup (parent->owned_names, GUINT_TO_POINTER (name_id));
  if (o != NULL && o->conn == self->handle)
  {
    g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (name_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}

/* ---- Server-side object export ---- */

static void
complete_dbus_reply (JSContext * ctx,
                     GumQuickCore * core,
                     GDBusMethodInvocation * inv,
                     const GDBusMethodInfo * minfo,
                     JSValueConst val)
{
  GString * sig;
  int n_out = 0;
  JSValue wrapped = JS_UNDEFINED;
  JSValueConst target = val;
  GError * err = NULL;
  GVariant * ret;

  if (minfo == NULL || minfo->out_args == NULL || minfo->out_args[0] == NULL)
  {
    g_dbus_method_invocation_return_value (inv, NULL);
    return;
  }

  sig = g_string_new ("(");
  for (; minfo->out_args[n_out] != NULL; n_out++)
    g_string_append (sig, minfo->out_args[n_out]->signature);
  g_string_append_c (sig, ')');

  if (n_out == 1)
  {
    wrapped = JS_NewArray (ctx);
    if (JS_IsException (wrapped) ||
        JS_DefinePropertyValueUint32 (ctx, wrapped, 0,
            JS_DupValue (ctx, val), JS_PROP_C_W_E) < 0)
    {
      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, wrapped);
      g_string_free (sig, TRUE);
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Marshal", "out of memory");
      return;
    }
    target = wrapped;
  }

  ret = _gum_quick_js_to_variant_typed (ctx, target, G_VARIANT_TYPE (sig->str),
      core, &err);
  if (!JS_IsUndefined (wrapped))
    JS_FreeValue (ctx, wrapped);
  g_string_free (sig, TRUE);

  if (err != NULL)
  {
    gchar * msg = dbus_sanitize_utf8_message (err->message,
        err->message != NULL ? strlen (err->message) : 0, "Marshal error");
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Marshal", msg);
    g_free (msg);
    g_error_free (err);
    return;
  }

  g_dbus_method_invocation_return_value (inv, ret);
  g_variant_unref (ret);
}

static void
gum_quick_dbus_async_inv_box_finalize (JSRuntime * rt,
                                       JSValue val)
{
  GumQuickCore * core = JS_GetRuntimeOpaque (rt);
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickDBusAsyncInv * ai;

  if (parent == NULL)
    return;

  ai = JS_GetOpaque (val, parent->async_inv_box_class);
  if (ai == NULL)
    return;

  JS_SetOpaque (val, NULL);
  if (!ai->done && ai->invocation != NULL)
  {
    g_dbus_method_invocation_return_dbus_error (ai->invocation,
        "org.gumqjs.Error.Unloaded", "Async D-Bus method did not settle");
  }
  g_clear_object (&ai->invocation);
  g_free (ai);
}

static gchar *
dbus_take_js_exception_message (JSContext * ctx,
                                const gchar * fallback)
{
  JSValue exc = JS_GetException (ctx);
  gchar * msg = dbus_js_value_to_utf8_message (ctx, exc, fallback);
  JS_FreeValue (ctx, exc);
  return msg;
}

static JSValue
on_exported_promise_settled (JSContext * ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst * argv,
                             int magic,
                             JSValue * func_data)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickDBusAsyncInv * ai = JS_GetOpaque (func_data[0],
      parent->async_inv_box_class);

  (void) this_val;
  if (ai == NULL || ai->done)
    return JS_UNDEFINED;
  ai->done = TRUE;

  if (parent->flushing)
  {
    g_dbus_method_invocation_return_dbus_error (ai->invocation,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
  }
  else
  {
    JSValueConst arg = (argc > 0) ? argv[0] : JS_UNDEFINED;
    if (magic == 0)
    {
      complete_dbus_reply (ctx, core, ai->invocation, ai->method_info, arg);
    }
    else
    {
      gchar * msg = dbus_js_value_to_utf8_message (ctx, arg, "Rejected");
      g_dbus_method_invocation_return_dbus_error (ai->invocation,
          "org.gumqjs.Error.Failed", msg);
      g_free (msg);
    }
  }

  g_object_unref (ai->invocation);
  g_free (ai);
  JS_SetOpaque (func_data[0], NULL);
  return JS_UNDEFINED;
}

static JSValue
find_iface_handlers (JSContext * ctx,
                     JSValueConst root,
                     const gchar * iface)
{
  JSValue sub = JS_GetPropertyStr (ctx, root, iface);
  if (JS_IsException (sub))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return JS_DupValue (ctx, root);
  }
  if (JS_IsObject (sub))
    return sub;
  JS_FreeValue (ctx, sub);
  return JS_DupValue (ctx, root);
}

static void
on_dbus_method_call (GDBusConnection * conn,
                     const gchar * sender,
                     const gchar * path,
                     const gchar * iface,
                     const gchar * method,
                     GVariant * params,
                     GDBusMethodInvocation * inv,
                     gpointer user_data)
{
  GumQuickDBusExport * ex = dbus_export_ref ((GumQuickDBusExport *) user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  JSClassID async_box_class;
  const GDBusMethodInfo * minfo;
  GumQuickScope scope;
  JSValue cont, methods, fn, ret, then_fn;
  gsize n_args;
  JSValue * argv;

  (void) conn; (void) sender; (void) path;
  if (!g_atomic_int_get (&ex->active) || (parent = ex->module) == NULL ||
      parent->flushing)
  {
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
    dbus_export_unref (ex);
    return;
  }

  core = parent->core;
  async_box_class = parent->async_inv_box_class;
  minfo = g_dbus_method_invocation_get_method_info (inv);
  _gum_quick_scope_enter (&scope, core);

  if (!g_atomic_int_get (&ex->active) || ex->module == NULL || parent->flushing)
  {
    _gum_quick_scope_leave (&scope);
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
    dbus_export_unref (ex);
    return;
  }

  ctx = core->ctx;
  cont = find_iface_handlers (ctx, ex->handlers, iface);
  methods = JS_GetPropertyStr (ctx, cont, "methods");
  if (JS_IsException (methods))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    methods = JS_UNDEFINED;
  }
  fn = JS_IsObject (methods)
      ? JS_GetPropertyStr (ctx, methods, method)
      : JS_GetPropertyStr (ctx, cont, method);
  JS_FreeValue (ctx, methods);
  if (JS_IsException (fn))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    fn = JS_UNDEFINED;
  }

  if (!JS_IsFunction (ctx, fn))
  {
    JS_FreeValue (ctx, fn);
    JS_FreeValue (ctx, cont);
    _gum_quick_scope_leave (&scope);
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.freedesktop.DBus.Error.UnknownMethod", "Method not implemented");
    dbus_export_unref (ex);
    return;
  }

  n_args = (params != NULL) ? g_variant_n_children (params) : 0;
  argv = (n_args > 0) ? g_new0 (JSValue, n_args) : NULL;
  for (gsize i = 0; i < n_args; i++)
  {
    GVariant * c = g_variant_get_child_value (params, i);
    argv[i] = gum_quick_variant_to_js (ctx, c);
    g_variant_unref (c);
    if (JS_IsException (argv[i]))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Failed to unmarshal D-Bus arguments");
      for (gsize j = 0; j < i; j++)
        JS_FreeValue (ctx, argv[j]);
      g_free (argv);
      JS_FreeValue (ctx, fn);
      JS_FreeValue (ctx, cont);
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Failed", msg);
      g_free (msg);
      _gum_quick_scope_leave (&scope);
      dbus_export_unref (ex);
      return;
    }
  }

  ret = JS_Call (ctx, fn, cont, (int) n_args, (JSValueConst *) argv);
  for (gsize i = 0; i < n_args; i++)
    JS_FreeValue (ctx, argv[i]);
  g_free (argv);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, cont);

  if (JS_IsException (ret))
  {
    gchar * msg = dbus_take_js_exception_message (ctx, "Error");
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Failed", msg);
    g_free (msg);
    _gum_quick_scope_leave (&scope);
    dbus_export_unref (ex);
    return;
  }

  then_fn = JS_IsObject (ret) ? JS_GetPropertyStr (ctx, ret, "then")
                              : JS_UNDEFINED;
  if (JS_IsException (then_fn))
  {
    gchar * msg = dbus_take_js_exception_message (ctx, "Error reading .then");
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Failed", msg);
    g_free (msg);
    JS_FreeValue (ctx, ret);
    _gum_quick_scope_leave (&scope);
    dbus_export_unref (ex);
    return;
  }
  if (JS_IsFunction (ctx, then_fn))
  {
    JSValue box = JS_NewObjectClass (ctx, async_box_class);
    JSValue on_ok = JS_UNDEFINED;
    JSValue on_err = JS_UNDEFINED;
    GumQuickDBusAsyncInv * ai;

    if (JS_IsException (box))
    {
      gchar * msg = dbus_take_js_exception_message (ctx, "Out of memory");
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Failed", msg);
      g_free (msg);
      JS_FreeValue (ctx, then_fn);
      JS_FreeValue (ctx, ret);
      _gum_quick_scope_leave (&scope);
      dbus_export_unref (ex);
      return;
    }

    ai = g_new0 (GumQuickDBusAsyncInv, 1);
    ai->invocation = g_object_ref (inv);
    ai->method_info = minfo;
    JS_SetOpaque (box, ai);

    on_ok = JS_NewCFunctionData (ctx, on_exported_promise_settled,
        1, 0, 1, &box);
    on_err = JS_NewCFunctionData (ctx, on_exported_promise_settled,
        1, 1, 1, &box);
    if (JS_IsException (on_ok) || JS_IsException (on_err))
    {
      gchar * msg = dbus_take_js_exception_message (ctx, "Out of memory");
      GumQuickDBusAsyncInv * cur = JS_GetOpaque (box, async_box_class);
      if (cur != NULL && !cur->done)
      {
        cur->done = TRUE;
        g_dbus_method_invocation_return_dbus_error (cur->invocation,
            "org.gumqjs.Error.Failed", msg);
      }
      g_free (msg);
    }
    else
    {
      JSValue targs[2] = { on_ok, on_err };
      JSValue chained = JS_Call (ctx, then_fn, ret, 2, targs);
      if (JS_IsException (chained))
      {
        gchar * msg = dbus_take_js_exception_message (ctx,
            "Error attaching .then");
        /* Re-fetch opaque: synchronous settle inside .then() may have already freed ai. */
        GumQuickDBusAsyncInv * cur = JS_GetOpaque (box, async_box_class);
        if (cur != NULL && !cur->done)
        {
          cur->done = TRUE;
          g_dbus_method_invocation_return_dbus_error (cur->invocation,
              "org.gumqjs.Error.Failed", msg);
        }
        g_free (msg);
      }
      JS_FreeValue (ctx, chained);
    }
    JS_FreeValue (ctx, on_ok);
    JS_FreeValue (ctx, on_err);
    JS_FreeValue (ctx, box);
    JS_FreeValue (ctx, then_fn);
    JS_FreeValue (ctx, ret);
    _gum_quick_scope_leave (&scope);
    dbus_export_unref (ex);
    return;
  }
  JS_FreeValue (ctx, then_fn);

  complete_dbus_reply (ctx, core, inv, minfo, ret);
  JS_FreeValue (ctx, ret);
  _gum_quick_scope_leave (&scope);
  dbus_export_unref (ex);
}

static GVariant *
on_dbus_get_property (GDBusConnection * conn,
                      const gchar * sender,
                      const gchar * path,
                      const gchar * iface,
                      const gchar * prop,
                      GError ** error,
                      gpointer user_data)
{
  GumQuickDBusExport * ex = dbus_export_ref ((GumQuickDBusExport *) user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  GDBusInterfaceInfo * ii;
  const GDBusPropertyInfo * pi;
  GumQuickScope scope;
  JSValue cont, props, val = JS_UNDEFINED;
  gboolean found = FALSE;
  gboolean write_only = FALSE;
  GVariant * res = NULL;

  (void) conn; (void) sender; (void) path;
  if (!g_atomic_int_get (&ex->active) || (parent = ex->module) == NULL ||
      parent->flushing)
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    dbus_export_unref (ex);
    return NULL;
  }

  ii = g_dbus_node_info_lookup_interface (ex->node, iface);
  pi = (ii != NULL) ? g_dbus_interface_info_lookup_property (ii, prop) : NULL;
  if (pi != NULL && (pi->flags & G_DBUS_PROPERTY_INFO_FLAGS_READABLE) == 0)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Property '%s' is not readable", prop);
    dbus_export_unref (ex);
    return NULL;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (!g_atomic_int_get (&ex->active) || ex->module == NULL || parent->flushing)
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_scope_leave (&scope);
    dbus_export_unref (ex);
    return NULL;
  }

  ctx = core->ctx;
  cont = find_iface_handlers (ctx, ex->handlers, iface);
  props = JS_GetPropertyStr (ctx, cont, "properties");
  if (JS_IsException (props))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    props = JS_UNDEFINED;
  }
  if (JS_IsObject (props))
  {
    JSValue entry = JS_GetPropertyStr (ctx, props, prop);
    if (!JS_IsUndefined (entry))
    {
      found = TRUE;
      if (JS_IsException (entry))
      {
        val = JS_EXCEPTION;
      }
      else if (JS_IsObject (entry))
      {
        JSValue getter = JS_GetPropertyStr (ctx, entry, "get");
        if (JS_IsException (getter))
        {
          val = JS_EXCEPTION;
        }
        else if (JS_IsFunction (ctx, getter))
        {
          val = JS_Call (ctx, getter, cont, 0, NULL);
        }
        else
        {
          JSValue setter = JS_GetPropertyStr (ctx, entry, "set");
          if (JS_IsException (setter))
            val = JS_EXCEPTION;
          else if (JS_IsFunction (ctx, setter))
            write_only = TRUE;
          else
            val = JS_DupValue (ctx, entry);
          JS_FreeValue (ctx, setter);
        }
        JS_FreeValue (ctx, getter);
      }
      else
      {
        val = JS_DupValue (ctx, entry);
      }
    }
    JS_FreeValue (ctx, entry);
  }
  JS_FreeValue (ctx, props);
  JS_FreeValue (ctx, cont);

  if (!found)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
        "Property '%s' not implemented", prop);
  }
  else if (write_only)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Property '%s' is write-only", prop);
  }
  else if (JS_IsException (val))
  {
    gchar * msg = dbus_take_js_exception_message (ctx,
        "Property getter threw");
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
    g_free (msg);
  }
  else
  {
    GError * marshal_err = NULL;
    res = _gum_quick_js_to_variant_typed (ctx, val,
        pi ? G_VARIANT_TYPE (pi->signature) : G_VARIANT_TYPE_VARIANT,
        core, &marshal_err);
    JS_FreeValue (ctx, val);
    if (marshal_err != NULL)
    {
      gchar * msg = dbus_sanitize_utf8_message (marshal_err->message,
          marshal_err->message != NULL ? strlen (marshal_err->message) : 0,
          "Marshal error");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
      g_error_free (marshal_err);
    }
  }
  _gum_quick_scope_leave (&scope);
  dbus_export_unref (ex);
  return res;
}

static gboolean
on_dbus_set_property (GDBusConnection * conn,
                      const gchar * sender,
                      const gchar * path,
                      const gchar * iface,
                      const gchar * prop,
                      GVariant * value,
                      GError ** error,
                      gpointer user_data)
{
  GumQuickDBusExport * ex = dbus_export_ref ((GumQuickDBusExport *) user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickScope scope;
  JSValue cont, props, entry = JS_UNDEFINED, setter = JS_UNDEFINED;
  gboolean ok = FALSE;

  (void) conn; (void) sender; (void) path;
  if (!g_atomic_int_get (&ex->active) || (parent = ex->module) == NULL ||
      parent->flushing)
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    dbus_export_unref (ex);
    return FALSE;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (!g_atomic_int_get (&ex->active) || ex->module == NULL || parent->flushing)
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_scope_leave (&scope);
    dbus_export_unref (ex);
    return FALSE;
  }

  ctx = core->ctx;
  cont = find_iface_handlers (ctx, ex->handlers, iface);
  props = JS_GetPropertyStr (ctx, cont, "properties");
  if (JS_IsException (props))
  {
    gchar * msg = dbus_take_js_exception_message (ctx,
        "Error reading properties");
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
    g_free (msg);
    goto done;
  }
  if (JS_IsObject (props))
  {
    entry = JS_GetPropertyStr (ctx, props, prop);
    if (JS_IsException (entry))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Error reading property descriptor");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
      goto done;
    }
  }
  if (JS_IsObject (entry))
  {
    setter = JS_GetPropertyStr (ctx, entry, "set");
    if (JS_IsException (setter))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Error reading property setter");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
      goto done;
    }
  }
  if (JS_IsFunction (ctx, setter))
  {
    JSValue arg = gum_quick_variant_to_js (ctx, value);
    if (JS_IsException (arg))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Failed to unmarshal D-Bus property value");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
    }
    else
    {
      JSValue ret = JS_Call (ctx, setter, cont, 1, &arg);
      JS_FreeValue (ctx, arg);
      if (JS_IsException (ret))
      {
        gchar * msg = dbus_take_js_exception_message (ctx,
            "Property setter threw");
        g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
        g_free (msg);
      }
      else
      {
        JS_FreeValue (ctx, ret);
        ok = TRUE;
      }
    }
  }
  else
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY,
        "Property '%s' is not writable", prop);
  }

done:
  JS_FreeValue (ctx, setter);
  JS_FreeValue (ctx, entry);
  JS_FreeValue (ctx, props);
  JS_FreeValue (ctx, cont);
  _gum_quick_scope_leave (&scope);
  dbus_export_unref (ex);
  return ok;
}

static gboolean
gum_dbus_validate_args (GDBusArgInfo * const * arg_list,
                        const gchar * kind,
                        GError ** error)
{
  if (arg_list == NULL)
    return TRUE;
  for (int i = 0; arg_list[i] != NULL; i++)
  {
    if (!gum_dbus_is_valid_single_signature (arg_list[i]->signature))
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus %s argument signature '%s'",
          kind, arg_list[i]->signature ? arg_list[i]->signature : "");
      return FALSE;
    }
  }
  return TRUE;
}

static gboolean
gum_dbus_validate_node_info (const GDBusNodeInfo * node,
                             GError ** error)
{
  if (node->interfaces == NULL || node->interfaces[0] == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "XML defines no interfaces");
    return FALSE;
  }

  for (int i = 0; node->interfaces[i] != NULL; i++)
  {
    const GDBusInterfaceInfo * iface = node->interfaces[i];

    if (iface->name == NULL || !g_dbus_is_interface_name (iface->name))
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus interface name '%s'", iface->name ? iface->name : "");
      return FALSE;
    }

    if (iface->methods != NULL)
    {
      for (int m = 0; iface->methods[m] != NULL; m++)
      {
        const GDBusMethodInfo * mi = iface->methods[m];
        if (mi->name == NULL || !g_dbus_is_member_name (mi->name))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus method name '%s'", mi->name ? mi->name : "");
          return FALSE;
        }
        if (!gum_dbus_validate_args (mi->in_args, "in", error) ||
            !gum_dbus_validate_args (mi->out_args, "out", error))
          return FALSE;
      }
    }

    if (iface->signals != NULL)
    {
      for (int s = 0; iface->signals[s] != NULL; s++)
      {
        const GDBusSignalInfo * si = iface->signals[s];
        if (si->name == NULL || !g_dbus_is_member_name (si->name))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus signal name '%s'", si->name ? si->name : "");
          return FALSE;
        }
        if (!gum_dbus_validate_args (si->args, "signal", error))
          return FALSE;
      }
    }

    if (iface->properties != NULL)
    {
      for (int p = 0; iface->properties[p] != NULL; p++)
      {
        const GDBusPropertyInfo * pi = iface->properties[p];
        if (pi->name == NULL || pi->name[0] == '\0')
        {
          g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid empty D-Bus property name");
          return FALSE;
        }
        if (!gum_dbus_is_valid_single_signature (pi->signature))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus property signature '%s'",
              pi->signature ? pi->signature : "");
          return FALSE;
        }
      }
    }
  }

  return TRUE;
}

static const GDBusInterfaceVTable gum_quick_dbus_vtable =
{
  .method_call = on_dbus_method_call,
  .get_property = on_dbus_get_property,
  .set_property = on_dbus_set_property,
};

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_export_object)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  const gchar * path, * xml;
  JSValue handlers;
  GError * error = NULL;
  GDBusNodeInfo * node;
  GumQuickDBusExport * ex;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssO", &path, &xml, &handlers))
    return JS_EXCEPTION;
  if (!g_variant_is_object_path (path))
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", path);
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  node = g_dbus_node_info_new_for_xml (xml, &error);
  if (node == NULL)
    return _gum_quick_throw_error (ctx, &error);

  if (!gum_dbus_validate_node_info (node, &error))
  {
    g_dbus_node_info_unref (node);
    return _gum_quick_throw_error (ctx, &error);
  }

  ex = g_new0 (GumQuickDBusExport, 1);
  ex->ref_count = 1;
  ex->active = TRUE;
  ex->module = parent;
  ex->conn = g_object_ref (G_DBUS_CONNECTION (self->handle));
  ex->node = node;
  ex->reg_ids = g_array_new (FALSE, FALSE, sizeof (guint));
  ex->handlers = JS_DupValue (ctx, handlers);

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  for (int i = 0; node->interfaces[i] != NULL; i++)
  {
    guint rid = g_dbus_connection_register_object (ex->conn, path,
        node->interfaces[i], &gum_quick_dbus_vtable, dbus_export_ref (ex),
        (GDestroyNotify) dbus_export_unref, &error);
    if (rid == 0)
    {
      dbus_export_unref (ex);
      g_main_context_pop_thread_default (js_ctx);
      dbus_export_detach (ex);
      if (error != NULL)
        return _gum_quick_throw_error (ctx, &error);
      return _gum_quick_throw_literal (ctx, "failed to register D-Bus object");
    }
    g_array_append_val (ex->reg_ids, rid);
  }
  g_main_context_pop_thread_default (js_ctx);

  ex->export_id = ++parent->next_export_id;
  g_hash_table_insert (parent->exports, GUINT_TO_POINTER (ex->export_id), ex);
  return JS_NewUint32 (ctx, ex->export_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unexport_object)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  guint export_id;
  GumQuickDBusExport * ex;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &export_id))
    return JS_EXCEPTION;

  ex = g_hash_table_lookup (parent->exports, GUINT_TO_POINTER (export_id));
  if (ex != NULL && ex->conn == self->handle)
  {
    g_hash_table_remove (parent->exports, GUINT_TO_POINTER (export_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_emit_signal)
{
  GumQuickObject * self;
  const gchar * dest, * path, * iface, * name;
  const gchar * sig = NULL;
  JSValue args_val = JS_UNDEFINED;
  GError * error = NULL;
  GVariant * params;
  gboolean ok;

  if (!gum_dbus_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?sss|s?v", &dest, &path, &iface, &name,
      &sig, &args_val))
    return JS_EXCEPTION;

  if (dest != NULL && !g_dbus_is_name (dest))
    return _gum_quick_throw (ctx, "invalid D-Bus destination '%s'", dest);
  if (!g_variant_is_object_path (path))
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", path);
  if (!g_dbus_is_interface_name (iface))
    return _gum_quick_throw (ctx, "invalid D-Bus interface name '%s'", iface);
  if (!g_dbus_is_member_name (name))
    return _gum_quick_throw (ctx, "invalid D-Bus signal name '%s'", name);

  params = build_dbus_tuple (ctx, sig, args_val, core, &error);
  if (error != NULL)
    return _gum_quick_throw_error (ctx, &error);

  ok = g_dbus_connection_emit_signal (G_DBUS_CONNECTION (self->handle), dest,
      path, iface, name, params, &error);
  g_clear_pointer (&params, g_variant_unref);
  if (!ok)
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}
