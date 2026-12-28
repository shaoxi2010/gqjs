/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * GumQJS / gqjs — Unix domain socket bindings (Os.Unix.Socket)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickos.h"

#include "gumquickmacros.h"

#ifdef G_OS_UNIX

#include <gio/gnetworking.h>
#include <gio/gunixsocketaddress.h>
#include <stddef.h>
#include <string.h>
#include <sys/un.h>

GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_listen)
GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_connect)
GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_bind)
GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_get_type)
GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_get_local_address)
GUMJS_DECLARE_FUNCTION (gumjs_unix_socket_get_peer_address)

static gboolean gum_quick_unix_socket_address_type_get (JSContext * ctx,
    JSValue val, GUnixSocketAddressType * type);
static GSocketAddress * gum_quick_unix_address_new (JSContext * ctx,
    const gchar * path, GUnixSocketAddressType type, gboolean allow_anonymous,
    const gchar ** out_effective_path);
static JSValue gum_quick_unix_address_to_js (JSContext * ctx,
    GSocketAddress * addr, GumQuickCore * core);
static JSValue gum_quick_unix_address_to_path (JSContext * ctx,
    GSocketAddress * addr);
static GSocketAddress * gum_quick_unix_parse_target (JSContext * ctx,
    const gchar * path, JSValue type_val);
static JSValue gum_quick_inet_addr_to_js (JSContext * ctx, GumQuickCore * core,
    const gchar * ip, guint16 port);
static JSValue gum_quick_sockaddr_to_js (JSContext * ctx,
    struct sockaddr * addr, socklen_t len, GumQuickCore * core);

static const JSCFunctionListEntry gumjs_unix_socket_entries[] =
{
  JS_CFUNC_DEF ("listen", 0, gumjs_unix_socket_listen),
  JS_CFUNC_DEF ("connect", 0, gumjs_unix_socket_connect),
  JS_CFUNC_DEF ("bind", 0, gumjs_unix_socket_bind),
  JS_CFUNC_DEF ("type", 1, gumjs_unix_socket_get_type),
  JS_CFUNC_DEF ("localAddress", 1, gumjs_unix_socket_get_local_address),
  JS_CFUNC_DEF ("peerAddress", 1, gumjs_unix_socket_get_peer_address),
};

static const GumQuickUnixAddressOps gum_quick_unix_address_ops =
{
  .address_to_js = gum_quick_unix_address_to_js,
  .address_to_path = gum_quick_unix_address_to_path,
  .parse_target = gum_quick_unix_parse_target,
};

void
_gum_quick_unix_socket_init (GumQuickOs * self,
                             JSValue unix_obj,
                             GumQuickSocket * socket,
                             GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue sock_obj;

  (void) self;

  _gum_quick_socket_set_unix_ops (socket, &gum_quick_unix_address_ops);

  sock_obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, sock_obj, gumjs_unix_socket_entries,
      G_N_ELEMENTS (gumjs_unix_socket_entries));
  JS_DefinePropertyValueStr (ctx, unix_obj, "Socket", sock_obj, JS_PROP_C_W_E);
}

static gboolean
gum_quick_unix_socket_address_type_get (JSContext * ctx,
                                        JSValue val,
                                        GUnixSocketAddressType * type)
{
  gboolean success = FALSE;
  const char * str = NULL;
  size_t len = 0;

  if (JS_IsNull (val))
  {
    *type = G_UNIX_SOCKET_ADDRESS_PATH;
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

static GSocketAddress *
gum_quick_unix_address_new (JSContext * ctx,
                            const gchar * path,
                            GUnixSocketAddressType type,
                            gboolean allow_anonymous,
                            const gchar ** out_effective_path)
{
  /* Reserve 1 byte for trailing NUL (filesystem) or leading NUL (abstract). */
  const gsize max_path_len = sizeof (((struct sockaddr_un *) 0)->sun_path) - 1;

  if (out_effective_path != NULL)
    *out_effective_path = path;

  if (type == G_UNIX_SOCKET_ADDRESS_ANONYMOUS)
  {
    if (!allow_anonymous)
    {
      _gum_quick_throw_literal (ctx,
          "anonymous unix socket address is only valid for listen/bind");
      return NULL;
    }
    if (path != NULL && path[0] != '\0')
    {
      _gum_quick_throw_literal (ctx,
          "anonymous unix socket must not specify a path");
      return NULL;
    }
    if (out_effective_path != NULL)
      *out_effective_path = NULL;
    return g_unix_socket_address_new_with_type ("", 0, type);
  }

  if (path == NULL || path[0] == '\0')
  {
    _gum_quick_throw_literal (ctx, "unix socket requires non-empty path");
    return NULL;
  }
  if (strlen (path) > max_path_len)
  {
    _gum_quick_throw_literal (ctx, "unix socket path too long");
    return NULL;
  }

  return g_unix_socket_address_new_with_type (path, -1, type);
}

static JSValue
gum_quick_unix_address_to_js (JSContext * ctx,
                              GSocketAddress * addr,
                              GumQuickCore * core)
{
  GUnixSocketAddress * uaddr;
  JSValue obj, path_val;

  if (!G_IS_UNIX_SOCKET_ADDRESS (addr))
    return JS_NULL;

  uaddr = G_UNIX_SOCKET_ADDRESS (addr);
  obj = JS_NewObject (ctx);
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

static JSValue
gum_quick_unix_address_to_path (JSContext * ctx,
                                GSocketAddress * addr)
{
  GUnixSocketAddress * uaddr;

  if (!G_IS_UNIX_SOCKET_ADDRESS (addr))
    return JS_NULL;

  uaddr = G_UNIX_SOCKET_ADDRESS (addr);
  return JS_NewStringLen (ctx, g_unix_socket_address_get_path (uaddr),
      g_unix_socket_address_get_path_len (uaddr));
}

static GSocketAddress *
gum_quick_unix_parse_target (JSContext * ctx,
                             const gchar * path,
                             JSValue type_val)
{
  GUnixSocketAddressType unix_type;

  if (!gum_quick_unix_socket_address_type_get (ctx, type_val, &unix_type))
    return NULL;
  return gum_quick_unix_address_new (ctx, path, unix_type, FALSE, NULL);
}

static gboolean
gum_quick_unix_socket_parse_type_opt (JSContext * ctx,
                                      JSValueConst opts_val,
                                      GUnixSocketAddressType * type)
{
  JSValue v;
  gboolean ok;

  *type = G_UNIX_SOCKET_ADDRESS_PATH;
  if (JS_IsNull (opts_val) || JS_IsUndefined (opts_val))
    return TRUE;

  v = JS_GetPropertyStr (ctx, opts_val, "type");
  if (JS_IsException (v))
    return FALSE;
  if (JS_IsUndefined (v))
  {
    JS_FreeValue (ctx, v);
    return TRUE;
  }
  ok = gum_quick_unix_socket_address_type_get (ctx, v, type);
  JS_FreeValue (ctx, v);
  return ok;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_unix_socket_listen)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValue signal_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  GUnixSocketAddressType type = G_UNIX_SOCKET_ADDRESS_PATH;
  gchar * path = NULL;
  const gchar * effective_path = NULL;
  guint backlog = GUM_SOCKET_DEFAULT_BACKLOG;
  GumQuickTlsConfig * tls_cfg = NULL;
  GSocketAddress * address = NULL;
  JSValue reason = JS_UNDEFINED;
  JSValue result;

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

  if (!gum_quick_unix_socket_parse_type_opt (ctx, plain_opts, &type) ||
      !_gum_quick_opt_string (ctx, plain_opts, "path", &path) ||
      !_gum_quick_socket_opt_uint (ctx, plain_opts, "backlog", &backlog) ||
      !_gum_quick_socket_parse_tls_opt (ctx, plain_opts, TRUE, &tls_cfg))
    goto fail;

  if (_gum_quick_signal_get_abort_reason (ctx, core, signal_val, &reason))
  {
    JS_Throw (ctx, reason);
    goto fail;
  }
  if (JS_HasException (ctx))
    goto fail;

  if (backlog > G_MAXINT)
  {
    _gum_quick_throw_literal (ctx, "invalid backlog");
    goto fail;
  }

  address = gum_quick_unix_address_new (ctx, path, type, TRUE, &effective_path);
  if (address == NULL)
    goto fail;

  JS_FreeValue (ctx, signal_val);
  result = _gum_quick_socket_listen_perform (parent, address, 0, effective_path,
      (gint) backlog, tls_cfg);
  g_free (path);
  return result;

fail:
  g_free (path);
  g_clear_object (&address);
  _gum_quick_tls_config_unref (tls_cfg);
  JS_FreeValue (ctx, signal_val);
  return JS_EXCEPTION;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_unix_socket_connect)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel = { JS_UNDEFINED, NULL, FALSE };
  GUnixSocketAddressType type = G_UNIX_SOCKET_ADDRESS_PATH;
  gchar * path = NULL;
  GumQuickTlsConfig * tls_cfg = NULL;
  GSocketAddress * address = NULL;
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
  if (!gum_quick_unix_socket_parse_type_opt (ctx, plain_opts, &type) ||
      !_gum_quick_opt_string (ctx, plain_opts, "path", &path) ||
      !_gum_quick_socket_parse_tls_opt (ctx, plain_opts, FALSE, &tls_cfg))
    goto fail;

  address = gum_quick_unix_address_new (ctx, path, type, FALSE, NULL);
  if (address == NULL)
    goto fail;

  g_free (path);
  promise = _gum_quick_socket_connect_start (parent, G_SOCKET_FAMILY_UNIX,
      NULL, 0, G_SOCKET_CONNECTABLE (address), FALSE, tls_cfg, &cancel);
  return promise;

fail:
  g_free (path);
  g_clear_object (&address);
  _gum_quick_tls_config_unref (tls_cfg);
  _gum_quick_cancel_options_clear (ctx, core, &cancel);
  return JS_EXCEPTION;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_unix_socket_bind)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValue signal_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  GUnixSocketAddressType unix_type = G_UNIX_SOCKET_ADDRESS_PATH;
  gchar * path = NULL;
  gboolean reuse_address = TRUE;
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

  if (!gum_quick_unix_socket_parse_type_opt (ctx, plain_opts, &unix_type) ||
      !_gum_quick_opt_string (ctx, plain_opts, "path", &path) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "reuseAddress", &reuse_address))
    goto fail;

  if (_gum_quick_signal_get_abort_reason (ctx, core, signal_val, &reason))
  {
    JS_Throw (ctx, reason);
    goto fail;
  }
  if (JS_HasException (ctx))
    goto fail;

  address = gum_quick_unix_address_new (ctx, path, unix_type, TRUE, NULL);
  if (address == NULL)
    goto fail;

  g_free (path);
  JS_FreeValue (ctx, signal_val);

  return _gum_quick_datagram_bind_perform (parent, G_SOCKET_FAMILY_UNIX,
      address, reuse_address, FALSE, FALSE, 1);

fail:
  g_free (path);
  g_clear_object (&address);
  JS_FreeValue (ctx, signal_val);
  return JS_EXCEPTION;
}

/* ── Unix FD socket introspection (type / localAddress / peerAddress) ────── */

static JSValue
gum_quick_inet_addr_to_js (JSContext * ctx,
                           GumQuickCore * core,
                           const gchar * ip,
                           guint16 port)
{
  JSValue obj, ip_val;

  obj = JS_NewObject (ctx);
  if (JS_IsException (obj))
    return JS_EXCEPTION;
  ip_val = JS_NewString (ctx, ip);
  if (JS_IsException (ip_val) ||
      JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, ip),
          ip_val, JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValue (ctx, obj, GUM_QUICK_CORE_ATOM (core, port),
          JS_NewInt32 (ctx, port), JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }
  return obj;
}

static JSValue
gum_quick_sockaddr_to_js (JSContext * ctx,
                          struct sockaddr * addr,
                          socklen_t len,
                          GumQuickCore * core)
{
  JSValue obj;

  if ((gsize) len < offsetof (struct sockaddr, sa_family) + sizeof (addr->sa_family))
    return JS_NULL;

  switch (addr->sa_family)
  {
    case AF_INET:
    {
      struct sockaddr_in * inet_addr = (struct sockaddr_in *) addr;
      gchar ip[INET_ADDRSTRLEN];

      if ((gsize) len < sizeof (struct sockaddr_in) ||
          inet_ntop (AF_INET, &inet_addr->sin_addr, ip, sizeof (ip)) == NULL)
        return JS_NULL;

      return gum_quick_inet_addr_to_js (ctx, core, ip,
          GUINT16_FROM_BE (inet_addr->sin_port));
    }
    case AF_INET6:
    {
      struct sockaddr_in6 * inet_addr = (struct sockaddr_in6 *) addr;
      gchar ip[INET6_ADDRSTRLEN];

      if ((gsize) len < sizeof (struct sockaddr_in6) ||
          inet_ntop (AF_INET6, &inet_addr->sin6_addr, ip, sizeof (ip)) == NULL)
        return JS_NULL;

      return gum_quick_inet_addr_to_js (ctx, core, ip,
          GUINT16_FROM_BE (inet_addr->sin6_port));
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

GUMJS_DEFINE_FUNCTION (gumjs_unix_socket_get_type)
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
      if (getsockname (sock, (struct sockaddr *) &addr, &len) == 0 &&
          (gsize) len >= offsetof (struct sockaddr_storage, ss_family) +
              sizeof (addr.ss_family))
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

GUMJS_DEFINE_FUNCTION (gumjs_unix_socket_get_local_address)
{
  gint sock;
  struct sockaddr_storage large_addr;
  struct sockaddr * addr = (struct sockaddr *) &large_addr;
  socklen_t len = sizeof (large_addr);

  if (!_gum_quick_args_parse (args, "i", &sock))
    return JS_EXCEPTION;

  if (getsockname (sock, addr, &len) != 0)
    return JS_NULL;

  return gum_quick_sockaddr_to_js (ctx, addr, len, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_socket_get_peer_address)
{
  gint sock;
  struct sockaddr_storage large_addr;
  struct sockaddr * addr = (struct sockaddr *) &large_addr;
  socklen_t len = sizeof (large_addr);

  if (!_gum_quick_args_parse (args, "i", &sock))
    return JS_EXCEPTION;

  if (getpeername (sock, addr, &len) != 0)
    return JS_NULL;

  return gum_quick_sockaddr_to_js (ctx, addr, len, core);
}

#endif /* G_OS_UNIX */
