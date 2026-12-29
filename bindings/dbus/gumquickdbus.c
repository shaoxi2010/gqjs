/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickdbus-priv.h"

typedef struct _GumQuickDBusConn GumQuickDBusConn;

struct _GumQuickDBusConn
{
  GumQuickDBus * module;
  GDBusConnection * conn;
  JSValue wrapper; /* borrowed weak JSValue; removed from module->connections on finalize */
};

typedef struct
{
  GumQuickDBus * module;
  GDBusConnection * conn;
} GumQuickDBusGetBuild;

static void gum_quick_dbus_clear_registrations (GumQuickDBus * self);

GUMJS_DECLARE_FUNCTION (gumjs_dbus_session)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_system)
GUMJS_DECLARE_GETTER (gumjs_dbus_get_current_invocation)
static void gum_quick_dbus_get_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * promise);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_dbus_connection_construct)
GUMJS_DECLARE_FINALIZER (gumjs_dbus_connection_finalize)
GUMJS_DECLARE_GETTER (gumjs_dbus_connection_get_unique_name)
GUMJS_DECLARE_GETTER (gumjs_dbus_connection_get_is_closed)

static const JSCFunctionListEntry gumjs_dbus_entries[] =
{
  JS_CFUNC_DEF ("session", 0, gumjs_dbus_session),
  JS_CFUNC_DEF ("system", 0, gumjs_dbus_system),
  JS_CGETSET_DEF ("currentInvocation", gumjs_dbus_get_current_invocation, NULL),
};

static const JSClassDef gumjs_dbus_connection_def =
{
  .class_name = "DBusConnection",
  .finalizer = gumjs_dbus_connection_finalize,
};

static const JSCFunctionListEntry gumjs_dbus_connection_entries[] =
{
  JS_CGETSET_DEF ("uniqueName", gumjs_dbus_connection_get_unique_name, NULL),
  JS_CGETSET_DEF ("isClosed", gumjs_dbus_connection_get_is_closed, NULL),
};

void
_gum_quick_dbus_slot_init (GumQuickDBusSlot * slot,
                           GumQuickDBus * module,
                           GDBusConnection * conn,
                           GumQuickDBusSlotDetachFunc detach_fn,
                           GumQuickDBusSlotFreeFunc free_fn)
{
  slot->ref_count = 1;
  slot->active = TRUE;
  slot->module = module;
  slot->conn = g_object_ref (conn);
  slot->detach_fn = detach_fn;
  slot->free_fn = free_fn;
}

gpointer
_gum_quick_dbus_slot_ref (gpointer data)
{
  GumQuickDBusSlot * slot = data;
  g_atomic_int_inc (&slot->ref_count);
  return slot;
}

void
_gum_quick_dbus_slot_unref (gpointer data)
{
  GumQuickDBusSlot * slot = data;
  if (!g_atomic_int_dec_and_test (&slot->ref_count))
    return;
  if (slot->free_fn != NULL)
    slot->free_fn (slot);
  g_clear_object (&slot->conn);
  g_free (slot);
}

void
_gum_quick_dbus_slot_detach (gpointer data)
{
  GumQuickDBusSlot * slot = data;
  if (g_atomic_int_compare_and_exchange (&slot->active, TRUE, FALSE))
  {
    GumQuickDBus * module = slot->module;
    slot->module = NULL;
    if (slot->detach_fn != NULL)
      slot->detach_fn (slot, module);
  }
  _gum_quick_dbus_slot_unref (slot);
}

gboolean
_gum_quick_dbus_slot_is_live (GumQuickDBusSlot * slot,
                              GumQuickDBus ** out_module)
{
  GumQuickDBus * module;
  if (!g_atomic_int_get (&slot->active))
    return FALSE;
  module = slot->module;
  if (module == NULL || module->flushing)
    return FALSE;
  if (out_module != NULL)
    *out_module = module;
  return TRUE;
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
  self->current_invocation = NULL;
  self->connections = g_hash_table_new (g_direct_hash, g_direct_equal);
  self->exports = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, _gum_quick_dbus_slot_detach);
  self->subscriptions = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, _gum_quick_dbus_slot_detach);
  self->owned_names = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, _gum_quick_dbus_slot_detach);
  self->watched_names = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, _gum_quick_dbus_slot_detach);
  self->pending_invocations = g_hash_table_new (g_direct_hash, g_direct_equal);

  _gum_quick_core_store_module_data (core, "dbus", self);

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
  _gum_quick_dbus_client_register (ctx, proto);
  _gum_quick_dbus_export_register (ctx, proto);
  JS_DefinePropertyValueStr (ctx, ns, gumjs_dbus_connection_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_dbus_export_init_classes (self, ctx, core);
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
  if (self->watched_names != NULL)
    g_hash_table_remove_all (self->watched_names);

  _gum_quick_dbus_export_flush_invocations (self);
}

void
_gum_quick_dbus_flush (GumQuickDBus * self)
{
  gum_quick_dbus_clear_registrations (self);
}

void
_gum_quick_dbus_dispose (GumQuickDBus * self)
{
  gum_quick_dbus_clear_registrations (self);

  if (self->connections != NULL)
  {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init (&iter, self->connections);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      GumQuickDBusConn * box = value;
      box->module = NULL;
    }
    g_hash_table_remove_all (self->connections);
  }
}

void
_gum_quick_dbus_finalize (GumQuickDBus * self)
{
  g_clear_pointer (&self->connections, g_hash_table_unref);
  g_clear_pointer (&self->exports, g_hash_table_unref);
  g_clear_pointer (&self->subscriptions, g_hash_table_unref);
  g_clear_pointer (&self->owned_names, g_hash_table_unref);
  g_clear_pointer (&self->watched_names, g_hash_table_unref);
  g_clear_pointer (&self->pending_invocations, g_hash_table_unref);
}

gboolean
_gum_quick_dbus_has_pending_activity (GumQuickDBus * self)
{
  return (self->exports != NULL && g_hash_table_size (self->exports) > 0) ||
      (self->subscriptions != NULL &&
          g_hash_table_size (self->subscriptions) > 0) ||
      (self->owned_names != NULL &&
          g_hash_table_size (self->owned_names) > 0) ||
      (self->watched_names != NULL &&
          g_hash_table_size (self->watched_names) > 0) ||
      (self->pending_invocations != NULL &&
          g_hash_table_size (self->pending_invocations) > 0);
}

GumQuickDBus *
_gum_quick_dbus_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "dbus");
}

gboolean
_gum_quick_dbus_connection_get (JSContext * ctx,
                                JSValueConst val,
                                GumQuickCore * core,
                                GDBusConnection ** out_conn)
{
  GumQuickDBusConn * box = NULL;

  if (!_gum_quick_unwrap (ctx, val,
      _gum_quick_dbus_get_parent_module (core)->connection_class, core,
      (gpointer *) &box))
    return FALSE;

  *out_conn = box->conn;
  return TRUE;
}

GUMJS_DEFINE_FINALIZER (gumjs_dbus_connection_finalize)
{
  GumQuickDBusConn * box = JS_GetOpaque (val, JS_GetClassID (val));

  (void) rt;
  (void) core;
  if (box == NULL)
    return;

  JS_SetOpaque (val, NULL);
  if (box->module != NULL && box->module->connections != NULL)
    g_hash_table_remove (box->module->connections, box->conn);
  g_clear_object (&box->conn);
  g_slice_free (GumQuickDBusConn, box);
}

gboolean
_gum_quick_dbus_is_valid_single_signature (const gchar * sig)
{
  return sig != NULL && sig[0] != '\0' &&
      g_variant_is_signature (sig) &&
      g_variant_type_string_is_valid (sig);
}

gchar *
_gum_quick_dbus_sanitize_utf8_message (const gchar * msg,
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

gchar *
_gum_quick_dbus_js_value_to_utf8_message (JSContext * ctx,
                                          JSValueConst val,
                                          const gchar * fallback)
{
  size_t len = 0;
  const char * msg = JS_ToCStringLen (ctx, &len, val);
  gchar * sanitized;

  if (msg == NULL && JS_HasException (ctx))
    JS_FreeValue (ctx, JS_GetException (ctx));

  sanitized = _gum_quick_dbus_sanitize_utf8_message (msg, len, fallback);
  if (msg != NULL)
    JS_FreeCString (ctx, msg);
  return sanitized;
}

GVariant *
_gum_quick_dbus_build_tuple (JSContext * ctx,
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
  if (v != NULL && !_gum_quick_variant_is_dbus_compatible (v, TRUE))
  {
    g_variant_unref (v);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "GVariant contains a type (such as Maybe 'm*' or empty tuple '()') "
        "unsupported by the D-Bus wire protocol");
    return NULL;
  }
  return v;
}

JSValue
_gum_quick_dbus_unpack_tuple (JSContext * ctx,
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

gboolean
_gum_quick_dbus_define_nullable_string_prop (JSContext * ctx,
                                             JSValueConst obj,
                                             const gchar * prop_name,
                                             const gchar * str)
{
  JSValue val = (str != NULL) ? JS_NewString (ctx, str) : JS_NULL;
  if (JS_IsException (val))
    return FALSE;
  if (JS_DefinePropertyValueStr (ctx, obj, prop_name, val, JS_PROP_C_W_E) < 0)
    return FALSE;
  return TRUE;
}

GUMJS_DEFINE_GETTER (gumjs_dbus_get_current_invocation)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  const GumQuickDBusInvocationContext * ic = parent->current_invocation;
  JSValue obj;

  (void) this_val;
  if (ic == NULL)
    return JS_NULL;

  obj = JS_NewObject (ctx);
  if (JS_IsException (obj))
    return JS_EXCEPTION;

  if (!_gum_quick_dbus_define_nullable_string_prop (ctx, obj, "sender",
          ic->sender) ||
      !_gum_quick_dbus_define_nullable_string_prop (ctx, obj, "path",
          ic->path) ||
      !_gum_quick_dbus_define_nullable_string_prop (ctx, obj, "iface",
          ic->iface) ||
      !_gum_quick_dbus_define_nullable_string_prop (ctx, obj, "member",
          ic->member))
  {
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }

  return obj;
}

static JSValue
gum_quick_dbus_get_build (JSContext * ctx,
                          GumQuickCore * core,
                          gpointer build_data)
{
  GumQuickDBusGetBuild * bd = build_data;
  GumQuickDBus * module = bd->module;
  GumQuickDBusConn * existing;
  JSValue wrapper;
  GumQuickDBusConn * box;

  (void) core;
  if (module->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  /* g_bus_get() returns a process-wide singleton; reuse existing wrapper if already tracked. */
  existing = (module->connections != NULL)
      ? g_hash_table_lookup (module->connections, bd->conn) : NULL;
  if (existing != NULL)
  {
    g_clear_object (&bd->conn);
    return JS_DupValue (ctx, existing->wrapper);
  }

  wrapper = JS_NewObjectClass (ctx, module->connection_class);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  box = g_slice_new (GumQuickDBusConn);
  box->module = module;
  box->conn = g_steal_pointer (&bd->conn);
  box->wrapper = wrapper;
  JS_SetOpaque (wrapper, box);
  if (module->connections != NULL)
    g_hash_table_insert (module->connections, box->conn, box);
  return wrapper;
}

/* ---- DBus.session / DBus.system ---- */

static JSValue
gum_dbus_get_bus (JSContext * ctx,
                  GumQuickArgs * args,
                  GumQuickCore * core,
                  GBusType bus_type)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  JSValue promise;

  if (!_gum_quick_args_parse (args, "|v", &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;
  if (parent->flushing)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "script is unloading");
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  gum_quick_promise_set_user_data (p, parent, NULL);
  GUM_DBUS_WITH_JS_MAIN_CONTEXT (core,
      g_bus_get (bus_type, gum_quick_promise_get_cancellable (p),
          (GAsyncReadyCallback) gum_quick_dbus_get_finish, p));
  return promise;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_session)
{
  return gum_dbus_get_bus (ctx, args, core, G_BUS_TYPE_SESSION);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_system)
{
  return gum_dbus_get_bus (ctx, args, core, G_BUS_TYPE_SYSTEM);
}

static void
gum_quick_dbus_get_finish (GObject * source,
                           GAsyncResult * result,
                           GumQuickPromise * p)
{
  GumQuickDBus * module = gum_quick_promise_get_user_data (p);
  GError * error = NULL;
  GDBusConnection * conn;
  GumQuickDBusGetBuild bd;

  (void) source;
  conn = g_bus_get_finish (result, &error);
  if (conn == NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  /* Never let a bus daemon restart kill the embedding host process. */
  g_dbus_connection_set_exit_on_close (conn, FALSE);

  bd.module = module;
  bd.conn = conn;
  _gum_quick_promise_complete_in_scope (p, gum_quick_dbus_get_build, &bd);
  g_clear_object (&bd.conn);
  gum_quick_promise_unref (p);
}

/* ---- DBusConnection ---- */

GUMJS_DEFINE_CONSTRUCTOR (gumjs_dbus_connection_construct)
{
  return _gum_quick_throw_literal (ctx, "use DBus.session() or DBus.system()");
}

GUMJS_DEFINE_GETTER (gumjs_dbus_connection_get_unique_name)
{
  GDBusConnection * conn;
  const gchar * unique_name;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;

  unique_name = g_dbus_connection_get_unique_name (conn);
  return (unique_name != NULL) ? JS_NewString (ctx, unique_name) : JS_NULL;
}

GUMJS_DEFINE_GETTER (gumjs_dbus_connection_get_is_closed)
{
  GDBusConnection * conn;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_dbus_connection_is_closed (conn));
}
