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

typedef struct _GumQuickDBusConn GumQuickDBusConn;
typedef struct _GumQuickDBusSignalSub GumQuickDBusSignalSub;
typedef struct _GumQuickDBusOwnedName GumQuickDBusOwnedName;
typedef struct _GumQuickDBusWatchedName GumQuickDBusWatchedName;
typedef struct _GumQuickDBusExport GumQuickDBusExport;
typedef struct _GumQuickDBusAsyncInv GumQuickDBusAsyncInv;

struct _GumQuickDBusConn
{
  GumQuickDBus * module;
  GDBusConnection * conn;
  JSValue wrapper; /* borrowed weak JSValue; removed from module->connections on finalize */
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
  JSValue resolve_fn;
  JSValue reject_fn;
  JSValue on_lost;
  gboolean settled;
};

struct _GumQuickDBusWatchedName
{
  gint ref_count;
  gint active;
  GumQuickDBus * module;
  GDBusConnection * conn;
  guint watch_id;
  JSValue on_appeared;
  JSValue on_vanished;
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

GUMJS_DECLARE_FUNCTION (gumjs_dbus_session)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_system)
static void gum_quick_dbus_get_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * promise);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_dbus_connection_construct)
GUMJS_DECLARE_FINALIZER (gumjs_dbus_connection_finalize)
GUMJS_DECLARE_GETTER (gumjs_dbus_connection_get_unique_name)
GUMJS_DECLARE_GETTER (gumjs_dbus_connection_get_is_closed)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_call)
static void gum_quick_dbus_call_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * promise);
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unsubscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_own_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unown_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_watch_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unwatch_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_export_object)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unexport_object)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_emit_signal)

static const JSCFunctionListEntry gumjs_dbus_entries[] =
{
  JS_CFUNC_DEF ("session", 0, gumjs_dbus_session),
  JS_CFUNC_DEF ("system", 0, gumjs_dbus_system),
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
  JS_CFUNC_DEF ("call", 4, gumjs_dbus_connection_call),
  JS_CFUNC_DEF ("subscribeSignal", 5, gumjs_dbus_connection_subscribe_signal),
  JS_CFUNC_DEF ("unsubscribeSignal", 1,
      gumjs_dbus_connection_unsubscribe_signal),
  JS_CFUNC_DEF ("ownName", 1, gumjs_dbus_connection_own_name),
  JS_CFUNC_DEF ("unownName", 1, gumjs_dbus_connection_unown_name),
  JS_CFUNC_DEF ("watchName", 2, gumjs_dbus_connection_watch_name),
  JS_CFUNC_DEF ("unwatchName", 1, gumjs_dbus_connection_unwatch_name),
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
    if (!o->settled && !module->flushing && module->core->ctx != NULL &&
        !JS_IsUndefined (o->reject_fn))
    {
      GumQuickCore * core = module->core;
      JSContext * ctx = core->ctx;
      JSValue err = _gum_quick_error_new (ctx,
          "D-Bus name ownership cancelled", core);
      o->settled = TRUE;
      if (core->current_scope != NULL)
        _gum_quick_scope_call_void (core->current_scope, o->reject_fn,
            JS_UNDEFINED, 1, &err);
      JS_FreeValue (ctx, err);
    }
    if (!JS_IsUndefined (o->resolve_fn))
    {
      JS_FreeValue (module->core->ctx, o->resolve_fn);
      o->resolve_fn = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (o->reject_fn))
    {
      JS_FreeValue (module->core->ctx, o->reject_fn);
      o->reject_fn = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (o->on_lost))
    {
      JS_FreeValue (module->core->ctx, o->on_lost);
      o->on_lost = JS_UNDEFINED;
    }
  }
  dbus_owned_name_unref (o);
}

static GumQuickDBusWatchedName *
dbus_watched_name_ref (GumQuickDBusWatchedName * w)
{
  g_atomic_int_inc (&w->ref_count);
  return w;
}

static void
dbus_watched_name_unref (GumQuickDBusWatchedName * w)
{
  if (!g_atomic_int_dec_and_test (&w->ref_count))
    return;
  g_clear_object (&w->conn);
  g_free (w);
}

static void
dbus_watched_name_detach (GumQuickDBusWatchedName * w)
{
  if (g_atomic_int_compare_and_exchange (&w->active, TRUE, FALSE))
  {
    GumQuickDBus * module = w->module;
    w->module = NULL;
    if (w->watch_id != 0)
    {
      guint id = w->watch_id;
      w->watch_id = 0;
      g_bus_unwatch_name (id);
    }
    if (!JS_IsUndefined (w->on_appeared))
    {
      JS_FreeValue (module->core->ctx, w->on_appeared);
      w->on_appeared = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (w->on_vanished))
    {
      JS_FreeValue (module->core->ctx, w->on_vanished);
      w->on_vanished = JS_UNDEFINED;
    }
  }
  dbus_watched_name_unref (w);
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
  self->connections = g_hash_table_new (g_direct_hash, g_direct_equal);
  self->exports = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_export_detach);
  self->subscriptions = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_signal_sub_detach);
  self->owned_names = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_owned_name_detach);
  self->watched_names = g_hash_table_new_full (g_direct_hash, g_direct_equal,
      NULL, (GDestroyNotify) dbus_watched_name_detach);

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
  if (self->watched_names != NULL)
    g_hash_table_remove_all (self->watched_names);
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
          g_hash_table_size (self->watched_names) > 0);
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
                         GDBusConnection ** out_conn)
{
  GumQuickDBusConn * box = NULL;

  if (!_gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->connection_class, core,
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

/* ---- DBus.session / DBus.system ---- */

static JSValue
gum_dbus_get_bus (JSContext * ctx,
                  GumQuickArgs * args,
                  GumQuickCore * core,
                  GBusType bus_type)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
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
  g_bus_get (bus_type, gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_dbus_get_finish, p);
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
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GError * error = NULL;
  GDBusConnection * conn;
  GumQuickScope scope;

  (void) source;
  conn = g_bus_get_finish (result, &error);

  if (conn != NULL && (module->flushing || ctx == NULL))
  {
    g_object_unref (conn);
    conn = NULL;
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "script is unloading");
  }

  if (conn == NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);

  {
    /* g_bus_get() returns a process-wide singleton; reuse existing wrapper if already tracked. */
    GumQuickDBusConn * existing = (module->connections != NULL)
        ? g_hash_table_lookup (module->connections, conn) : NULL;
    JSValue wrapper;

    if (existing != NULL)
    {
      g_object_unref (conn);
      wrapper = JS_DupValue (ctx, existing->wrapper);
    }
    else
    {
      GumQuickDBusConn * box;

      wrapper = JS_NewObjectClass (ctx, module->connection_class);
      if (JS_IsException (wrapper))
      {
        JSValue exc = JS_GetException (ctx);
        g_object_unref (conn);
        _gum_quick_scope_leave (&scope);
        gum_quick_promise_reject_js (p, exc);
        gum_quick_promise_unref (p);
        return;
      }

      box = g_slice_new (GumQuickDBusConn);
      box->module = module;
      box->conn = conn;
      box->wrapper = wrapper;
      JS_SetOpaque (wrapper, box);
      if (module->connections != NULL)
        g_hash_table_insert (module->connections, conn, box);
    }

    _gum_quick_scope_leave (&scope);
    gum_quick_promise_resolve_js (p, wrapper);
    gum_quick_promise_unref (p);
  }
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

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;

  unique_name = g_dbus_connection_get_unique_name (conn);
  return (unique_name != NULL) ? JS_NewString (ctx, unique_name) : JS_NULL;
}

GUMJS_DEFINE_GETTER (gumjs_dbus_connection_get_is_closed)
{
  GDBusConnection * conn;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_dbus_connection_is_closed (conn));
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_connection_call)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * bus_name, * object_path, * interface_name, * method_name;
  const gchar * sig = NULL;
  JSValue args_val = JS_NULL;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gboolean no_auto_start = FALSE;
  gboolean allow_interactive = FALSE;
  GDBusCallFlags call_flags = G_DBUS_CALL_FLAGS_NONE;
  GError * error = NULL;
  GVariant * params;
  GumQuickPromise * p;
  JSValue promise;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?sss|s?vv", &bus_name, &object_path,
      &interface_name, &method_name, &sig, &args_val, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;
  if (parent->flushing)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "script is unloading");
  }

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
      &cancel);
  if (!_gum_quick_opt_bool (ctx, plain_opts, "noAutoStart", &no_auto_start) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "allowInteractiveAuthorization",
          &allow_interactive))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  if (no_auto_start)
    call_flags |= G_DBUS_CALL_FLAGS_NO_AUTO_START;
  if (allow_interactive)
    call_flags |= G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION;

  /* Validate D-Bus identifiers before GDBus calls to prevent g_return_if_fail hangs. */
  if (bus_name != NULL && !g_dbus_is_name (bus_name))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid D-Bus bus name '%s'", bus_name);
  }
  if (!g_variant_is_object_path (object_path))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", object_path);
  }
  if (!g_dbus_is_interface_name (interface_name))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid D-Bus interface name '%s'", interface_name);
  }
  if (!g_dbus_is_member_name (method_name))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid D-Bus method name '%s'", method_name);
  }

  params = build_dbus_tuple (ctx, sig, args_val, core, &error);
  if (error != NULL)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_error (ctx, &error);
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_clear_pointer (&params, g_variant_unref);
    return JS_EXCEPTION;
  }

  g_dbus_connection_call (conn,
      bus_name, object_path, interface_name, method_name, params, NULL,
      call_flags, -1, gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_dbus_call_finish, p);
  g_clear_pointer (&params, g_variant_unref);

  return promise;
}

static void
gum_quick_dbus_call_finish (GObject * source,
                            GAsyncResult * result,
                            GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GError * error = NULL;
  GVariant * ret;
  GumQuickScope scope;
  JSValue val;

  ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result,
      &error);
  if (ret == NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  if (ctx == NULL)
  {
    g_variant_unref (ret);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  val = unpack_dbus_tuple (ctx, ret);
  g_variant_unref (ret);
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

  (void) conn;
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
      JSValue meta = JS_NewObject (ctx);
      if (JS_IsException (meta))
      {
        JS_FreeValue (ctx, val);
        _gum_quick_scope_catch_and_emit (&scope);
      }
      else
      {
        JSValue argv[2] = { val, meta };

        JS_DefinePropertyValueStr (ctx, meta, "sender",
            sender != NULL ? JS_NewString (ctx, sender) : JS_NULL,
            JS_PROP_C_W_E);
        JS_DefinePropertyValueStr (ctx, meta, "path",
            path != NULL ? JS_NewString (ctx, path) : JS_NULL,
            JS_PROP_C_W_E);
        JS_DefinePropertyValueStr (ctx, meta, "iface",
            iface != NULL ? JS_NewString (ctx, iface) : JS_NULL,
            JS_PROP_C_W_E);
        JS_DefinePropertyValueStr (ctx, meta, "member",
            member != NULL ? JS_NewString (ctx, member) : JS_NULL,
            JS_PROP_C_W_E);

        _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 2, argv);
        JS_FreeValue (ctx, meta);
        JS_FreeValue (ctx, val);
      }
    }
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_signal_sub_unref (s);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * sender, * iface, * member, * path;
  JSValue callback;
  JSValue opts_val = JS_NULL;
  gchar * arg0 = NULL;
  GDBusSignalFlags sig_flags = G_DBUS_SIGNAL_FLAGS_NONE;
  GumQuickDBusSignalSub * sub;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?s?s?s?F|O?", &sender, &iface, &member,
      &path, &callback, &opts_val))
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

  if (!JS_IsNull (opts_val) && !JS_IsUndefined (opts_val))
  {
    gboolean match_ns = FALSE, match_path = FALSE;

    if (!_gum_quick_opt_string (ctx, opts_val, "arg0", &arg0) ||
        !_gum_quick_opt_bool (ctx, opts_val, "matchArg0Namespace", &match_ns) ||
        !_gum_quick_opt_bool (ctx, opts_val, "matchArg0Path", &match_path))
    {
      g_free (arg0);
      return JS_EXCEPTION;
    }

    if (match_ns && match_path)
    {
      g_free (arg0);
      return _gum_quick_throw_literal (ctx,
          "matchArg0Namespace and matchArg0Path are mutually exclusive");
    }
    if ((match_ns || match_path) && arg0 == NULL)
    {
      g_free (arg0);
      return _gum_quick_throw_literal (ctx,
          "matchArg0Namespace/matchArg0Path require options.arg0");
    }
    if (match_ns)
      sig_flags |= G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE;
    if (match_path)
      sig_flags |= G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_PATH;
  }

  sub = g_new0 (GumQuickDBusSignalSub, 1);
  sub->ref_count = 1;
  sub->active = TRUE;
  sub->module = parent;
  sub->conn = g_object_ref (conn);
  sub->callback = JS_DupValue (ctx, callback);

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  sub->sub_id = g_dbus_connection_signal_subscribe (sub->conn, sender, iface,
      member, path, arg0, sig_flags, on_dbus_signal,
      dbus_signal_sub_ref (sub), (GDestroyNotify) dbus_signal_sub_unref);
  g_main_context_pop_thread_default (js_ctx);
  g_free (arg0);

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
  GDBusConnection * conn;
  guint sub_id;
  GumQuickDBusSignalSub * s;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &sub_id))
    return JS_EXCEPTION;

  s = g_hash_table_lookup (parent->subscriptions, GUINT_TO_POINTER (sub_id));
  if (s != NULL && s->conn == conn)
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
    JSValue resolve_fn = o->resolve_fn;
    JSValue reject_fn = o->reject_fn;
    JSValue id_val;

    o->settled = TRUE;
    o->resolve_fn = JS_UNDEFINED;
    o->reject_fn = JS_UNDEFINED;
    id_val = JS_NewUint32 (ctx, o->name_id);
    _gum_quick_scope_call_void (&scope, resolve_fn, JS_UNDEFINED, 1, &id_val);
    JS_FreeValue (ctx, id_val);
    JS_FreeValue (ctx, resolve_fn);
    JS_FreeValue (ctx, reject_fn);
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
    JSValue lost_cb = JS_UNDEFINED;

    if (!o->settled)
    {
      gboolean closed = (conn == NULL || g_dbus_connection_is_closed (conn));
      GError * err = g_error_new (G_IO_ERROR,
          closed ? G_IO_ERROR_CONNECTION_CLOSED : G_IO_ERROR_ADDRESS_IN_USE,
          "Lost or failed to acquire D-Bus name '%s'", name);
      JSValue resolve_fn = o->resolve_fn;
      JSValue reject_fn = o->reject_fn;
      JSValue err_val;

      o->settled = TRUE;
      o->resolve_fn = JS_UNDEFINED;
      o->reject_fn = JS_UNDEFINED;
      err_val = _gum_quick_error_new_take_error (ctx, &err, core);
      _gum_quick_scope_call_void (&scope, reject_fn, JS_UNDEFINED, 1, &err_val);
      JS_FreeValue (ctx, err_val);
      JS_FreeValue (ctx, resolve_fn);
      JS_FreeValue (ctx, reject_fn);
    }
    else if (!JS_IsUndefined (o->on_lost))
    {
      lost_cb = o->on_lost;
      o->on_lost = JS_UNDEFINED;
    }

    /* Release entry before invoking onLost so callers may safely re-own the name. */
    if (parent->owned_names != NULL &&
        g_hash_table_lookup (parent->owned_names, GUINT_TO_POINTER (name_id)) == o)
    {
      g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (name_id));
    }

    if (JS_IsFunction (ctx, lost_cb))
    {
      JSValue name_val = JS_NewString (ctx, name != NULL ? name : "");
      if (JS_IsException (name_val))
      {
        _gum_quick_scope_catch_and_emit (&scope);
      }
      else
      {
        _gum_quick_scope_call_void (&scope, lost_cb, JS_UNDEFINED, 1,
            &name_val);
        JS_FreeValue (ctx, name_val);
      }
    }
    JS_FreeValue (ctx, lost_cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_owned_name_unref (o);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_connection_own_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * name;
  JSValue options_val = JS_UNDEFINED;
  gboolean allow_replacement = FALSE;
  gboolean replace = FALSE;
  gboolean do_not_queue = FALSE;
  GBusNameOwnerFlags owner_flags = G_BUS_NAME_OWNER_FLAGS_NONE;
  JSValue on_lost = JS_UNDEFINED;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue promise;
  GumQuickDBusOwnedName * o;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|v", &name, &options_val))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  if (!JS_IsUndefined (options_val) && !JS_IsNull (options_val))
  {
    if (!JS_IsObject (options_val) || JS_IsFunction (ctx, options_val))
      return JS_ThrowTypeError (ctx, "options must be an object");
    if (!_gum_quick_opt_bool (ctx, options_val, "allowReplacement",
            &allow_replacement) ||
        !_gum_quick_opt_bool (ctx, options_val, "replace", &replace) ||
        !_gum_quick_opt_bool (ctx, options_val, "doNotQueue", &do_not_queue) ||
        !_gum_quick_opt_func (ctx, options_val, "onLost", &on_lost))
      return JS_EXCEPTION;
  }

  if (!g_dbus_is_name (name) || g_dbus_is_unique_name (name))
  {
    JS_FreeValue (ctx, on_lost);
    return _gum_quick_throw (ctx, "invalid D-Bus well-known bus name '%s'", name);
  }

  if (allow_replacement)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT;
  if (replace)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_REPLACE;
  if (do_not_queue)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE;

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
  {
    JS_FreeValue (ctx, on_lost);
    return JS_EXCEPTION;
  }

  o = g_new0 (GumQuickDBusOwnedName, 1);
  o->ref_count = 1;
  o->active = TRUE;
  o->module = parent;
  o->conn = g_object_ref (conn);
  o->resolve_fn = funcs[0];
  o->reject_fn = funcs[1];
  o->on_lost = on_lost;

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  o->name_id = g_bus_own_name_on_connection (o->conn, name, owner_flags,
      on_dbus_name_acquired, on_dbus_name_lost, dbus_owned_name_ref (o),
      (GDestroyNotify) dbus_owned_name_unref);
  g_main_context_pop_thread_default (js_ctx);

  if (o->name_id == 0)
  {
    dbus_owned_name_detach (o);
    dbus_owned_name_unref (o);
    JS_FreeValue (ctx, promise);
    return _gum_quick_throw (ctx, "failed to own D-Bus name '%s'", name);
  }

  g_hash_table_insert (parent->owned_names, GUINT_TO_POINTER (o->name_id), o);
  return promise;
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unown_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  guint name_id;
  GumQuickDBusOwnedName * o;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &name_id))
    return JS_EXCEPTION;

  o = g_hash_table_lookup (parent->owned_names, GUINT_TO_POINTER (name_id));
  if (o != NULL && o->conn == conn)
  {
    g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (name_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}

/* ---- Bus name watching ---- */

static void
on_dbus_name_appeared (GDBusConnection * conn,
                       const gchar * name,
                       const gchar * name_owner,
                       gpointer user_data)
{
  GumQuickDBusWatchedName * w = dbus_watched_name_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!g_atomic_int_get (&w->active) || (parent = w->module) == NULL ||
      parent->flushing)
  {
    dbus_watched_name_unref (w);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (g_atomic_int_get (&w->active) && w->module != NULL && !parent->flushing &&
      JS_IsFunction (core->ctx, w->on_appeared))
  {
    JSContext * ctx = core->ctx;
    JSValue cb = JS_DupValue (ctx, w->on_appeared);
    JSValue argv[2];

    argv[0] = JS_NewString (ctx, name != NULL ? name : "");
    argv[1] = (name_owner != NULL) ? JS_NewString (ctx, name_owner) : JS_NULL;
    if (JS_IsException (argv[0]) || JS_IsException (argv[1]))
    {
      if (!JS_IsException (argv[0]))
        JS_FreeValue (ctx, argv[0]);
      if (!JS_IsException (argv[1]))
        JS_FreeValue (ctx, argv[1]);
      _gum_quick_scope_catch_and_emit (&scope);
    }
    else
    {
      _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 2, argv);
      JS_FreeValue (ctx, argv[1]);
      JS_FreeValue (ctx, argv[0]);
    }
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_watched_name_unref (w);
}

static void
on_dbus_name_vanished (GDBusConnection * conn,
                       const gchar * name,
                       gpointer user_data)
{
  GumQuickDBusWatchedName * w = dbus_watched_name_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!g_atomic_int_get (&w->active) || (parent = w->module) == NULL ||
      parent->flushing)
  {
    dbus_watched_name_unref (w);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (g_atomic_int_get (&w->active) && w->module != NULL && !parent->flushing &&
      JS_IsFunction (core->ctx, w->on_vanished))
  {
    JSContext * ctx = core->ctx;
    JSValue cb = JS_DupValue (ctx, w->on_vanished);
    JSValue arg = JS_NewString (ctx, name != NULL ? name : "");
    if (JS_IsException (arg))
    {
      _gum_quick_scope_catch_and_emit (&scope);
    }
    else
    {
      _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 1, &arg);
      JS_FreeValue (ctx, arg);
    }
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  dbus_watched_name_unref (w);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_watch_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * name;
  JSValue opts_val;
  JSValue on_appeared = JS_UNDEFINED;
  JSValue on_vanished = JS_UNDEFINED;
  gboolean auto_start = FALSE;
  GBusNameWatcherFlags watch_flags = G_BUS_NAME_WATCHER_FLAGS_NONE;
  GumQuickDBusWatchedName * w;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "sO", &name, &opts_val))
    return JS_EXCEPTION;
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  if (!g_dbus_is_name (name) || g_dbus_is_unique_name (name))
    return _gum_quick_throw (ctx, "invalid D-Bus well-known bus name '%s'", name);

  if (!_gum_quick_opt_func (ctx, opts_val, "onAppeared", &on_appeared) ||
      !_gum_quick_opt_func (ctx, opts_val, "onVanished", &on_vanished) ||
      !_gum_quick_opt_bool (ctx, opts_val, "autoStart", &auto_start))
  {
    JS_FreeValue (ctx, on_appeared);
    JS_FreeValue (ctx, on_vanished);
    return JS_EXCEPTION;
  }

  if (!JS_IsFunction (ctx, on_appeared) && !JS_IsFunction (ctx, on_vanished))
  {
    JS_FreeValue (ctx, on_appeared);
    JS_FreeValue (ctx, on_vanished);
    return JS_ThrowTypeError (ctx,
        "watchName requires at least one of onAppeared or onVanished");
  }

  if (auto_start)
    watch_flags |= G_BUS_NAME_WATCHER_FLAGS_AUTO_START;

  w = g_new0 (GumQuickDBusWatchedName, 1);
  w->ref_count = 1;
  w->active = TRUE;
  w->module = parent;
  w->conn = g_object_ref (conn);
  w->on_appeared = on_appeared;
  w->on_vanished = on_vanished;

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  w->watch_id = g_bus_watch_name_on_connection (w->conn, name, watch_flags,
      on_dbus_name_appeared, on_dbus_name_vanished, dbus_watched_name_ref (w),
      (GDestroyNotify) dbus_watched_name_unref);
  g_main_context_pop_thread_default (js_ctx);

  if (w->watch_id == 0)
  {
    dbus_watched_name_detach (w);
    dbus_watched_name_unref (w);
    return _gum_quick_throw (ctx, "failed to watch D-Bus name '%s'", name);
  }

  g_hash_table_insert (parent->watched_names, GUINT_TO_POINTER (w->watch_id), w);
  return JS_NewUint32 (ctx, w->watch_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unwatch_name)
{
  GumQuickDBus * parent = gumjs_get_parent_module (core);
  GDBusConnection * conn;
  guint watch_id;
  GumQuickDBusWatchedName * w;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &watch_id))
    return JS_EXCEPTION;

  w = g_hash_table_lookup (parent->watched_names, GUINT_TO_POINTER (watch_id));
  if (w != NULL && w->conn == conn)
  {
    g_hash_table_remove (parent->watched_names, GUINT_TO_POINTER (watch_id));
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

  if (!_gum_quick_variant_is_dbus_compatible (ret, TRUE))
  {
    g_variant_unref (ret);
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Marshal",
        "D-Bus reply contains a GVariant type unsupported by the D-Bus wire protocol");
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

static void
dbus_extract_js_error (JSContext * ctx,
                       JSValueConst val,
                       const gchar * fallback_msg,
                       gchar ** out_name,
                       gchar ** out_msg)
{
  gchar * err_name = NULL;
  gchar * err_msg = NULL;

  if (JS_IsObject (val))
  {
    JSValue dn = JS_GetPropertyStr (ctx, val, "dbusName");
    if (JS_IsException (dn))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    else
    {
      if (JS_IsString (dn))
      {
        size_t nlen = 0;
        const char * ns = JS_ToCStringLen (ctx, &nlen, dn);
        if (ns != NULL)
        {
          if (nlen > 0 && memchr (ns, '\0', nlen) == NULL &&
              g_dbus_is_interface_name (ns))
            err_name = g_strdup (ns);
          JS_FreeCString (ctx, ns);
        }
        else if (JS_HasException (ctx))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
      }
      JS_FreeValue (ctx, dn);
    }

    if (JS_IsError (ctx, val))
    {
      JSValue mv = JS_GetPropertyStr (ctx, val, "message");
      if (JS_IsException (mv))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        if (JS_IsString (mv))
        {
          size_t mlen = 0;
          const char * ms = JS_ToCStringLen (ctx, &mlen, mv);
          if (ms != NULL)
          {
            if (mlen > 0)
              err_msg = dbus_sanitize_utf8_message (ms, mlen, fallback_msg);
            JS_FreeCString (ctx, ms);
          }
          else if (JS_HasException (ctx))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
        }
        JS_FreeValue (ctx, mv);
      }
    }
  }

  *out_name = (err_name != NULL) ? err_name : g_strdup ("org.gumqjs.Error.Failed");
  *out_msg = (err_msg != NULL) ? err_msg
                               : dbus_js_value_to_utf8_message (ctx, val,
                                     fallback_msg);
}

#define GUM_QUICK_DBUS_MAX_CUSTOM_ERRORS 4096

static GQuark
gum_quick_dbus_custom_error_quark (void)
{
  return g_quark_from_static_string ("gum-quick-dbus-custom-error-quark");
}

static gboolean
gum_quick_dbus_ensure_custom_error (const gchar * err_name,
                                    gint * out_code)
{
  static GMutex lock;
  static GHashTable * name_to_code = NULL;
  static gint next_code = 1;
  gpointer found;
  gint code = 0;

  g_mutex_lock (&lock);
  if (name_to_code == NULL)
    name_to_code = g_hash_table_new (g_str_hash, g_str_equal);

  found = g_hash_table_lookup (name_to_code, err_name);
  if (found != NULL)
  {
    code = GPOINTER_TO_INT (found);
  }
  else if (g_hash_table_size (name_to_code) < GUM_QUICK_DBUS_MAX_CUSTOM_ERRORS)
  {
    const gchar * interned = g_intern_string (err_name);
    code = next_code++;
    if (g_dbus_error_register_error (gum_quick_dbus_custom_error_quark (),
        code, interned))
    {
      g_hash_table_insert (name_to_code, (gpointer) interned,
          GINT_TO_POINTER (code));
    }
    else
    {
      code = 0;
    }
  }
  g_mutex_unlock (&lock);

  if (code == 0)
    return FALSE;
  *out_code = code;
  return TRUE;
}

static void
dbus_set_property_gerror (GError ** error,
                          const gchar * err_name,
                          const gchar * err_msg)
{
  GError * tmp = g_dbus_error_new_for_dbus_error (err_name, err_msg);

  /* Registered D-Bus error names map to a non-G_IO_ERROR_DBUS_ERROR domain,
   * where GDBus sends error->message verbatim without stripping the prefix. */
  if (tmp->domain != G_IO_ERROR || tmp->code != G_IO_ERROR_DBUS_ERROR)
  {
    g_dbus_error_strip_remote_error (tmp);
    g_propagate_error (error, tmp);
    return;
  }

  g_error_free (tmp);

  /* Register custom D-Bus error name with GDBus so property vtable GErrors
   * serialize with the exact custom name on the wire instead of UnmappedGError. */
  {
    gint custom_code = 0;
    if (gum_quick_dbus_ensure_custom_error (err_name, &custom_code))
    {
      g_set_error_literal (error, gum_quick_dbus_custom_error_quark (),
          custom_code, err_msg);
      return;
    }
  }

  g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, err_msg);
}

static void
dbus_take_js_exception (JSContext * ctx,
                        const gchar * fallback_msg,
                        gchar ** out_name,
                        gchar ** out_msg)
{
  JSValue exc = JS_GetException (ctx);
  dbus_extract_js_error (ctx, exc, fallback_msg, out_name, out_msg);
  JS_FreeValue (ctx, exc);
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
      gchar * err_name = NULL, * msg = NULL;
      dbus_extract_js_error (ctx, arg, "Rejected", &err_name, &msg);
      g_dbus_method_invocation_return_dbus_error (ai->invocation,
          err_name, msg);
      g_free (err_name);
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
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error", &err_name, &msg);
    g_dbus_method_invocation_return_dbus_error (inv, err_name, msg);
    g_free (err_name);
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
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Property getter threw", &err_name, &msg);
    dbus_set_property_gerror (error, err_name, msg);
    g_free (err_name);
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
    else if (res != NULL && !_gum_quick_variant_is_dbus_compatible (res, FALSE))
    {
      g_clear_pointer (&res, g_variant_unref);
      g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
          "D-Bus property contains a GVariant type unsupported by the D-Bus wire protocol");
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
        gchar * err_name = NULL, * msg = NULL;
        dbus_take_js_exception (ctx, "Property setter threw", &err_name, &msg);
        dbus_set_property_gerror (error, err_name, msg);
        g_free (err_name);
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
  GDBusConnection * conn;
  const gchar * path, * xml;
  JSValue handlers;
  GError * error = NULL;
  GDBusNodeInfo * node;
  GumQuickDBusExport * ex;
  GMainContext * js_ctx;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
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
  ex->conn = g_object_ref (conn);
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
  GDBusConnection * conn;
  guint export_id;
  GumQuickDBusExport * ex;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &export_id))
    return JS_EXCEPTION;

  ex = g_hash_table_lookup (parent->exports, GUINT_TO_POINTER (export_id));
  if (ex != NULL && ex->conn == conn)
  {
    g_hash_table_remove (parent->exports, GUINT_TO_POINTER (export_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_emit_signal)
{
  GDBusConnection * conn;
  const gchar * dest, * path, * iface, * name;
  const gchar * sig = NULL;
  JSValue args_val = JS_UNDEFINED;
  GError * error = NULL;
  GVariant * params;
  gboolean ok;

  if (!gum_dbus_connection_get (ctx, this_val, core, &conn))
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

  ok = g_dbus_connection_emit_signal (conn, dest,
      path, iface, name, params, &error);
  g_clear_pointer (&params, g_variant_unref);
  if (!ok)
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}
