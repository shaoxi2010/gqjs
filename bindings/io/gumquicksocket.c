/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <errno.h>
#include <gio/gnetworking.h>
#include <string.h>

typedef struct _GumQuickListenOperation GumQuickListenOperation;
typedef struct _GumQuickConnectOperation GumQuickConnectOperation;
typedef struct _GumQuickResolveOperation GumQuickResolveOperation;
typedef struct _GumQuickReverseResolveOperation
    GumQuickReverseResolveOperation;

typedef struct _GumQuickCloseListenerOperation GumQuickCloseListenerOperation;
typedef struct _GumQuickAcceptOperation GumQuickAcceptOperation;

typedef struct _GumQuickSetNoDelayOperation GumQuickSetNoDelayOperation;

struct _GumQuickListenOperation
{
  GumQuickModuleOperation operation;

  guint16 port;
  gchar * path;
  GSocketAddress * address;
  gint backlog;
  GumQuickTlsConfig * tls;
};

struct _GumQuickConnectOperation
{
  GumQuickModuleOperation operation;

  GSocketClient * client;
  GSocketFamily family;

  gchar * host;
  guint16 port;
  GSocketConnectable * connectable;

  gboolean keep_alive;
  GumQuickTlsConfig * tls;
};

struct _GumQuickResolveOperation
{
  GumQuickModuleOperation operation;

  GResolver * resolver;
  gchar * host;
  GResolverNameLookupFlags flags;
};

struct _GumQuickReverseResolveOperation
{
  GumQuickModuleOperation operation;

  GResolver * resolver;
  GInetAddress * address;
};

struct _GumQuickCloseListenerOperation
{
  GumQuickObjectOperation operation;
};

struct _GumQuickAcceptOperation
{
  GumQuickObjectOperation operation;

  GSocketConnection * tcp_conn;
  GIOStream * tls_conn;
  GumQuickTlsConfig * tls;
};

struct _GumQuickSetNoDelayOperation
{
  GumQuickObjectOperation operation;
  gboolean no_delay;
};

GUMJS_DECLARE_GETTER (gumjs_socket_get_tls_supported)
GUMJS_DECLARE_FUNCTION (gumjs_socket_listen)
static void gum_quick_listen_operation_dispose (GumQuickListenOperation * self);
static void gum_quick_listen_operation_perform (GumQuickListenOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_connect)
static void gum_quick_connect_operation_dispose (
    GumQuickConnectOperation * self);
static void gum_quick_connect_operation_start (GumQuickConnectOperation * self);
static void gum_quick_connect_operation_finish (GSocketClient * client,
    GAsyncResult * result, GumQuickConnectOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_resolve)
static void gum_quick_resolve_operation_dispose (
    GumQuickResolveOperation * self);
static void gum_quick_resolve_operation_start (GumQuickResolveOperation * self);
static void gum_quick_resolve_operation_finish (GObject * source,
    GAsyncResult * result, GumQuickResolveOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_reverse_resolve)
static void gum_quick_reverse_resolve_operation_dispose (
    GumQuickReverseResolveOperation * self);
static void gum_quick_reverse_resolve_operation_start (
    GumQuickReverseResolveOperation * self);
static void gum_quick_reverse_resolve_operation_finish (GObject * source,
    GAsyncResult * result, GumQuickReverseResolveOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_get_type)
GUMJS_DECLARE_FUNCTION (gumjs_socket_get_local_address)
GUMJS_DECLARE_FUNCTION (gumjs_socket_get_peer_address)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_socket_listener_construct)
GUMJS_DECLARE_FUNCTION (gumjs_socket_listener_close)
static void gum_quick_close_listener_operation_perform (
    GumQuickCloseListenerOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_listener_accept)
static void gum_quick_accept_operation_dispose (GumQuickAcceptOperation * self);
static void gum_quick_accept_operation_start (GumQuickAcceptOperation * self);
static void gum_quick_accept_operation_finish (GSocketListener * listener,
    GAsyncResult * result, GumQuickAcceptOperation * self);
static void gum_quick_accept_handshake_finish (GTlsConnection * tls_conn,
    GAsyncResult * result, GumQuickAcceptOperation * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_socket_connection_construct)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_no_delay)
static void gum_quick_set_no_delay_operation_perform (
    GumQuickSetNoDelayOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_keep_alive)
GUMJS_DECLARE_FUNCTION (gumjs_socket_connection_set_timeout)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_local_address)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_peer_address)
GUMJS_DECLARE_GETTER (gumjs_socket_connection_get_fd)

static JSValue gum_quick_socket_address_new (JSContext * ctx,
    struct sockaddr * addr, socklen_t len, GumQuickCore * core);

static const JSCFunctionListEntry gumjs_socket_entries[] =
{
  JS_CGETSET_DEF ("tlsSupported", gumjs_socket_get_tls_supported, NULL),
  JS_CFUNC_DEF ("_listen", 0, gumjs_socket_listen),
  JS_CFUNC_DEF ("_connect", 0, gumjs_socket_connect),
  JS_CFUNC_DEF ("_resolve", 3, gumjs_socket_resolve),
  JS_CFUNC_DEF ("_reverseResolve", 2, gumjs_socket_reverse_resolve),
  JS_CFUNC_DEF ("type", 0, gumjs_socket_get_type),
  JS_CFUNC_DEF ("localAddress", 0, gumjs_socket_get_local_address),
  JS_CFUNC_DEF ("peerAddress", 0, gumjs_socket_get_peer_address),
};

static const JSClassDef gumjs_socket_listener_def =
{
  .class_name = "SocketListener",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_socket_listener_entries[] =
{
  JS_CFUNC_DEF ("_close", 0, gumjs_socket_listener_close),
  JS_CFUNC_DEF ("_accept", 0, gumjs_socket_listener_accept),
};

static const JSClassDef gumjs_socket_connection_def =
{
  .class_name = "SocketConnection",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_socket_connection_entries[] =
{
  JS_CFUNC_DEF ("_setNoDelay", 0, gumjs_socket_connection_set_no_delay),
  JS_CFUNC_DEF ("setKeepAlive", 1, gumjs_socket_connection_set_keep_alive),
  JS_CFUNC_DEF ("setTimeout", 1, gumjs_socket_connection_set_timeout),
  JS_CGETSET_DEF ("localAddress", gumjs_socket_connection_get_local_address,
      NULL),
  JS_CGETSET_DEF ("peerAddress", gumjs_socket_connection_get_peer_address,
      NULL),
  JS_CGETSET_DEF ("fd", gumjs_socket_connection_get_fd, NULL),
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

  _gum_quick_object_manager_init (&self->objects, self, core);
}

void
_gum_quick_socket_flush (GumQuickSocket * self)
{
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_socket_dispose (GumQuickSocket * self)
{
  _gum_quick_object_manager_free (&self->objects);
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

GUMJS_DEFINE_GETTER (gumjs_socket_get_tls_supported)
{
  GTlsBackend * backend = g_tls_backend_get_default ();
  return JS_NewBool (ctx, backend != NULL &&
      g_tls_backend_supports_tls (backend));
}

/* ── Socket.listen ───────────────────────────────────────────────────────── */

GUMJS_DEFINE_FUNCTION (gumjs_socket_listen)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  GSocketFamily family;
  JSValue family_value;
  const gchar * host;
  guint port;
  GUnixSocketAddressType type;
  JSValue type_val;
  const gchar * path;
  guint backlog;
  JSValue tls_val = JS_NULL;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickTlsConfig * tls_cfg = NULL;
  GSocketAddress * address = NULL;
  GumQuickListenOperation * op;

  if (!_gum_quick_args_parse (args, "V?s?uV?s?uvF|V?", &family_value, &host,
      &port, &type_val, &path, &backlog, &tls_val, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_socket_family_get (ctx, family_value, &family))
    return JS_EXCEPTION;
  if (!_gum_quick_unix_socket_address_type_get (ctx, type_val, &type))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (!_gum_quick_tls_config_parse (ctx, tls_val, TRUE, &tls_cfg))
    return JS_EXCEPTION;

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

  if (family == G_SOCKET_FAMILY_UNIX)
  {
    if (host != NULL)
    {
      _gum_quick_throw_literal (ctx, "unix socket cannot specify host");
      goto fail;
    }
    if (path != NULL)
      address = g_unix_socket_address_new_with_type (path, -1, type);
    else if (type == G_UNIX_SOCKET_ADDRESS_ANONYMOUS)
      address = g_unix_socket_address_new_with_type ("", 0, type);
    else
    {
      _gum_quick_throw_literal (ctx, "unix socket requires path");
      goto fail;
    }
  }
  else if (host != NULL)
  {
    if (path != NULL)
    {
      _gum_quick_throw_literal (ctx, "cannot specify both host and path");
      goto fail;
    }
    address = g_inet_socket_address_new_from_string (host, (guint16) port);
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
  else if (path != NULL)
  {
    if (family != G_SOCKET_FAMILY_INVALID)
    {
      _gum_quick_throw_literal (ctx, "path requires unix family");
      goto fail;
    }
    address = g_unix_socket_address_new_with_type (path, -1, type);
    g_assert (address != NULL);
  }
  else if (family != G_SOCKET_FAMILY_INVALID)
  {
    address = g_inet_socket_address_new_from_string (
        (family == G_SOCKET_FAMILY_IPV4) ? "0.0.0.0" : "::",
        (guint16) port);
    g_assert (address != NULL);
  }

  op = _gum_quick_module_operation_new (GumQuickListenOperation, parent,
      callback, gum_quick_listen_operation_perform,
      gum_quick_listen_operation_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->port = (guint16) port;
  op->path = g_strdup (path);
  op->address = address;
  op->backlog = (gint) backlog;
  op->tls = tls_cfg;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;

fail:
  g_clear_object (&address);
  _gum_quick_tls_config_unref (tls_cfg);
  return JS_EXCEPTION;
}

static void
gum_quick_listen_operation_dispose (GumQuickListenOperation * self)
{
  g_clear_object (&self->address);
  g_free (self->path);
  g_clear_pointer (&self->tls, _gum_quick_tls_config_unref);
}

static void
gum_quick_listen_operation_perform (GumQuickListenOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GSocketListener * listener;
  GSocketAddress * effective_address = NULL;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  if (!g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    listener = g_socket_listener_new ();
    g_socket_listener_set_backlog (listener, self->backlog);

    if (self->address != NULL)
    {
      g_socket_listener_add_address (listener, self->address,
          G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
          &effective_address, &error);
    }
    else
    {
      if (self->port != 0)
      {
        g_socket_listener_add_inet_port (listener, self->port, NULL, &error);
      }
      else
      {
        self->port =
            g_socket_listener_add_any_inet_port (listener, NULL, &error);
      }
    }

    if (error != NULL)
    {
      g_clear_object (&effective_address);
      g_clear_object (&listener);
    }
    else if (self->tls != NULL)
    {
      g_object_set_data_full (G_OBJECT (listener), "gum-tls-config",
          _gum_quick_tls_config_ref (self->tls),
          (GDestroyNotify) _gum_quick_tls_config_unref);
    }
  }
  else
  {
    listener = NULL;
  }

  _gum_quick_scope_enter (&scope, core);

  if (error == NULL)
  {
    GumQuickSocket * parent = op->module;
    JSValue listener_obj = _gum_quick_socket_wrap_object (ctx,
        parent->socket_listener_class, listener, parent);
    gboolean ok = !JS_IsException (listener_obj);

    if (ok && self->path != NULL)
    {
      JSValue path_val = JS_NewString (ctx, self->path);
      ok = !JS_IsException (path_val) &&
          JS_DefinePropertyValue (ctx, listener_obj,
              GUM_QUICK_CORE_ATOM (core, path), path_val, JS_PROP_C_W_E) >= 0;
    }
    else if (ok && effective_address != NULL &&
        G_IS_UNIX_SOCKET_ADDRESS (effective_address))
    {
      GUnixSocketAddress * uaddr = G_UNIX_SOCKET_ADDRESS (effective_address);
      JSValue path_val = JS_NewStringLen (ctx,
          g_unix_socket_address_get_path (uaddr),
          g_unix_socket_address_get_path_len (uaddr));
      ok = !JS_IsException (path_val) &&
          JS_DefinePropertyValue (ctx, listener_obj,
              GUM_QUICK_CORE_ATOM (core, path), path_val, JS_PROP_C_W_E) >= 0;
    }
    else if (ok)
    {
      guint16 port = (effective_address != NULL)
          ? g_inet_socket_address_get_port (
              G_INET_SOCKET_ADDRESS (effective_address))
          : self->port;
      ok = JS_DefinePropertyValue (ctx, listener_obj,
          GUM_QUICK_CORE_ATOM (core, port),
          JS_NewInt32 (ctx, port),
          JS_PROP_C_W_E) >= 0;
    }
    g_clear_object (&effective_address);

    if (ok)
    {
      argv[0] = JS_NULL;
      argv[1] = listener_obj;
    }
    else
    {
      JS_FreeValue (ctx, listener_obj);
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
  }
  else
  {
    g_clear_object (&effective_address);
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);
  JS_FreeValue (ctx, argv[1]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

/* ── Socket.connect ──────────────────────────────────────────────────────── */

GUMJS_DEFINE_FUNCTION (gumjs_socket_connect)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  GSocketFamily family;
  JSValue family_value;
  const gchar * host;
  guint port;
  GUnixSocketAddressType type;
  JSValue type_val;
  const gchar * path;
  JSValue tls_val;
  gboolean keep_alive;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickTlsConfig * tls_cfg = NULL;
  GSocketConnectable * connectable = NULL;
  GumQuickConnectOperation * op;

  if (!_gum_quick_args_parse (args, "V?s?uV?s?vtF|V?", &family_value, &host,
      &port, &type_val, &path, &tls_val, &keep_alive, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_socket_family_get (ctx, family_value, &family))
    return JS_EXCEPTION;
  if (!_gum_quick_unix_socket_address_type_get (ctx, type_val, &type))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (!_gum_quick_tls_config_parse (ctx, tls_val, FALSE, &tls_cfg))
    return JS_EXCEPTION;

  if (port > G_MAXUINT16)
  {
    _gum_quick_throw_literal (ctx, "invalid port");
    goto fail;
  }

  if (path != NULL)
  {
    if (family != G_SOCKET_FAMILY_INVALID && family != G_SOCKET_FAMILY_UNIX)
    {
      _gum_quick_throw_literal (ctx, "path requires unix family");
      goto fail;
    }
    family = G_SOCKET_FAMILY_UNIX;
    connectable = G_SOCKET_CONNECTABLE (g_unix_socket_address_new_with_type (
        path, -1, type));
    g_assert (connectable != NULL);
  }
  else if (family == G_SOCKET_FAMILY_UNIX)
  {
    _gum_quick_throw_literal (ctx, "unix socket requires path");
    goto fail;
  }
  else if (host == NULL || host[0] == '\0')
  {
    _gum_quick_throw_literal (ctx, "target host is required");
    goto fail;
  }

  op = _gum_quick_module_operation_new (GumQuickConnectOperation, parent,
      callback, gum_quick_connect_operation_start,
      gum_quick_connect_operation_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->client = NULL;
  op->family = family;
  op->host = g_strdup (host);
  op->port = (guint16) port;
  op->connectable = connectable;
  op->keep_alive = keep_alive;
  op->tls = tls_cfg;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;

fail:
  g_clear_object (&connectable);
  _gum_quick_tls_config_unref (tls_cfg);
  return JS_EXCEPTION;
}

static void
gum_quick_connect_operation_dispose (GumQuickConnectOperation * self)
{
  g_clear_object (&self->connectable);
  g_free (self->host);
  g_clear_object (&self->client);
  g_clear_pointer (&self->tls, _gum_quick_tls_config_unref);
}

static void
gum_quick_connect_operation_start (GumQuickConnectOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  gboolean use_tls = (self->tls != NULL && self->tls->enabled);

  self->client = g_object_new (G_TYPE_SOCKET_CLIENT,
      "family", self->family,
      "tls", use_tls,
      NULL);

  if (use_tls)
    _gum_quick_tls_configure_client (self->client, self->tls);

  if (self->connectable != NULL)
  {
    g_socket_client_connect_async (self->client, self->connectable,
        op->cancellable,
        (GAsyncReadyCallback) gum_quick_connect_operation_finish,
        self);
  }
  else
  {
    g_socket_client_connect_to_host_async (self->client, self->host, self->port,
        op->cancellable,
        (GAsyncReadyCallback) gum_quick_connect_operation_finish,
        self);
  }
}

static void
gum_quick_connect_operation_finish (GSocketClient * client,
                                    GAsyncResult * result,
                                    GumQuickConnectOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  GSocketConnection * connection;
  GumQuickScope scope;
  JSValue argv[2];

  if (self->connectable != NULL)
  {
    connection = g_socket_client_connect_finish (client, result, &error);
  }
  else
  {
    connection = g_socket_client_connect_to_host_finish (client, result,
        &error);
  }

  if (error == NULL && self->keep_alive)
  {
    GSocket * sock = g_socket_connection_get_socket (connection);
    if (sock != NULL)
      g_socket_set_keepalive (sock, TRUE);
  }

  _gum_quick_scope_enter (&scope, core);

  if (error == NULL)
  {
    GumQuickSocket * parent = op->module;
    JSValue conn_obj = _gum_quick_socket_wrap_object (ctx,
        parent->socket_connection_class, connection, parent);
    if (JS_IsException (conn_obj))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
      argv[1] = conn_obj;
    }
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);
  JS_FreeValue (ctx, argv[1]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

/* ── FD introspection helpers ────────────────────────────────────────────── */

GUMJS_DEFINE_FUNCTION (gumjs_socket_get_type)
{
  const gchar * result = NULL;
  gint sock, type;
  socklen_t len;

  if (!_gum_quick_args_parse (args, "i", &sock))
    return JS_EXCEPTION;

  len = sizeof (gint);
  if (getsockopt (sock, SOL_SOCKET, SO_TYPE, &type, &len) == 0)
  {
    gint family = AF_UNSPEC;
    struct sockaddr_storage addr;

#ifdef SO_DOMAIN
    len = sizeof (family);
    if (getsockopt (sock, SOL_SOCKET, SO_DOMAIN, &family, &len) != 0)
      family = AF_UNSPEC;
#endif
    if (family == AF_UNSPEC)
    {
      len = sizeof (addr);
      if (getsockname (sock, (struct sockaddr *) &addr, &len) == 0)
        family = addr.ss_family;
    }

    switch (family)
    {
      case AF_INET:
        switch (type)
        {
          case SOCK_STREAM: result = "tcp"; break;
          case  SOCK_DGRAM: result = "udp"; break;
        }
        break;
      case AF_INET6:
        switch (type)
        {
          case SOCK_STREAM: result = "tcp6"; break;
          case  SOCK_DGRAM: result = "udp6"; break;
        }
        break;
      case AF_UNIX:
        switch (type)
        {
          case SOCK_STREAM: result = "unix:stream"; break;
          case  SOCK_DGRAM: result = "unix:dgram";  break;
        }
        break;
    }
  }

  return (result != NULL)
      ? JS_NewString (ctx, result)
      : JS_NULL;
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_get_local_address)
{
  gint sock;
  struct sockaddr_storage large_addr;
  struct sockaddr * addr = (struct sockaddr *) &large_addr;
  socklen_t len = sizeof (large_addr);

  if (!_gum_quick_args_parse (args, "i", &sock))
    return JS_EXCEPTION;

  if (getsockname (sock, addr, &len) != 0)
    return JS_NULL;

  return gum_quick_socket_address_new (ctx, addr, len, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_get_peer_address)
{
  gint sock;
  struct sockaddr_storage large_addr;
  struct sockaddr * addr = (struct sockaddr *) &large_addr;
  socklen_t len = sizeof (large_addr);

  if (!_gum_quick_args_parse (args, "i", &sock))
    return JS_EXCEPTION;

  if (getpeername (sock, addr, &len) != 0)
    return JS_NULL;

  return gum_quick_socket_address_new (ctx, addr, len, core);
}

/* ── SocketListener ──────────────────────────────────────────────────────── */

JSValue
_gum_quick_socket_wrap_object (JSContext * ctx,
                               JSClassID klass,
                               gpointer handle,
                               GumQuickSocket * parent)
{
  JSValue wrapper = JS_NewObjectClass (ctx, klass);
  if (JS_IsException (wrapper))
  {
    g_object_unref (handle);
    return JS_EXCEPTION;
  }

  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper, handle);
  return wrapper;
}

static gboolean
gum_quick_socket_listener_get (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->socket_listener_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_socket_listener_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_listener_close)
{
  GumQuickObject * self;
  JSValue callback;
  GumQuickCloseListenerOperation * op;

  if (!gum_quick_socket_listener_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  g_cancellable_cancel (self->cancellable);

  op = _gum_quick_object_operation_new (GumQuickCloseListenerOperation, self,
      callback, gum_quick_close_listener_operation_perform, NULL);
  _gum_quick_object_operation_schedule_when_idle (op, NULL);

  return JS_UNDEFINED;
}

static void
gum_quick_close_listener_operation_perform (
    GumQuickCloseListenerOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickScope scope;

  g_socket_listener_close (op->object->handle);

  _gum_quick_scope_enter (&scope, op->core);
  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 0, NULL);
  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_listener_accept)
{
  GumQuickObject * self;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickAcceptOperation * op;

  if (!gum_quick_socket_listener_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "F|V?", &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  op = _gum_quick_object_operation_new (GumQuickAcceptOperation, self, callback,
      gum_quick_accept_operation_start, gum_quick_accept_operation_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->tcp_conn = NULL;
  op->tls_conn = NULL;
  op->tls = _gum_quick_tls_config_ref (
      g_object_get_data (G_OBJECT (self->handle), "gum-tls-config"));
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_accept_operation_dispose (GumQuickAcceptOperation * self)
{
  g_clear_object (&self->tls_conn);
  g_clear_object (&self->tcp_conn);
  g_clear_pointer (&self->tls, _gum_quick_tls_config_unref);
}

static void
gum_quick_accept_operation_start (GumQuickAcceptOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickObject * listener = op->object;

  g_socket_listener_accept_async (listener->handle, op->cancellable,
      (GAsyncReadyCallback) gum_quick_accept_operation_finish, self);
}

static void
gum_quick_accept_deliver (GumQuickAcceptOperation * self,
                          GSocketConnection * connection,
                          GError ** error)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GumQuickScope scope;
  JSValue argv[2];

  _gum_quick_scope_enter (&scope, core);

  if (*error == NULL)
  {
    GumQuickSocket * parent = _gum_quick_socket_get_module (core);
    JSValue conn_obj = _gum_quick_socket_wrap_object (ctx,
        parent->socket_connection_class, connection, parent);
    if (JS_IsException (conn_obj))
    {
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
    else
    {
      argv[0] = JS_NULL;
      argv[1] = conn_obj;
    }
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, error, core);
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);
  JS_FreeValue (ctx, argv[1]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

static void
gum_quick_accept_operation_finish (GSocketListener * listener,
                                   GAsyncResult * result,
                                   GumQuickAcceptOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GError * error = NULL;
  GSocketConnection * connection;

  connection = g_socket_listener_accept_finish (listener, result, NULL, &error);
  if (error != NULL || self->tls == NULL)
  {
    gum_quick_accept_deliver (self, connection, &error);
    return;
  }

  self->tcp_conn = connection;
  self->tls_conn = _gum_quick_tls_wrap_server_connection (connection,
      self->tls, &error);
  if (self->tls_conn == NULL)
  {
    gum_quick_accept_deliver (self, NULL, &error);
    return;
  }

  g_tls_connection_handshake_async (G_TLS_CONNECTION (self->tls_conn),
      G_PRIORITY_DEFAULT, op->cancellable,
      (GAsyncReadyCallback) gum_quick_accept_handshake_finish, self);
}

static void
gum_quick_accept_handshake_finish (GTlsConnection * tls_conn,
                                   GAsyncResult * result,
                                   GumQuickAcceptOperation * self)
{
  GError * error = NULL;
  GSocketConnection * wrapped = NULL;

  if (g_tls_connection_handshake_finish (tls_conn, result, &error))
  {
    GSocket * sock = g_socket_connection_get_socket (self->tcp_conn);
    wrapped = g_tcp_wrapper_connection_new (self->tls_conn, sock);
  }

  g_clear_object (&self->tls_conn);
  g_clear_object (&self->tcp_conn);

  gum_quick_accept_deliver (self, wrapped, &error);
}

/* ── SocketConnection ────────────────────────────────────────────────────── */

static gboolean
gum_quick_socket_connection_get (JSContext * ctx,
                                 JSValueConst val,
                                 GumQuickCore * core,
                                 GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->socket_connection_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_socket_connection_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_no_delay)
{
  GumQuickObject * self;
  gboolean no_delay;
  JSValue callback;
  GumQuickSetNoDelayOperation * op;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "tF", &no_delay, &callback))
    return JS_EXCEPTION;

  op = _gum_quick_object_operation_new (GumQuickSetNoDelayOperation, self,
      callback, gum_quick_set_no_delay_operation_perform, NULL);
  op->no_delay = no_delay;
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_set_no_delay_operation_perform (GumQuickSetNoDelayOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GSocket * socket;
  GError * error = NULL;
  gboolean success;
  GumQuickScope scope;
  JSValue argv[2];

  if (g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    success = FALSE;
  }
  else
  {
    socket = g_socket_connection_get_socket (op->object->handle);
    if (socket == NULL)
    {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CLOSED,
          "socket connection has no underlying socket");
      success = FALSE;
    }
    else
    {
      success = g_socket_set_option (socket, IPPROTO_TCP, TCP_NODELAY,
          self->no_delay, &error);
    }
  }

  _gum_quick_scope_enter (&scope, core);

  argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
  argv[1] = JS_NewBool (ctx, success);

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_keep_alive)
{
  GumQuickObject * self;
  gboolean enabled = TRUE;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|t", &enabled))
    return JS_EXCEPTION;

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
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_connection_set_timeout)
{
  GumQuickObject * self;
  guint timeout_ms;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &timeout_ms))
    return JS_EXCEPTION;

  sock = g_socket_connection_get_socket (self->handle);
  if (sock == NULL)
    return _gum_quick_throw_literal (ctx,
        "socket connection has no underlying socket");
  g_socket_set_timeout (sock,
      timeout_ms == 0 ? 0 : (guint) (((guint64) timeout_ms + 999) / 1000));
  return JS_UNDEFINED;
}

GUMJS_DEFINE_GETTER (gumjs_socket_connection_get_local_address)
{
  GumQuickObject * self;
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
  GumQuickObject * self;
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
  GumQuickObject * self;
  GSocket * sock;

  if (!gum_quick_socket_connection_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  sock = g_socket_connection_get_socket (self->handle);
  return JS_NewInt32 (ctx, sock != NULL ? g_socket_get_fd (sock) : -1);
}

/* ── Shared address & family helpers ─────────────────────────────────────── */

gboolean
_gum_quick_socket_family_get (JSContext * ctx,
                              JSValue val,
                              GSocketFamily * family)
{
  gboolean success = FALSE;
  const char * str = NULL;

  if (JS_IsNull (val))
  {
    *family = G_SOCKET_FAMILY_INVALID;
    success = TRUE;
    goto beach;
  }

  if (!JS_IsString (val))
    goto invalid_value;
  str = JS_ToCString (ctx, val);
  if (str == NULL)
    return FALSE;

  if (strcmp (str, "unix") == 0)
    *family = G_SOCKET_FAMILY_UNIX;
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

gboolean
_gum_quick_unix_socket_address_type_get (JSContext * ctx,
                                         JSValue val,
                                         GUnixSocketAddressType * type)
{
  gboolean success = FALSE;
  const char * str = NULL;

  if (JS_IsNull (val))
  {
    *type = G_UNIX_SOCKET_ADDRESS_PATH;
    success = TRUE;
    goto beach;
  }

  if (!JS_IsString (val))
    goto invalid_value;
  str = JS_ToCString (ctx, val);
  if (str == NULL)
    return FALSE;

  if (strcmp (str, "anonymous") == 0)
    *type = G_UNIX_SOCKET_ADDRESS_ANONYMOUS;
  else if (strcmp (str, "path") == 0)
    *type = G_UNIX_SOCKET_ADDRESS_PATH;
  else if (strcmp (str, "abstract") == 0)
    *type = G_UNIX_SOCKET_ADDRESS_ABSTRACT;
  else if (strcmp (str, "abstract-padded") == 0)
    *type = G_UNIX_SOCKET_ADDRESS_ABSTRACT_PADDED;
  else
    goto invalid_value;

  success = TRUE;
  goto beach;

invalid_value:
  {
    _gum_quick_throw_literal (ctx, "invalid UNIX socket address type");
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
    return obj;
  }

  if (G_IS_UNIX_SOCKET_ADDRESS (addr))
  {
    GUnixSocketAddress * uaddr = G_UNIX_SOCKET_ADDRESS (addr);
    JSValue obj = JS_NewObject (ctx);
    JSValue path_val;

    if (JS_IsException (obj))
      return JS_EXCEPTION;

    path_val = JS_NewStringLen (ctx, g_unix_socket_address_get_path (uaddr),
        g_unix_socket_address_get_path_len (uaddr));
    if (JS_IsException (path_val) ||
        JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, path),
            path_val, JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, obj);
      return JS_EXCEPTION;
    }
    return obj;
  }

  return JS_NULL;
}

static JSValue
gum_quick_socket_address_new (JSContext * ctx,
                              struct sockaddr * addr,
                              socklen_t len,
                              GumQuickCore * core)
{
  JSValue obj;

  switch (addr->sa_family)
  {
    case AF_INET:
    {
      struct sockaddr_in * inet_addr = (struct sockaddr_in *) addr;
      gchar ip[INET_ADDRSTRLEN];
      JSValue ip_val;

      if ((gsize) len < sizeof (struct sockaddr_in) ||
          inet_ntop (AF_INET, &inet_addr->sin_addr, ip, sizeof (ip)) == NULL)
        return JS_NULL;

      obj = JS_NewObject (ctx);
      if (JS_IsException (obj))
        return JS_EXCEPTION;
      ip_val = JS_NewString (ctx, ip);
      if (JS_IsException (ip_val) ||
          JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, ip),
              ip_val, JS_PROP_C_W_E) < 0 ||
          JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, port),
              JS_NewInt32 (ctx, GUINT16_FROM_BE (inet_addr->sin_port)),
              JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, obj);
        return JS_EXCEPTION;
      }

      break;
    }
    case AF_INET6:
    {
      struct sockaddr_in6 * inet_addr = (struct sockaddr_in6 *) addr;
      gchar ip[INET6_ADDRSTRLEN];
      JSValue ip_val;

      if ((gsize) len < sizeof (struct sockaddr_in6) ||
          inet_ntop (AF_INET6, &inet_addr->sin6_addr, ip, sizeof (ip)) == NULL)
        return JS_NULL;

      obj = JS_NewObject (ctx);
      if (JS_IsException (obj))
        return JS_EXCEPTION;
      ip_val = JS_NewString (ctx, ip);
      if (JS_IsException (ip_val) ||
          JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, ip),
              ip_val, JS_PROP_C_W_E) < 0 ||
          JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, port),
              JS_NewInt32 (ctx, GUINT16_FROM_BE (inet_addr->sin6_port)),
              JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, obj);
        return JS_EXCEPTION;
      }

      break;
    }
    case AF_UNIX:
    {
      struct sockaddr_un * unix_addr = (struct sockaddr_un *) addr;
      gsize prefix = offsetof (struct sockaddr_un, sun_path);
      JSValue path_val;

      if ((gsize) len > prefix)
      {
        gsize avail = (gsize) len - prefix;
        if (avail > sizeof (unix_addr->sun_path))
          avail = sizeof (unix_addr->sun_path);
        if (unix_addr->sun_path[0] == '\0' && avail > 1)
        {
          /* Linux abstract UNIX socket namespace: exact kernel-reported length */
          path_val = JS_NewStringLen (ctx, unix_addr->sun_path + 1, avail - 1);
        }
        else
        {
          gsize path_len = strnlen (unix_addr->sun_path, avail);
          path_val = JS_NewStringLen (ctx, unix_addr->sun_path, path_len);
        }
      }
      else
      {
        path_val = JS_NewString (ctx, "");
      }

      if (JS_IsException (path_val))
        return JS_EXCEPTION;

      obj = JS_NewObject (ctx);
      if (JS_IsException (obj))
      {
        JS_FreeValue (ctx, path_val);
        return JS_EXCEPTION;
      }

      if (JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, path),
              path_val, JS_PROP_C_W_E) < 0)
      {
        JS_FreeValue (ctx, obj);
        return JS_EXCEPTION;
      }

      break;
    }
    default:
      return JS_NULL;
  }

  return obj;
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_resolve)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  const gchar * host;
  const gchar * family_str = NULL;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GResolverNameLookupFlags flags = G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT;
  GumQuickResolveOperation * op;

  if (!_gum_quick_args_parse (args, "ss?F|V?", &host, &family_str, &callback,
      &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  if (host[0] == '\0')
    return _gum_quick_throw_literal (ctx, "host must not be empty");

  if (family_str != NULL)
  {
    if (strcmp (family_str, "ipv4") == 0)
      flags = G_RESOLVER_NAME_LOOKUP_FLAGS_IPV4_ONLY;
    else if (strcmp (family_str, "ipv6") == 0)
      flags = G_RESOLVER_NAME_LOOKUP_FLAGS_IPV6_ONLY;
    else
      return _gum_quick_throw_literal (ctx,
          "invalid family (expected 'ipv4' or 'ipv6')");
  }

  op = _gum_quick_module_operation_new (GumQuickResolveOperation, parent,
      callback, gum_quick_resolve_operation_start,
      gum_quick_resolve_operation_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->resolver = g_resolver_get_default ();
  op->host = g_strdup (host);
  op->flags = flags;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_resolve_operation_dispose (GumQuickResolveOperation * self)
{
  g_clear_object (&self->resolver);
  g_free (self->host);
}

static void
gum_quick_resolve_operation_start (GumQuickResolveOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);

  g_resolver_lookup_by_name_with_flags_async (self->resolver, self->host,
      self->flags, op->cancellable,
      (GAsyncReadyCallback) gum_quick_resolve_operation_finish, self);
}

static void
gum_quick_resolve_operation_finish (GObject * source,
                                    GAsyncResult * result,
                                    GumQuickResolveOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GList * addrs;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  addrs = g_resolver_lookup_by_name_with_flags_finish (G_RESOLVER (source),
      result, &error);

  _gum_quick_scope_enter (&scope, core);

  if (error == NULL)
  {
    JSValue arr = JS_NewArray (ctx);
    guint32 idx = 0;
    gboolean ok = !JS_IsException (arr);

    for (GList * cur = addrs; ok && cur != NULL; cur = cur->next)
    {
      gchar * ip = g_inet_address_to_string (G_INET_ADDRESS (cur->data));
      JSValue s = JS_NewString (ctx, ip != NULL ? ip : "");
      g_free (ip);
      if (JS_IsException (s) ||
          JS_DefinePropertyValueUint32 (ctx, arr, idx++, s, JS_PROP_C_W_E) < 0)
        ok = FALSE;
    }

    if (ok)
    {
      argv[0] = JS_NULL;
      argv[1] = arr;
    }
    else
    {
      JS_FreeValue (ctx, arr);
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  if (addrs != NULL)
    g_resolver_free_addresses (addrs);

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 2, argv);
  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);
  _gum_quick_module_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_socket_reverse_resolve)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  const gchar * ip;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GInetAddress * addr;
  GumQuickReverseResolveOperation * op;

  if (!_gum_quick_args_parse (args, "sF|V?", &ip, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  addr = g_inet_address_new_from_string (ip);
  if (addr == NULL)
    return _gum_quick_throw (ctx, "invalid IP address '%s'", ip);

  op = _gum_quick_module_operation_new (GumQuickReverseResolveOperation, parent,
      callback, gum_quick_reverse_resolve_operation_start,
      gum_quick_reverse_resolve_operation_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->resolver = g_resolver_get_default ();
  op->address = addr;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_reverse_resolve_operation_dispose (
    GumQuickReverseResolveOperation * self)
{
  g_clear_object (&self->resolver);
  g_clear_object (&self->address);
}

static void
gum_quick_reverse_resolve_operation_start (
    GumQuickReverseResolveOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);

  g_resolver_lookup_by_address_async (self->resolver, self->address,
      op->cancellable,
      (GAsyncReadyCallback) gum_quick_reverse_resolve_operation_finish, self);
}

static void
gum_quick_reverse_resolve_operation_finish (
    GObject * source,
    GAsyncResult * result,
    GumQuickReverseResolveOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  gchar * hostname;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  hostname = g_resolver_lookup_by_address_finish (G_RESOLVER (source), result,
      &error);

  _gum_quick_scope_enter (&scope, core);

  if (hostname != NULL)
  {
    argv[1] = JS_NewString (ctx, hostname);
    g_free (hostname);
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

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 2, argv);
  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);
  _gum_quick_module_operation_finish (op);
}
