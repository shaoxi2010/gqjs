/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <gio/gnetworking.h>
#include <glib/gstdio.h>
#include <string.h>

typedef struct _GumQuickConnectData GumQuickConnectData;
typedef struct _GumQuickAcceptData GumQuickAcceptData;

struct _GumQuickConnectData
{
  GumQuickSocket * parent;
  gboolean keep_alive;
  GSocketConnection * connection;
};

struct _GumQuickAcceptData
{
  GSocketConnection * tcp_conn;
  GIOStream * tls_conn;
  GumQuickTlsConfig * tls;
};

GUMJS_DECLARE_GETTER (gumjs_socket_get_tls_supported)
GUMJS_DECLARE_FUNCTION (gumjs_socket_listen)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connect)
static void gum_quick_connect_finish (GSocketClient * client,
    GAsyncResult * result, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_socket_resolve)
static void gum_quick_resolve_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_socket_reverse_resolve)
static void gum_quick_reverse_resolve_finish (GObject * source,
    GAsyncResult * result, GumQuickPromise * p);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_socket_listener_construct)
GUMJS_DECLARE_FUNCTION (gumjs_socket_listener_close)
static gboolean gum_quick_listener_close_sync (gpointer handle,
    GError ** error);
GUMJS_DECLARE_FUNCTION (gumjs_socket_listener_accept)
static void gum_quick_accept_data_free (gpointer ptr);
static void gum_quick_accept_finish (GSocketListener * listener,
    GAsyncResult * result, GumQuickPromise * p);
static void gum_quick_accept_handshake_finish (GTlsConnection * tls_conn,
    GAsyncResult * result, GumQuickPromise * p);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_socket_connection_construct)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_no_delay)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_keep_alive)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_timeout)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_local_address)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_peer_address)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_fd)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_alpn_protocol)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_peer_certificate)

static const GumQuickResourceOps gum_quick_listener_ops =
{
  .close_sync = gum_quick_listener_close_sync,
  .destroy = g_object_unref,
};

static const JSCFunctionListEntry gumjs_socket_entries[] =
{
  JS_CGETSET_DEF ("tlsSupported", gumjs_socket_get_tls_supported, NULL),
  JS_CFUNC_DEF ("listen", 0, gumjs_socket_listen),
  JS_CFUNC_DEF ("connect", 0, gumjs_socket_connect),
  JS_CFUNC_DEF ("resolve", 1, gumjs_socket_resolve),
  JS_CFUNC_DEF ("reverseResolve", 1, gumjs_socket_reverse_resolve),
};

static const JSClassDef gumjs_socket_listener_def =
{
  .class_name = "SocketListener",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_socket_listener_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_socket_listener_close),
  JS_ALIAS_DEF ("[Symbol.asyncDispose]", "close"),
  JS_CFUNC_DEF ("accept", 0, gumjs_socket_listener_accept),
};

static const JSClassDef gumjs_socket_connection_def =
{
  .class_name = "SocketConnection",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_socket_connection_entries[] =
{
  JS_CFUNC_DEF ("setNoDelay", 0, gumjs_socket_connection_set_no_delay),
  JS_CFUNC_DEF ("setKeepAlive", 1, gumjs_socket_connection_set_keep_alive),
  JS_CFUNC_DEF ("setTimeout", 1, gumjs_socket_connection_set_timeout),
  JS_CGETSET_DEF ("localAddress", gumjs_socket_connection_get_local_address,
      NULL),
  JS_CGETSET_DEF ("peerAddress", gumjs_socket_connection_get_peer_address,
      NULL),
  JS_CGETSET_DEF ("fd", gumjs_socket_connection_get_fd, NULL),
  JS_CGETSET_DEF ("alpnProtocol", gumjs_socket_connection_get_alpn_protocol,
      NULL),
  JS_CGETSET_DEF ("peerCertificate",
      gumjs_socket_connection_get_peer_certificate, NULL),
};

void
_gum_quick_socket_init (GumQuickSocket * self,
                        JSValue ns,
                        GumQuickStream * stream,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj, proto, ctor;

  self->stream = stream;
  self->core = core;
  self->unix_ops = NULL;

  _gum_quick_core_store_module_data (core, "socket", self);

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_socket_entries,
      G_N_ELEMENTS (gumjs_socket_entries));

  _gum_quick_datagram_init (self, ns, obj, core);
  JS_DefinePropertyValueStr (ctx, ns, "Socket", obj, JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_socket_listener_def, core,
      &self->socket_listener_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_socket_listener_construct,
      gumjs_socket_listener_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_socket_listener_entries,
      G_N_ELEMENTS (gumjs_socket_listener_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_socket_listener_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_socket_connection_def,
      stream->io_stream_class, stream->io_stream_proto, core,
      &self->socket_connection_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_socket_connection_construct,
      gumjs_socket_connection_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_socket_connection_entries,
      G_N_ELEMENTS (gumjs_socket_connection_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_socket_connection_def.class_name,
      ctor, JS_PROP_C_W_E);
}

void
_gum_quick_socket_flush (GumQuickSocket * self)
{
  (void) self;
}

void
_gum_quick_socket_dispose (GumQuickSocket * self)
{
  (void) self;
}

void
_gum_quick_socket_finalize (GumQuickSocket * self)
{
  (void) self;
}

GumQuickSocket *
_gum_quick_socket_get_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "socket");
}

void
_gum_quick_socket_set_unix_ops (GumQuickSocket * self,
                                const GumQuickUnixAddressOps * ops)
{
  self->unix_ops = ops;
}

gboolean
_gum_quick_socket_opt_uint (JSContext * ctx,
                            JSValueConst obj,
                            const gchar * key,
                            guint * out)
{
  JSValue v;
  guint n;

  if (JS_IsNull (obj) || JS_IsUndefined (obj))
    return TRUE;

  v = JS_GetPropertyStr (ctx, obj, key);
  if (JS_IsException (v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    if (!_gum_quick_uint_get (ctx, v, &n))
    {
      JS_FreeValue (ctx, v);
      return FALSE;
    }
    *out = n;
  }
  JS_FreeValue (ctx, v);
  return TRUE;
}

gboolean
_gum_quick_socket_reject_unix_fields (JSContext * ctx,
                                      JSValueConst opts_val)
{
  const gchar * const fields[] = { "path", "type" };

  if (JS_IsNull (opts_val) || JS_IsUndefined (opts_val))
    return TRUE;

  for (guint i = 0; i < G_N_ELEMENTS (fields); i++)
  {
    JSValue v = JS_GetPropertyStr (ctx, opts_val, fields[i]);
    if (JS_IsException (v))
      return FALSE;
    if (!JS_IsUndefined (v) && !JS_IsNull (v))
    {
      JS_FreeValue (ctx, v);
      _gum_quick_throw_literal (ctx,
          "use Os.Unix.Socket for unix domain sockets");
      return FALSE;
    }
    JS_FreeValue (ctx, v);
  }
  return TRUE;
}

gboolean
_gum_quick_socket_parse_family_opt (JSContext * ctx,
                                    JSValueConst opts_val,
                                    GSocketFamily * family)
{
  JSValue v;
  gboolean ok;

  *family = G_SOCKET_FAMILY_INVALID;
  if (JS_IsNull (opts_val) || JS_IsUndefined (opts_val))
    return TRUE;

  v = JS_GetPropertyStr (ctx, opts_val, "family");
  if (JS_IsException (v))
    return FALSE;
  if (JS_IsUndefined (v))
  {
    JS_FreeValue (ctx, v);
    return TRUE;
  }
  ok = _gum_quick_socket_family_get (ctx, v, family);
  JS_FreeValue (ctx, v);
  return ok;
}

gboolean
_gum_quick_socket_parse_tls_opt (JSContext * ctx,
                                 JSValueConst opts_val,
                                 gboolean is_server,
                                 GumQuickTlsConfig ** out_tls)
{
  JSValue v;
  gboolean ok;

  *out_tls = NULL;
  if (JS_IsNull (opts_val) || JS_IsUndefined (opts_val))
    return TRUE;

  v = JS_GetPropertyStr (ctx, opts_val, "tls");
  if (JS_IsException (v))
    return FALSE;
  if (JS_IsUndefined (v) || JS_IsNull (v))
  {
    JS_FreeValue (ctx, v);
    return TRUE;
  }
  ok = _gum_quick_tls_config_parse (ctx, v, is_server, out_tls);
  JS_FreeValue (ctx, v);
  return ok;
}

GUMJS_DEFINE_GETTER (gumjs_socket_get_tls_supported)
{
  GTlsBackend * backend = g_tls_backend_get_default ();
  return JS_NewBool (ctx, backend != NULL &&
      g_tls_backend_supports_tls (backend));
}

/* ── Socket.listen ───────────────────────────────────────────────────────── */

void
_gum_quick_socket_unlink_path_destroy (gpointer data)
{
  gchar * path = data;
  if (path != NULL)
  {
    g_unlink (path);
    g_free (path);
  }
}

static JSValue
gum_quick_socket_listen_perform_internal (GumQuickSocket * parent,
                                          GSocketAddress * address,
                                          guint16 port,
                                          const gchar * path,
                                          gint backlog,
                                          gboolean has_ipv6_only,
                                          gboolean ipv6_only,
                                          GumQuickTlsConfig * tls_cfg)
{
  GumQuickCore * core = parent->core;
  JSContext * ctx = core->ctx;
  GSocketListener * listener;
  GSocketAddress * effective_address = NULL;
  gchar * unlink_path = NULL;
  GError * error = NULL;
  JSValue listener_obj;
  gboolean ok;

  if (core->flushing)
  {
    g_clear_object (&address);
    _gum_quick_tls_config_unref (tls_cfg);
    return _gum_quick_throw_literal (ctx, "VM is unloading");
  }

  if (address != NULL && parent->unix_ops != NULL &&
      parent->unix_ops->get_unlink_path != NULL)
    unlink_path = parent->unix_ops->get_unlink_path (address);

  listener = g_socket_listener_new ();
  g_socket_listener_set_backlog (listener, backlog);

  if (address != NULL && has_ipv6_only &&
      g_socket_address_get_family (address) == G_SOCKET_FAMILY_IPV6)
  {
    GSocket * sock = g_socket_new (G_SOCKET_FAMILY_IPV6, G_SOCKET_TYPE_STREAM,
        G_SOCKET_PROTOCOL_DEFAULT, &error);
    if (sock != NULL)
    {
      g_socket_set_listen_backlog (sock, backlog);
#ifdef IPV6_V6ONLY
      g_socket_set_option (sock, IPPROTO_IPV6, IPV6_V6ONLY, ipv6_only ? 1 : 0,
          &error);
#endif
      if (error == NULL && g_socket_bind (sock, address, TRUE, &error) &&
          g_socket_listen (sock, &error))
      {
        effective_address = g_socket_get_local_address (sock, NULL);
        g_socket_listener_add_socket (listener, sock, NULL, &error);
      }
      g_object_unref (sock);
    }
  }
  else if (address != NULL)
  {
    g_socket_listener_add_address (listener, address,
        G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
        &effective_address, &error);
  }
  else if (port != 0)
  {
    g_socket_listener_add_inet_port (listener, port, NULL, &error);
  }
  else
  {
    port = g_socket_listener_add_any_inet_port (listener, NULL, &error);
  }

  g_clear_object (&address);

  if (error != NULL)
  {
    g_free (unlink_path);
    g_clear_object (&effective_address);
    g_clear_object (&listener);
    _gum_quick_tls_config_unref (tls_cfg);
    return _gum_quick_throw_error (ctx, &error);
  }

  if (unlink_path != NULL)
  {
    g_object_set_data_full (G_OBJECT (listener), "gum-unix-unlink-path",
        unlink_path, _gum_quick_socket_unlink_path_destroy);
  }

  if (tls_cfg != NULL)
  {
    g_object_set_data_full (G_OBJECT (listener), "gum-tls-config",
        tls_cfg, (GDestroyNotify) _gum_quick_tls_config_unref);
  }

  listener_obj = _gum_quick_socket_wrap_resource (ctx,
      parent->socket_listener_class, listener, &gum_quick_listener_ops,
      GUM_QUICK_RESOURCE_FLAG_NONE, core);
  ok = !JS_IsException (listener_obj);

  if (ok && path != NULL)
  {
    JSValue path_val = JS_NewString (ctx, path);
    ok = !JS_IsException (path_val) &&
        JS_DefinePropertyValue (ctx, listener_obj,
            GUM_QUICK_CORE_ATOM (core, path), path_val, JS_PROP_C_W_E) >= 0;
  }
  else if (ok && effective_address != NULL &&
      !G_IS_INET_SOCKET_ADDRESS (effective_address) &&
      parent->unix_ops != NULL)
  {
    JSValue path_val = parent->unix_ops->address_to_path (ctx,
        effective_address);
    if (JS_IsException (path_val))
    {
      ok = FALSE;
    }
    else if (!JS_IsNull (path_val))
    {
      ok = JS_DefinePropertyValue (ctx, listener_obj,
          GUM_QUICK_CORE_ATOM (core, path), path_val, JS_PROP_C_W_E) >= 0;
    }
  }
  else if (ok)
  {
    guint16 bound_port = (effective_address != NULL &&
        G_IS_INET_SOCKET_ADDRESS (effective_address))
        ? g_inet_socket_address_get_port (
            G_INET_SOCKET_ADDRESS (effective_address))
        : port;
    ok = JS_DefinePropertyValue (ctx, listener_obj,
        GUM_QUICK_CORE_ATOM (core, port),
        JS_NewInt32 (ctx, bound_port),
        JS_PROP_C_W_E) >= 0;
  }
  g_clear_object (&effective_address);

  if (!ok)
  {
    JS_FreeValue (ctx, listener_obj);
    return JS_EXCEPTION;
  }

  return _gum_quick_promise_resolve (ctx, listener_obj);
}

JSValue
_gum_quick_socket_listen_perform (GumQuickSocket * parent,
                                  GSocketAddress * address,
                                  guint16 port,
                                  const gchar * path,
                                  gint backlog,
                                  GumQuickTlsConfig * tls_cfg)
{
  return gum_quick_socket_listen_perform_internal (parent, address, port, path,
      backlog, FALSE, FALSE, tls_cfg);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_listen)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValue signal_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  GSocketFamily family = G_SOCKET_FAMILY_INVALID;
  gchar * host = NULL;
  guint port = 0;
  guint backlog = GUM_SOCKET_DEFAULT_BACKLOG;
  gboolean has_ipv6_only = FALSE;
  gboolean ipv6_only = FALSE;
  GumQuickTlsConfig * tls_cfg = NULL;
  GSocketAddress * address = NULL;
  JSValue reason = JS_UNDEFINED;

  if (!_gum_quick_args_parse (args, "|v", &options_val))
    return JS_EXCEPTION;
  if (!JS_IsUndefined (options_val) &&
      (JS_IsNull (options_val) || !JS_IsObject (options_val) ||
          JS_IsFunction (ctx, options_val)))
  {
    JS_ThrowTypeError (ctx, "options must be an object");
    return JS_EXCEPTION;
  }

  if (!_gum_quick_cancel_options_validate_sync (ctx, options_val, core,
      &signal_val, &plain_opts))
    return JS_EXCEPTION;

  if (!_gum_quick_socket_reject_unix_fields (ctx, plain_opts) ||
      !_gum_quick_socket_parse_family_opt (ctx, plain_opts, &family) ||
      !_gum_quick_opt_string (ctx, plain_opts, "host", &host) ||
      !_gum_quick_socket_opt_uint (ctx, plain_opts, "port", &port) ||
      !_gum_quick_socket_opt_uint (ctx, plain_opts, "backlog", &backlog) ||
      !_gum_quick_socket_parse_tls_opt (ctx, plain_opts, TRUE, &tls_cfg))
    goto fail;

  if (!JS_IsNull (plain_opts) && !JS_IsUndefined (plain_opts))
  {
    JSValue v = JS_GetPropertyStr (ctx, plain_opts, "ipv6Only");
    if (JS_IsException (v))
      goto fail;
    if (!JS_IsUndefined (v) && !JS_IsNull (v))
    {
      if (!_gum_quick_boolean_get (ctx, v, &ipv6_only))
      {
        JS_FreeValue (ctx, v);
        goto fail;
      }
      has_ipv6_only = TRUE;
    }
    JS_FreeValue (ctx, v);
  }

  if (_gum_quick_signal_get_abort_reason (ctx, core, signal_val, &reason))
  {
    JS_Throw (ctx, reason);
    goto fail;
  }
  if (JS_HasException (ctx))
    goto fail;

  if (port > G_MAXUINT16)
  {
    _gum_quick_throw_literal (ctx, "invalid port");
    goto fail;
  }
  if (backlog > G_MAXINT)
  {
    _gum_quick_throw_literal (ctx, "invalid backlog");
    goto fail;
  }

  if (host != NULL)
  {
    const gchar * effective_host = host;

    if (g_ascii_strcasecmp (host, "localhost") == 0)
    {
      effective_host = (family == G_SOCKET_FAMILY_IPV6 ||
          (family == G_SOCKET_FAMILY_INVALID && has_ipv6_only))
          ? "::1" : "127.0.0.1";
    }

    address = g_inet_socket_address_new_from_string (effective_host,
        (guint16) port);
    if (address == NULL)
    {
      _gum_quick_throw_literal (ctx, "invalid host");
      goto fail;
    }
    if (family != G_SOCKET_FAMILY_INVALID &&
        g_socket_address_get_family (address) != family)
    {
      _gum_quick_throw_literal (ctx, "host does not match socket family");
      goto fail;
    }
  }
  else if (family != G_SOCKET_FAMILY_INVALID || has_ipv6_only)
  {
    GSocketFamily eff_family = (family != G_SOCKET_FAMILY_INVALID)
        ? family : G_SOCKET_FAMILY_IPV6;
    address = g_inet_socket_address_new_from_string (
        (eff_family == G_SOCKET_FAMILY_IPV4) ? "0.0.0.0" : "::",
        (guint16) port);
    g_assert (address != NULL);
  }

  g_free (host);
  JS_FreeValue (ctx, signal_val);

  return gum_quick_socket_listen_perform_internal (parent, address,
      (guint16) port, NULL, (gint) backlog, has_ipv6_only, ipv6_only, tls_cfg);

fail:
  g_free (host);
  g_clear_object (&address);
  _gum_quick_tls_config_unref (tls_cfg);
  JS_FreeValue (ctx, signal_val);
  return JS_EXCEPTION;
}

/* ── Socket.connect ──────────────────────────────────────────────────────── */

static void
gum_quick_connect_data_free (gpointer ptr)
{
  GumQuickConnectData * data = ptr;
  g_clear_object (&data->connection);
  g_slice_free (GumQuickConnectData, data);
}

JSValue
_gum_quick_socket_connect_start (GumQuickSocket * parent,
                                 GSocketFamily family,
                                 const gchar * host,
                                 guint16 port,
                                 GSocketConnectable * connectable,
                                 gboolean keep_alive,
                                 GumQuickTlsConfig * tls_cfg,
                                 GumQuickAsyncCancel * cancel)
{
  GumQuickCore * core = parent->core;
  GumQuickPromise * p;
  GumQuickConnectData * data;
  GSocketClient * client;
  gboolean use_tls = (tls_cfg != NULL && tls_cfg->enabled);
  JSValue promise;

  p = _gum_quick_promise_new (core, NULL, cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_clear_object (&connectable);
    _gum_quick_tls_config_unref (tls_cfg);
    return JS_EXCEPTION;
  }

  data = g_slice_new0 (GumQuickConnectData);
  data->parent = parent;
  data->keep_alive = keep_alive;
  gum_quick_promise_set_user_data (p, data, gum_quick_connect_data_free);

  client = g_object_new (G_TYPE_SOCKET_CLIENT,
      "family", family,
      "tls", use_tls,
      NULL);
  if (use_tls)
    _gum_quick_tls_configure_client (client, tls_cfg);
  _gum_quick_tls_config_unref (tls_cfg);

  /* Always build GNetworkAddress explicitly rather than connect_to_host_async
   * so caller-supplied host strings containing ":port" cannot override @port. */
  if (connectable == NULL)
    connectable = g_network_address_new (host, port);

  g_socket_client_connect_async (client, connectable,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_connect_finish, p);
  g_object_unref (connectable);
  g_object_unref (client);

  return promise;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_connect)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel = { JS_UNDEFINED, NULL, FALSE };
  GSocketFamily family = G_SOCKET_FAMILY_INVALID;
  gchar * host = NULL;
  gboolean host_explicit_null = FALSE;
  guint port = 0;
  gboolean keep_alive = FALSE;
  GumQuickTlsConfig * tls_cfg = NULL;
  JSValue promise;

  if (!_gum_quick_args_parse (args, "|v", &options_val))
    return JS_EXCEPTION;
  if (!JS_IsUndefined (options_val) &&
      (JS_IsNull (options_val) || !JS_IsObject (options_val) ||
          JS_IsFunction (ctx, options_val)))
  {
    JS_ThrowTypeError (ctx, "options must be an object");
    return JS_EXCEPTION;
  }

  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
      &cancel);
  if (!_gum_quick_socket_reject_unix_fields (ctx, plain_opts) ||
      !_gum_quick_socket_parse_family_opt (ctx, plain_opts, &family) ||
      !_gum_quick_socket_opt_uint (ctx, plain_opts, "port", &port) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "keepAlive", &keep_alive) ||
      !_gum_quick_socket_parse_tls_opt (ctx, plain_opts, FALSE, &tls_cfg))
    goto fail;

  if (!JS_IsUndefined (plain_opts))
  {
    JSValue host_val = JS_GetPropertyStr (ctx, plain_opts, "host");
    if (JS_IsException (host_val))
      goto fail;
    if (JS_IsNull (host_val))
    {
      host_explicit_null = TRUE;
    }
    else if (!JS_IsUndefined (host_val))
    {
      const char * s;
      if (!_gum_quick_string_get (ctx, host_val, &s))
      {
        JS_FreeValue (ctx, host_val);
        goto fail;
      }
      host = g_strdup (s);
      JS_FreeCString (ctx, s);
    }
    JS_FreeValue (ctx, host_val);
  }

  if (port == 0 || port > G_MAXUINT16)
  {
    _gum_quick_throw_literal (ctx, "port must be in [1, 65535]");
    goto fail;
  }

  if (host_explicit_null || (host != NULL && host[0] == '\0'))
  {
    _gum_quick_throw_literal (ctx, "target host is required");
    goto fail;
  }

  /* Reject host:port / bracketed port-override injections while still allowing
   * genuine IPv6 literals (including link-local zone IDs like fe80::1%eth0). */
  if (host != NULL &&
      (strchr (host, '[') != NULL || strchr (host, ']') != NULL ||
          strchr (host, ':') != NULL))
  {
    GSocketAddress * v6 = g_inet_socket_address_new_from_string (host,
        (guint16) port);
    gboolean valid_v6 = (v6 != NULL &&
        g_socket_address_get_family (v6) == G_SOCKET_FAMILY_IPV6);
    g_clear_object (&v6);
    if (!valid_v6)
    {
      _gum_quick_throw_literal (ctx,
          "invalid target host (specify port separately)");
      goto fail;
    }
  }

  promise = _gum_quick_socket_connect_start (parent, family,
      host != NULL ? host : "localhost", (guint16) port, NULL, keep_alive,
      tls_cfg, &cancel);
  g_free (host);
  return promise;

fail:
  g_free (host);
  _gum_quick_tls_config_unref (tls_cfg);
  _gum_quick_cancel_options_clear (ctx, core, &cancel);
  return JS_EXCEPTION;
}

static JSValue
gum_quick_connect_build (JSContext * ctx,
                         GumQuickCore * core,
                         gpointer user_data)
{
  GumQuickConnectData * data = user_data;
  GSocketConnection * connection = g_steal_pointer (&data->connection);

  return _gum_quick_socket_wrap_resource (ctx,
      data->parent->socket_connection_class, connection,
      _gum_quick_io_stream_get_ops (),
      GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN, core);
}

static void
gum_quick_connect_finish (GSocketClient * client,
                          GAsyncResult * result,
                          GumQuickPromise * p)
{
  GumQuickConnectData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;
  GSocketConnection * connection;

  connection = g_socket_client_connect_finish (client, result, &error);
  if (error != NULL)
  {
    g_clear_object (&connection);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  if (data->keep_alive)
  {
    GSocket * sock = g_socket_connection_get_socket (connection);
    if (sock != NULL)
      g_socket_set_keepalive (sock, TRUE);
  }

  data->connection = connection;
  _gum_quick_promise_complete_in_scope (p, gum_quick_connect_build, data);
  gum_quick_promise_unref (p);
}

/* ── SocketListener ──────────────────────────────────────────────────────── */

JSValue
_gum_quick_socket_wrap_resource (JSContext * ctx,
                                 JSClassID klass,
                                 gpointer handle,
                                 const GumQuickResourceOps * ops,
                                 guint32 flags,
                                 GumQuickCore * core)
{
  JSValue wrapper = JS_NewObjectClass (ctx, klass);
  if (JS_IsException (wrapper))
  {
    if (ops != NULL && ops->destroy != NULL)
      ops->destroy (handle);
    return JS_EXCEPTION;
  }

  _gum_quick_resource_new (core, wrapper, handle, ops, NULL, flags);
  return wrapper;
}

static gboolean
gum_quick_socket_listener_get (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->socket_listener_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_socket_listener_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_listener_close)
{
  GumQuickResource * self;

  if (!gum_quick_socket_listener_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return _gum_quick_resource_close_async (self, ctx, JS_UNDEFINED);
}

static gboolean
gum_quick_listener_close_sync (gpointer handle,
                               GError ** error)
{
  (void) error;
  g_socket_listener_close (handle);
  g_object_set_data (G_OBJECT (handle), "gum-unix-unlink-path", NULL);
  return TRUE;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_listener_accept)
{
  GumQuickResource * self;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickTlsConfig * tls_cfg;
  GumQuickPromise * p;
  JSValue promise;

  if (!gum_quick_socket_listener_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|v", &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  tls_cfg = g_object_get_data (G_OBJECT (self->handle), "gum-tls-config");
  if (tls_cfg != NULL)
  {
    GumQuickAcceptData * data = g_slice_new0 (GumQuickAcceptData);
    data->tls = _gum_quick_tls_config_ref (tls_cfg);
    gum_quick_promise_set_user_data (p, data, gum_quick_accept_data_free);
  }

  g_socket_listener_accept_async (self->handle,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_accept_finish, p);

  return promise;
}

static void
gum_quick_accept_data_free (gpointer ptr)
{
  GumQuickAcceptData * data = ptr;

  g_clear_object (&data->tls_conn);
  g_clear_object (&data->tcp_conn);
  g_clear_pointer (&data->tls, _gum_quick_tls_config_unref);
  g_slice_free (GumQuickAcceptData, data);
}

static JSValue
gum_quick_accept_build (JSContext * ctx,
                        GumQuickCore * core,
                        gpointer user_data)
{
  GSocketConnection ** conn_slot = user_data;
  GSocketConnection * connection = g_steal_pointer (conn_slot);
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);

  return _gum_quick_socket_wrap_resource (ctx,
      parent->socket_connection_class, connection,
      _gum_quick_io_stream_get_ops (),
      GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN, core);
}

static void
gum_quick_accept_deliver (GumQuickPromise * p,
                          GSocketConnection * connection,
                          GError ** error)
{
  if (*error != NULL)
  {
    g_clear_object (&connection);
    _gum_quick_promise_reject_take_error (p, error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_accept_build, &connection);
  g_clear_object (&connection);
  gum_quick_promise_unref (p);
}

static void
gum_quick_accept_finish (GSocketListener * listener,
                         GAsyncResult * result,
                         GumQuickPromise * p)
{
  GumQuickAcceptData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;
  GSocketConnection * connection;

  connection = g_socket_listener_accept_finish (listener, result, NULL, &error);
  if (error != NULL || data == NULL || data->tls == NULL)
  {
    gum_quick_accept_deliver (p, connection, &error);
    return;
  }

  data->tcp_conn = connection;
  data->tls_conn = _gum_quick_tls_wrap_server_connection (connection,
      data->tls, &error);
  if (data->tls_conn == NULL)
  {
    gum_quick_accept_deliver (p, NULL, &error);
    return;
  }

  g_tls_connection_handshake_async (G_TLS_CONNECTION (data->tls_conn),
      G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_accept_handshake_finish, p);
}

static void
gum_quick_accept_handshake_finish (GTlsConnection * tls_conn,
                                   GAsyncResult * result,
                                   GumQuickPromise * p)
{
  GumQuickAcceptData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;
  GSocketConnection * wrapped = NULL;

  if (g_tls_connection_handshake_finish (tls_conn, result, &error))
  {
    GSocket * sock = g_socket_connection_get_socket (data->tcp_conn);
    wrapped = g_tcp_wrapper_connection_new (data->tls_conn, sock);
  }

  g_clear_object (&data->tls_conn);
  g_clear_object (&data->tcp_conn);

  gum_quick_accept_deliver (p, wrapped, &error);
}

/* ── SocketConnection ────────────────────────────────────────────────────── */

static gboolean
gum_quick_socket_connection_get (JSContext * ctx,
                                 JSValueConst val,
                                 GumQuickCore * core,
                                 GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->socket_connection_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_socket_connection_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_no_delay)
{
  GumQuickResource * self;
  gboolean no_delay = TRUE;
  GSocket * sock;
  GError * error = NULL;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|t", &no_delay))
    return JS_EXCEPTION;

  if (!gum_quick_resource_is_open (self))
    return _gum_quick_throw_literal (ctx, "socket is closed");

  sock = g_socket_connection_get_socket (self->handle);
  if (sock == NULL)
    return _gum_quick_throw_literal (ctx,
        "socket connection has no underlying socket");
  if (g_socket_is_closed (sock))
    return _gum_quick_throw_literal (ctx, "socket is closed");
  {
    GSocketFamily family = g_socket_get_family (sock);
    if (family != G_SOCKET_FAMILY_IPV4 && family != G_SOCKET_FAMILY_IPV6)
      return _gum_quick_throw_literal (ctx,
          "noDelay is only supported on TCP sockets");
  }

  if (!g_socket_set_option (sock, IPPROTO_TCP, TCP_NODELAY, no_delay, &error))
    return _gum_quick_throw_error (ctx, &error);

  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_keep_alive)
{
  GumQuickResource * self;
  gboolean enabled = TRUE;
  guint initial_delay_ms = 0;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|tu", &enabled, &initial_delay_ms))
    return JS_EXCEPTION;
  if (!gum_quick_resource_is_open (self))
    return _gum_quick_throw_literal (ctx, "socket is closed");

  sock = g_socket_connection_get_socket (self->handle);
  if (sock == NULL)
    return _gum_quick_throw_literal (ctx,
        "socket connection has no underlying socket");
  if (g_socket_is_closed (sock))
    return _gum_quick_throw_literal (ctx, "socket is closed");
  if (g_socket_get_family (sock) == G_SOCKET_FAMILY_UNIX)
    return _gum_quick_throw_literal (ctx,
        "keepAlive is not supported on unix sockets");

  g_socket_set_keepalive (sock, enabled);
#ifdef TCP_KEEPIDLE
  if (enabled && initial_delay_ms > 0)
  {
    gint secs = (gint) MAX ((guint64) 1, ((guint64) initial_delay_ms + 999) / 1000);
    g_socket_set_option (sock, IPPROTO_TCP, TCP_KEEPIDLE, secs, NULL);
  }
#else
  (void) initial_delay_ms;
#endif
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_timeout)
{
  GumQuickResource * self;
  guint timeout_ms;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &timeout_ms))
    return JS_EXCEPTION;
  if (!gum_quick_resource_is_open (self))
    return _gum_quick_throw_literal (ctx, "socket is closed");

  sock = g_socket_connection_get_socket (self->handle);
  if (sock == NULL || g_socket_is_closed (sock))
    return _gum_quick_throw_literal (ctx, "socket is closed");

  /* Store as non-destructive default per-operation timeout on the child
   * GInputStream / GOutputStream (guaranteed GObjects) rather than calling
   * g_socket_set_timeout(), which poisons async GSocketSources. */
  {
    GInputStream * in_stream =
        g_io_stream_get_input_stream (G_IO_STREAM (self->handle));
    GOutputStream * out_stream =
        g_io_stream_get_output_stream (G_IO_STREAM (self->handle));
    if (in_stream != NULL)
    {
      g_object_set_data (G_OBJECT (in_stream), "gum-default-timeout-ms",
          GUINT_TO_POINTER (timeout_ms));
    }
    if (out_stream != NULL)
    {
      g_object_set_data (G_OBJECT (out_stream), "gum-default-timeout-ms",
          GUINT_TO_POINTER (timeout_ms));
    }
  }
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_local_address)
{
  GumQuickResource * self;
  GSocketAddress * addr;
  JSValue res;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  addr = g_socket_connection_get_local_address (self->handle, NULL);
  if (addr == NULL)
    return JS_NULL;
  res = _gum_quick_gsocket_address_to_js (ctx, addr, core);
  g_object_unref (addr);
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_peer_address)
{
  GumQuickResource * self;
  GSocketAddress * addr;
  JSValue res;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  addr = g_socket_connection_get_remote_address (self->handle, NULL);
  if (addr == NULL)
    return JS_NULL;
  res = _gum_quick_gsocket_address_to_js (ctx, addr, core);
  g_object_unref (addr);
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_fd)
{
  GumQuickResource * self;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!gum_quick_resource_is_open (self))
    return JS_NewInt32 (ctx, -1);
  sock = g_socket_connection_get_socket (self->handle);
  return JS_NewInt32 (ctx,
      (sock != NULL && !g_socket_is_closed (sock)) ? g_socket_get_fd (sock) : -1);
}

static GTlsConnection *
gum_quick_socket_connection_get_tls (GumQuickResource * self)
{
  if (!gum_quick_resource_is_open (self) || self->handle == NULL)
    return NULL;
  if (G_IS_TCP_WRAPPER_CONNECTION (self->handle))
  {
    GIOStream * base = g_tcp_wrapper_connection_get_base_io_stream (
        G_TCP_WRAPPER_CONNECTION (self->handle));
    if (G_IS_TLS_CONNECTION (base))
      return G_TLS_CONNECTION (base);
  }
  return NULL;
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_alpn_protocol)
{
  GumQuickResource * self;
  GTlsConnection * tls;
  const gchar * proto;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  tls = gum_quick_socket_connection_get_tls (self);
  if (tls == NULL)
    return JS_NULL;
  proto = g_tls_connection_get_negotiated_protocol (tls);
  return (proto != NULL) ? JS_NewString (ctx, proto) : JS_NULL;
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_peer_certificate)
{
  GumQuickResource * self;
  GTlsConnection * tls;
  GTlsCertificate * cert;
  gchar * pem = NULL;
  JSValue res;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  tls = gum_quick_socket_connection_get_tls (self);
  if (tls == NULL)
    return JS_NULL;
  cert = g_tls_connection_get_peer_certificate (tls);
  if (cert == NULL)
    return JS_NULL;
  g_object_get (cert, "certificate-pem", &pem, NULL);
  res = (pem != NULL) ? JS_NewString (ctx, pem) : JS_NULL;
  g_free (pem);
  return res;
}

/* ── Shared address & family helpers ─────────────────────────────────────── */

gboolean
_gum_quick_socket_family_get (JSContext * ctx,
                              JSValue val,
                              GSocketFamily * family)
{
  gboolean success = FALSE;
  const char * str = NULL;
  size_t len = 0;

  if (JS_IsNull (val))
  {
    *family = G_SOCKET_FAMILY_INVALID;
    success = TRUE;
    goto beach;
  }

  if (!JS_IsString (val))
    goto invalid_value;
  str = JS_ToCStringLen (ctx, &len, val);
  if (str == NULL)
    return FALSE;
  if (memchr (str, '\0', len) != NULL)
    goto invalid_value;

  if (strcmp (str, "unix") == 0)
  {
    _gum_quick_throw_literal (ctx,
        "use Os.Unix.Socket for unix domain sockets");
    goto beach;
  }
  else if (strcmp (str, "ipv4") == 0)
    *family = G_SOCKET_FAMILY_IPV4;
  else if (strcmp (str, "ipv6") == 0)
    *family = G_SOCKET_FAMILY_IPV6;
  else
    goto invalid_value;

  success = TRUE;
  goto beach;

invalid_value:
  {
    _gum_quick_throw_literal (ctx, "invalid socket address family");
    goto beach;
  }
beach:
  {
    JS_FreeCString (ctx, str);
    return success;
  }
}

JSValue
_gum_quick_gsocket_address_to_js (JSContext * ctx,
                                  GSocketAddress * addr,
                                  GumQuickCore * core)
{
  GumQuickSocket * parent;

  if (G_IS_INET_SOCKET_ADDRESS (addr))
  {
    GInetSocketAddress * iaddr = G_INET_SOCKET_ADDRESS (addr);
    gchar * ip = g_inet_address_to_string (
        g_inet_socket_address_get_address (iaddr));
    JSValue obj = JS_NewObject (ctx);
    JSValue ip_val;

    if (JS_IsException (obj))
    {
      g_free (ip);
      return JS_EXCEPTION;
    }

    ip_val = JS_NewString (ctx, ip != NULL ? ip : "");
    g_free (ip);
    if (JS_IsException (ip_val) ||
        JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, ip),
            ip_val, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, port),
            JS_NewInt32 (ctx, g_inet_socket_address_get_port (iaddr)),
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, obj);
      return JS_EXCEPTION;
    }

    if (g_socket_address_get_family (addr) == G_SOCKET_FAMILY_IPV6)
    {
      guint32 scope_id = g_inet_socket_address_get_scope_id (iaddr);
      if (scope_id != 0 &&
          JS_DefinePropertyValueStr (ctx, obj, "scopeId",
              JS_NewUint32 (ctx, scope_id), JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, obj);
        return JS_EXCEPTION;
      }
    }
    return obj;
  }

  parent = _gum_quick_socket_get_module (core);
  if (parent != NULL && parent->unix_ops != NULL)
    return parent->unix_ops->address_to_js (ctx, addr, core);

  return JS_NULL;
}

/* ── Socket.resolve / Socket.reverseResolve ──────────────────────────────── */

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_resolve)
{
  const gchar * host;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gchar * family_str = NULL;
  GResolverNameLookupFlags flags = G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT;
  GumQuickPromise * p;
  JSValue promise;
  GResolver * resolver;

  if (!_gum_quick_args_parse (args, "s|v", &host, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  if (host[0] == '\0')
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "host must not be empty");
  }

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, options_val,
      &cancel);
  if (!_gum_quick_opt_string (ctx, plain_opts, "family", &family_str))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  if (family_str != NULL)
  {
    if (strcmp (family_str, "ipv4") == 0)
      flags = G_RESOLVER_NAME_LOOKUP_FLAGS_IPV4_ONLY;
    else if (strcmp (family_str, "ipv6") == 0)
      flags = G_RESOLVER_NAME_LOOKUP_FLAGS_IPV6_ONLY;
    else
    {
      g_free (family_str);
      _gum_quick_cancel_options_clear (ctx, core, &cancel);
      return _gum_quick_throw_literal (ctx,
          "invalid family (expected 'ipv4' or 'ipv6')");
    }
    g_free (family_str);
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  resolver = g_resolver_get_default ();
  g_resolver_lookup_by_name_with_flags_async (resolver, host, flags,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_resolve_finish, p);
  g_object_unref (resolver);

  return promise;
}

static JSValue
gum_quick_resolve_build (JSContext * ctx,
                         GumQuickCore * core,
                         gpointer user_data)
{
  GList ** addrs_slot = user_data;
  GList * addrs = *addrs_slot;
  JSValue arr = JS_NewArray (ctx);
  guint32 idx = 0;

  (void) core;
  if (JS_IsException (arr))
    return JS_EXCEPTION;

  for (GList * cur = addrs; cur != NULL; cur = cur->next)
  {
    gchar * ip = g_inet_address_to_string (G_INET_ADDRESS (cur->data));
    JSValue s = JS_NewString (ctx, ip != NULL ? ip : "");
    g_free (ip);
    if (JS_IsException (s) ||
        JS_DefinePropertyValueUint32 (ctx, arr, idx++, s, JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, arr);
      return JS_EXCEPTION;
    }
  }
  return arr;
}

static void
gum_quick_resolve_finish (GObject * source,
                          GAsyncResult * result,
                          GumQuickPromise * p)
{
  GList * addrs;
  GError * error = NULL;

  addrs = g_resolver_lookup_by_name_with_flags_finish (G_RESOLVER (source),
      result, &error);
  if (error != NULL)
  {
    if (addrs != NULL)
      g_resolver_free_addresses (addrs);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_resolve_build, &addrs);
  if (addrs != NULL)
    g_resolver_free_addresses (addrs);
  gum_quick_promise_unref (p);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_reverse_resolve)
{
  const gchar * ip;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GInetAddress * addr;
  GumQuickPromise * p;
  JSValue promise;
  GResolver * resolver;

  if (!_gum_quick_args_parse (args, "s|v", &ip, &options_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;

  addr = g_inet_address_new_from_string (ip);
  if (addr == NULL)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw (ctx, "invalid IP address '%s'", ip);
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_object_unref (addr);
    return JS_EXCEPTION;
  }

  resolver = g_resolver_get_default ();
  g_resolver_lookup_by_address_async (resolver, addr,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_reverse_resolve_finish, p);
  g_object_unref (resolver);
  g_object_unref (addr);

  return promise;
}

static JSValue
gum_quick_reverse_resolve_build (JSContext * ctx,
                                 GumQuickCore * core,
                                 gpointer user_data)
{
  const gchar * hostname = user_data;
  (void) core;
  return JS_NewString (ctx, hostname);
}

static void
gum_quick_reverse_resolve_finish (GObject * source,
                                  GAsyncResult * result,
                                  GumQuickPromise * p)
{
  gchar * hostname;
  GError * error = NULL;

  hostname = g_resolver_lookup_by_address_finish (G_RESOLVER (source), result,
      &error);
  if (hostname == NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_promise_complete_in_scope (p, gum_quick_reverse_resolve_build,
      hostname);
  g_free (hostname);
  gum_quick_promise_unref (p);
}
