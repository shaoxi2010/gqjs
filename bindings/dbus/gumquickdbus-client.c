/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickdbus-priv.h"

typedef struct _GumQuickDBusSignalSub GumQuickDBusSignalSub;
typedef struct _GumQuickDBusOwnedName GumQuickDBusOwnedName;
typedef struct _GumQuickDBusWatchedName GumQuickDBusWatchedName;

struct _GumQuickDBusSignalSub
{
  GumQuickDBusSlot base;
  guint sub_id;
  JSValue callback;
};

struct _GumQuickDBusOwnedName
{
  GumQuickDBusSlot base;
  guint name_id;
  GumQuickPromise * promise; /* non-NULL only while acquiring */
  GSource * cancel_source;   /* GCancellableSource attached to core->js_context */
  JSValue on_lost;
};

struct _GumQuickDBusWatchedName
{
  GumQuickDBusSlot base;
  guint watch_id;
  JSValue on_appeared;
  JSValue on_vanished;
};

GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_call)
static void gum_quick_dbus_call_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * promise);
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unsubscribe_signal)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_own_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unown_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_watch_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unwatch_name)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_emit_signal)

static const JSCFunctionListEntry gumjs_dbus_client_entries[] =
{
  JS_CFUNC_DEF ("call", 4, gumjs_dbus_connection_call),
  JS_CFUNC_DEF ("subscribeSignal", 5, gumjs_dbus_connection_subscribe_signal),
  JS_CFUNC_DEF ("unsubscribeSignal", 1,
      gumjs_dbus_connection_unsubscribe_signal),
  JS_CFUNC_DEF ("ownName", 1, gumjs_dbus_connection_own_name),
  JS_CFUNC_DEF ("unownName", 1, gumjs_dbus_connection_unown_name),
  JS_CFUNC_DEF ("watchName", 2, gumjs_dbus_connection_watch_name),
  JS_CFUNC_DEF ("unwatchName", 1, gumjs_dbus_connection_unwatch_name),
  JS_CFUNC_DEF ("emitSignal", 6, gumjs_dbus_connection_emit_signal),
};

void
_gum_quick_dbus_client_register (JSContext * ctx,
                                 JSValueConst proto)
{
  JS_SetPropertyFunctionList (ctx, proto, gumjs_dbus_client_entries,
      G_N_ELEMENTS (gumjs_dbus_client_entries));
}

/* ---- Slot detach/free callbacks ---- */

static void
dbus_signal_sub_detach_impl (GumQuickDBusSlot * slot,
                             GumQuickDBus * module)
{
  GumQuickDBusSignalSub * s = (GumQuickDBusSignalSub *) slot;
  if (s->sub_id != 0 && slot->conn != NULL)
  {
    guint id = s->sub_id;
    s->sub_id = 0;
    g_dbus_connection_signal_unsubscribe (slot->conn, id);
  }
  if (!JS_IsUndefined (s->callback))
  {
    JS_FreeValue (module->core->ctx, s->callback);
    s->callback = JS_UNDEFINED;
  }
}

static void
dbus_owned_name_clear_cancel_watch (GumQuickDBusOwnedName * o)
{
  if (o->cancel_source != NULL)
  {
    GSource * src = g_steal_pointer (&o->cancel_source);
    g_source_destroy (src);
    g_source_unref (src);
  }
}

static void
dbus_owned_name_detach_impl (GumQuickDBusSlot * slot,
                             GumQuickDBus * module)
{
  GumQuickDBusOwnedName * o = (GumQuickDBusOwnedName *) slot;
  GumQuickPromise * p;

  if (o->name_id != 0)
  {
    guint id = o->name_id;
    o->name_id = 0;
    g_bus_unown_name (id);
  }

  dbus_owned_name_clear_cancel_watch (o);

  p = g_steal_pointer (&o->promise);
  if (p != NULL)
  {
    GError * err = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
        module->flushing ? "script is unloading"
                         : "D-Bus name ownership cancelled");
    _gum_quick_promise_reject_take_error (p, &err);
    gum_quick_promise_unref (p);
  }

  if (!JS_IsUndefined (o->on_lost))
  {
    JS_FreeValue (module->core->ctx, o->on_lost);
    o->on_lost = JS_UNDEFINED;
  }
}

static void
dbus_owned_name_free_impl (GumQuickDBusSlot * slot)
{
  GumQuickDBusOwnedName * o = (GumQuickDBusOwnedName *) slot;
  dbus_owned_name_clear_cancel_watch (o);
  g_clear_pointer (&o->promise, gum_quick_promise_unref);
}

static void
dbus_watched_name_detach_impl (GumQuickDBusSlot * slot,
                               GumQuickDBus * module)
{
  GumQuickDBusWatchedName * w = (GumQuickDBusWatchedName *) slot;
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

/* ---- Method calls ---- */

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_connection_call)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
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

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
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

  params = _gum_quick_dbus_build_tuple (ctx, sig, args_val, core, &error);
  if (error != NULL)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_error (ctx, &error);
  }

  {
    /* When caller governs cancellation via { timeout } or { signal }, lift
     * GDBus's 25-second default timeout so long JS timeouts are honored. */
    gint timeout_msec = (cancel.user_cancellable != NULL) ? G_MAXINT : -1;

    p = _gum_quick_promise_new (core, NULL, &cancel,
        GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
    if (p == NULL)
    {
      g_clear_pointer (&params, g_variant_unref);
      return JS_EXCEPTION;
    }

    GUM_DBUS_WITH_JS_MAIN_CONTEXT (core,
        g_dbus_connection_call (conn,
            bus_name, object_path, interface_name, method_name, params, NULL,
            call_flags, timeout_msec, gum_quick_promise_get_cancellable (p),
            (GAsyncReadyCallback) gum_quick_dbus_call_finish, p));
    g_clear_pointer (&params, g_variant_unref);
  }

  return promise;
}

static JSValue
gum_quick_dbus_call_build (JSContext * ctx,
                           GumQuickCore * core,
                           gpointer build_data)
{
  (void) core;
  return _gum_quick_dbus_unpack_tuple (ctx, (GVariant *) build_data);
}

static void
gum_quick_dbus_call_finish (GObject * source,
                            GAsyncResult * result,
                            GumQuickPromise * p)
{
  GError * error = NULL;
  GVariant * ret;

  ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result,
      &error);
  if (ret == NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_dbus_call_build, ret);
  g_variant_unref (ret);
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
  GumQuickDBusSignalSub * s = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&s->base, &parent))
  {
    _gum_quick_dbus_slot_unref (s);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (_gum_quick_dbus_slot_is_live (&s->base, &parent) &&
      !JS_IsUndefined (s->callback))
  {
    JSContext * ctx = core->ctx;
    JSValue cb = JS_DupValue (ctx, s->callback);
    JSValue val = _gum_quick_dbus_unpack_tuple (ctx, params);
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
        if (!_gum_quick_dbus_define_nullable_string_prop (ctx, meta, "sender",
                sender) ||
            !_gum_quick_dbus_define_nullable_string_prop (ctx, meta, "path",
                path) ||
            !_gum_quick_dbus_define_nullable_string_prop (ctx, meta, "iface",
                iface) ||
            !_gum_quick_dbus_define_nullable_string_prop (ctx, meta, "member",
                member))
        {
          JS_FreeValue (ctx, meta);
          JS_FreeValue (ctx, val);
          _gum_quick_scope_catch_and_emit (&scope);
        }
        else
        {
          JSValue argv[2] = { val, meta };
          _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 2, argv);
          JS_FreeValue (ctx, meta);
          JS_FreeValue (ctx, val);
        }
      }
    }
    JS_FreeValue (ctx, cb);
  }
  _gum_quick_scope_leave (&scope);
  _gum_quick_dbus_slot_unref (s);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_subscribe_signal)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * sender, * iface, * member, * path;
  JSValue callback;
  JSValue opts_val = JS_NULL;
  gchar * arg0 = NULL;
  GDBusSignalFlags sig_flags = G_DBUS_SIGNAL_FLAGS_NONE;
  GumQuickDBusSignalSub * sub;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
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
  _gum_quick_dbus_slot_init (&sub->base, parent, conn,
      dbus_signal_sub_detach_impl, NULL);
  sub->callback = JS_DupValue (ctx, callback);

  GUM_DBUS_WITH_JS_MAIN_CONTEXT (core,
      sub->sub_id = g_dbus_connection_signal_subscribe (sub->base.conn, sender,
          iface, member, path, arg0, sig_flags, on_dbus_signal,
          _gum_quick_dbus_slot_ref (sub), _gum_quick_dbus_slot_unref));
  g_free (arg0);

  if (sub->sub_id == 0)
  {
    _gum_quick_dbus_slot_detach (sub);
    _gum_quick_dbus_slot_unref (sub);
    return _gum_quick_throw_literal (ctx, "failed to subscribe to D-Bus signal");
  }

  g_hash_table_insert (parent->subscriptions, GUINT_TO_POINTER (sub->sub_id),
      sub);
  return JS_NewUint32 (ctx, sub->sub_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unsubscribe_signal)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  guint sub_id;
  GumQuickDBusSignalSub * s;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &sub_id))
    return JS_EXCEPTION;

  s = g_hash_table_lookup (parent->subscriptions, GUINT_TO_POINTER (sub_id));
  if (s != NULL && s->base.conn == conn)
  {
    g_hash_table_remove (parent->subscriptions, GUINT_TO_POINTER (sub_id));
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

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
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

  params = _gum_quick_dbus_build_tuple (ctx, sig, args_val, core, &error);
  if (error != NULL)
    return _gum_quick_throw_error (ctx, &error);

  ok = g_dbus_connection_emit_signal (conn, dest,
      path, iface, name, params, &error);
  g_clear_pointer (&params, g_variant_unref);
  if (!ok)
    return _gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}

/* ---- Bus name ownership ---- */

static JSValue
gum_quick_dbus_own_name_build (JSContext * ctx,
                               GumQuickCore * core,
                               gpointer build_data)
{
  (void) core;
  return JS_NewUint32 (ctx, GPOINTER_TO_UINT (build_data));
}

static gboolean
on_dbus_own_name_cancel_dispatch (GCancellable * cancellable,
                                  gpointer user_data)
{
  GumQuickDBusOwnedName * o = user_data;
  GumQuickDBus * parent;

  (void) cancellable;
  if (!_gum_quick_dbus_slot_is_live (&o->base, &parent))
    return G_SOURCE_REMOVE;

  if (o->promise != NULL && parent->owned_names != NULL &&
      g_hash_table_lookup (parent->owned_names,
          GUINT_TO_POINTER (o->name_id)) == o)
  {
    g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (o->name_id));
  }

  return G_SOURCE_REMOVE;
}

static void
on_dbus_name_acquired (GDBusConnection * conn,
                       const gchar * name,
                       gpointer user_data)
{
  GumQuickDBusOwnedName * o = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickPromise * p;

  (void) conn; (void) name;
  if (!_gum_quick_dbus_slot_is_live (&o->base, &parent))
  {
    _gum_quick_dbus_slot_unref (o);
    return;
  }

  dbus_owned_name_clear_cancel_watch (o);
  p = g_steal_pointer (&o->promise);
  if (p != NULL)
  {
    _gum_quick_promise_complete_in_scope (p, gum_quick_dbus_own_name_build,
        GUINT_TO_POINTER (o->name_id));
    gum_quick_promise_unref (p);
  }

  _gum_quick_dbus_slot_unref (o);
}

static void
on_dbus_name_lost (GDBusConnection * conn,
                   const gchar * name,
                   gpointer user_data)
{
  GumQuickDBusOwnedName * o = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  if (!_gum_quick_dbus_slot_is_live (&o->base, &parent))
  {
    _gum_quick_dbus_slot_unref (o);
    return;
  }

  core = parent->core;
  dbus_owned_name_clear_cancel_watch (o);

  if (o->promise != NULL)
  {
    gboolean closed = (conn == NULL || g_dbus_connection_is_closed (conn));
    GError * err = g_error_new (G_IO_ERROR,
        closed ? G_IO_ERROR_CONNECTION_CLOSED : G_IO_ERROR_ADDRESS_IN_USE,
        "Lost or failed to acquire D-Bus name '%s'", name);
    GumQuickPromise * p = g_steal_pointer (&o->promise);
    guint name_id = o->name_id;

    if (parent->owned_names != NULL &&
        g_hash_table_lookup (parent->owned_names,
            GUINT_TO_POINTER (name_id)) == o)
    {
      g_hash_table_remove (parent->owned_names, GUINT_TO_POINTER (name_id));
    }

    _gum_quick_promise_reject_take_error (p, &err);
    gum_quick_promise_unref (p);
    _gum_quick_dbus_slot_unref (o);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  if (_gum_quick_dbus_slot_is_live (&o->base, &parent))
  {
    JSContext * ctx = core->ctx;
    guint name_id = o->name_id;
    JSValue lost_cb = o->on_lost;
    o->on_lost = JS_UNDEFINED;

    /* Release entry before invoking onLost so callers may safely re-own the name. */
    if (parent->owned_names != NULL &&
        g_hash_table_lookup (parent->owned_names,
            GUINT_TO_POINTER (name_id)) == o)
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
  _gum_quick_dbus_slot_unref (o);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_dbus_connection_own_name)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * name;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gboolean allow_replacement = FALSE;
  gboolean replace = FALSE;
  gboolean do_not_queue = FALSE;
  GBusNameOwnerFlags owner_flags = G_BUS_NAME_OWNER_FLAGS_NONE;
  JSValue on_lost = JS_UNDEFINED;
  GumQuickPromise * p;
  JSValue promise;
  GCancellable * cancellable;
  GumQuickDBusOwnedName * o;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|v", &name, &options_val))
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
  if (!_gum_quick_opt_bool (ctx, plain_opts, "allowReplacement",
          &allow_replacement) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "replace", &replace) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "doNotQueue", &do_not_queue) ||
      !_gum_quick_opt_func (ctx, plain_opts, "onLost", &on_lost))
  {
    JS_FreeValue (ctx, on_lost);
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  if (!g_dbus_is_name (name) || g_dbus_is_unique_name (name))
  {
    JS_FreeValue (ctx, on_lost);
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid D-Bus well-known bus name '%s'", name);
  }

  if (allow_replacement)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT;
  if (replace)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_REPLACE;
  if (do_not_queue)
    owner_flags |= G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE;

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    JS_FreeValue (ctx, on_lost);
    return JS_EXCEPTION;
  }

  cancellable = gum_quick_promise_get_cancellable (p);
  if (g_cancellable_is_cancelled (cancellable))
  {
    GError * err = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "D-Bus name ownership cancelled");
    JS_FreeValue (ctx, on_lost);
    _gum_quick_promise_reject_take_error (p, &err);
    gum_quick_promise_unref (p);
    return promise;
  }

  o = g_new0 (GumQuickDBusOwnedName, 1);
  _gum_quick_dbus_slot_init (&o->base, parent, conn,
      dbus_owned_name_detach_impl, dbus_owned_name_free_impl);
  o->promise = p;
  o->on_lost = on_lost;

  GUM_DBUS_WITH_JS_MAIN_CONTEXT (core,
      o->name_id = g_bus_own_name_on_connection (o->base.conn, name,
          owner_flags, on_dbus_name_acquired, on_dbus_name_lost,
          _gum_quick_dbus_slot_ref (o), _gum_quick_dbus_slot_unref));

  if (o->name_id == 0)
  {
    GError * err = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
        "failed to own D-Bus name '%s'", name);
    GumQuickPromise * failed_p = g_steal_pointer (&o->promise);
    _gum_quick_dbus_slot_detach (o);
    _gum_quick_dbus_slot_unref (o);
    _gum_quick_promise_reject_take_error (failed_p, &err);
    gum_quick_promise_unref (failed_p);
    return promise;
  }

  g_hash_table_insert (parent->owned_names, GUINT_TO_POINTER (o->name_id), o);

  /* Attach a GCancellableSource to core->js_context rather than using
   * g_cancellable_connect(), avoiding same-thread g_cancellable_disconnect()
   * self-deadlock when timeout/abort fires on the JS thread. */
  o->cancel_source = g_cancellable_source_new (cancellable);
  g_source_set_priority (o->cancel_source, G_PRIORITY_HIGH);
  g_source_set_callback (o->cancel_source,
      G_SOURCE_FUNC (on_dbus_own_name_cancel_dispatch),
      _gum_quick_dbus_slot_ref (o), _gum_quick_dbus_slot_unref);
  g_source_attach (o->cancel_source, core->js_context);

  return promise;
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unown_name)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  guint name_id;
  GumQuickDBusOwnedName * o;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &name_id))
    return JS_EXCEPTION;

  o = g_hash_table_lookup (parent->owned_names, GUINT_TO_POINTER (name_id));
  if (o != NULL && o->base.conn == conn)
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
  GumQuickDBusWatchedName * w = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&w->base, &parent))
  {
    _gum_quick_dbus_slot_unref (w);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (_gum_quick_dbus_slot_is_live (&w->base, &parent) &&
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
  _gum_quick_dbus_slot_unref (w);
}

static void
on_dbus_name_vanished (GDBusConnection * conn,
                       const gchar * name,
                       gpointer user_data)
{
  GumQuickDBusWatchedName * w = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  GumQuickScope scope;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&w->base, &parent))
  {
    _gum_quick_dbus_slot_unref (w);
    return;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (_gum_quick_dbus_slot_is_live (&w->base, &parent) &&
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
  _gum_quick_dbus_slot_unref (w);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_watch_name)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * name;
  JSValue opts_val;
  JSValue on_appeared = JS_UNDEFINED;
  JSValue on_vanished = JS_UNDEFINED;
  gboolean auto_start = FALSE;
  GBusNameWatcherFlags watch_flags = G_BUS_NAME_WATCHER_FLAGS_NONE;
  GumQuickDBusWatchedName * w;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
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
  _gum_quick_dbus_slot_init (&w->base, parent, conn,
      dbus_watched_name_detach_impl, NULL);
  w->on_appeared = on_appeared;
  w->on_vanished = on_vanished;

  GUM_DBUS_WITH_JS_MAIN_CONTEXT (core,
      w->watch_id = g_bus_watch_name_on_connection (w->base.conn, name,
          watch_flags, on_dbus_name_appeared, on_dbus_name_vanished,
          _gum_quick_dbus_slot_ref (w), _gum_quick_dbus_slot_unref));

  if (w->watch_id == 0)
  {
    _gum_quick_dbus_slot_detach (w);
    _gum_quick_dbus_slot_unref (w);
    return _gum_quick_throw (ctx, "failed to watch D-Bus name '%s'", name);
  }

  g_hash_table_insert (parent->watched_names, GUINT_TO_POINTER (w->watch_id), w);
  return JS_NewUint32 (ctx, w->watch_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unwatch_name)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  guint watch_id;
  GumQuickDBusWatchedName * w;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &watch_id))
    return JS_EXCEPTION;

  w = g_hash_table_lookup (parent->watched_names, GUINT_TO_POINTER (watch_id));
  if (w != NULL && w->base.conn == conn)
  {
    g_hash_table_remove (parent->watched_names, GUINT_TO_POINTER (watch_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}
