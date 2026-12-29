/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Asynchronous UDP and Unix datagram sockets (DatagramSocket / Socket.bind)
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <string.h>

#define GUM_DATAGRAM_DEFAULT_MAX_SIZE 65536

typedef struct _GumQuickDatagramSendData GumQuickDatagramSendData;
typedef struct _GumQuickDatagramReceiveData GumQuickDatagramReceiveData;

struct _GumQuickDatagramSendData
{
  GBytes * bytes;
  GSocketAddress * target;
  gchar * host;
  guint16 port;
  GSource * source;
};

struct _GumQuickDatagramReceiveData
{
  guint8 * buffer;
  gsize buffer_size;
  GSource * source;
};

GUMJS_DECLARE_FUNCTION (gumjs_socket_bind)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_datagram_socket_construct)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_local_address)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_port)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_path)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_fd)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_close)
static gboolean gum_quick_datagram_close_sync (gpointer handle,
    GError ** error);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_send)
static void gum_quick_datagram_send_data_free (gpointer ptr);
static void gum_quick_datagram_send_resolve_finish (GResolver * resolver,
    GAsyncResult * result, GumQuickPromise * p);
static void gum_quick_datagram_send_try_now (GumQuickPromise * p);
static gboolean gum_quick_datagram_send_on_ready (GSocket * socket,
    GIOCondition condition, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_receive)
static void gum_quick_datagram_receive_data_free (gpointer ptr);
static gboolean gum_quick_datagram_receive_on_ready (GSocket * socket,
    GIOCondition condition, GumQuickPromise * p);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_broadcast)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_multicast_ttl)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_multicast_loopback)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_join_multicast_group)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_leave_multicast_group)

static const GumQuickResourceOps gum_quick_datagram_ops =
{
  .close_sync = gum_quick_datagram_close_sync,
  .destroy = g_object_unref,
};

static const JSClassDef gumjs_datagram_socket_def =
{
  .class_name = "DatagramSocket",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_datagram_socket_entries[] =
{
  JS_CGETSET_DEF ("localAddress", gumjs_datagram_socket_get_local_address,
      NULL),
  JS_CGETSET_DEF ("port", gumjs_datagram_socket_get_port, NULL),
  JS_CGETSET_DEF ("path", gumjs_datagram_socket_get_path, NULL),
  JS_CGETSET_DEF ("fd", gumjs_datagram_socket_get_fd, NULL),
  JS_CFUNC_DEF ("close", 0, gumjs_datagram_socket_close),
  JS_CFUNC_DEF ("send", 2, gumjs_datagram_socket_send),
  JS_CFUNC_DEF ("receive", 0, gumjs_datagram_socket_receive),
  JS_CFUNC_DEF ("setBroadcast", 1, gumjs_datagram_socket_set_broadcast),
  JS_CFUNC_DEF ("setMulticastTtl", 1, gumjs_datagram_socket_set_multicast_ttl),
  JS_CFUNC_DEF ("setMulticastLoopback", 1,
      gumjs_datagram_socket_set_multicast_loopback),
  JS_CFUNC_DEF ("joinMulticastGroup", 2,
      gumjs_datagram_socket_join_multicast_group),
  JS_CFUNC_DEF ("leaveMulticastGroup", 2,
      gumjs_datagram_socket_leave_multicast_group),
};

void
_gum_quick_datagram_init (GumQuickSocket * self,
                          JSValue ns,
                          JSValue socket_obj,
                          GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  JS_DefinePropertyValueStr (ctx, socket_obj, "bind",
      JS_NewCFunction (ctx, gumjs_socket_bind, "bind", 0), JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_datagram_socket_def, core,
      &self->datagram_socket_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_datagram_socket_construct,
      gumjs_datagram_socket_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_datagram_socket_entries,
      G_N_ELEMENTS (gumjs_datagram_socket_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_datagram_socket_def.class_name,
      ctor, JS_PROP_C_W_E);
}

/* ── Socket.bind ─────────────────────────────────────────────────────────── */

JSValue
_gum_quick_datagram_bind_perform (GumQuickSocket * parent,
                                  GSocketFamily family,
                                  GSocketAddress * address,
                                  gboolean reuse_address,
                                  gboolean broadcast,
                                  gboolean multicast_loopback,
                                  gint multicast_ttl)
{
  GumQuickCore * core = parent->core;
  JSContext * ctx = core->ctx;
  GSocket * sock = NULL;
  GError * error = NULL;
  JSValue sock_obj;

  if (core->flushing)
  {
    g_clear_object (&address);
    return _gum_quick_throw_literal (ctx, "VM is unloading");
  }

  sock = g_socket_new (family, G_SOCKET_TYPE_DATAGRAM,
      G_SOCKET_PROTOCOL_DEFAULT, &error);
  if (sock != NULL)
  {
    g_socket_set_blocking (sock, FALSE);
    if (family != G_SOCKET_FAMILY_UNIX)
    {
      g_socket_set_broadcast (sock, broadcast);
      g_socket_set_multicast_loopback (sock, multicast_loopback);
      g_socket_set_multicast_ttl (sock, (guint) multicast_ttl);
    }

    if (!g_socket_bind (sock, address, reuse_address, &error))
      g_clear_object (&sock);
  }
  g_clear_object (&address);

  if (error != NULL)
    return _gum_quick_throw_error (ctx, &error);

  sock_obj = _gum_quick_socket_wrap_resource (ctx,
      parent->datagram_socket_class, sock, &gum_quick_datagram_ops,
      GUM_QUICK_RESOURCE_FLAG_NONE, core);
  if (JS_IsException (sock_obj))
    return JS_EXCEPTION;

  return _gum_quick_promise_resolve (ctx, sock_obj);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_socket_bind)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue options_val = JS_UNDEFINED;
  JSValue signal_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  GSocketFamily family = G_SOCKET_FAMILY_INVALID;
  gchar * host = NULL;
  guint port = 0;
  gboolean reuse_address = TRUE;
  gboolean broadcast = FALSE;
  gboolean multicast_loopback = TRUE;
  guint multicast_ttl = 1;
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
      !_gum_quick_opt_bool (ctx, plain_opts, "reuseAddress", &reuse_address) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "broadcast", &broadcast) ||
      !_gum_quick_opt_bool (ctx, plain_opts, "multicastLoopback",
          &multicast_loopback) ||
      !_gum_quick_socket_opt_uint (ctx, plain_opts, "multicastTtl",
          &multicast_ttl))
    goto fail;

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
  if (multicast_ttl > GUM_DATAGRAM_MAX_MULTICAST_TTL)
  {
    _gum_quick_throw_literal (ctx, "multicastTtl must be in [0, 255]");
    goto fail;
  }

  if (host != NULL)
  {
    GSocketFamily addr_family;

    address = g_inet_socket_address_new_from_string (host, (guint16) port);
    if (address == NULL)
    {
      _gum_quick_throw_literal (ctx, "invalid host");
      goto fail;
    }
    addr_family = g_socket_address_get_family (address);
    if (family == G_SOCKET_FAMILY_INVALID)
    {
      family = addr_family;
    }
    else if (addr_family != family)
    {
      _gum_quick_throw_literal (ctx, "host does not match socket family");
      goto fail;
    }
  }
  else
  {
    if (family == G_SOCKET_FAMILY_INVALID)
      family = G_SOCKET_FAMILY_IPV4;
    address = g_inet_socket_address_new_from_string (
        (family == G_SOCKET_FAMILY_IPV6) ? "::" : "0.0.0.0", (guint16) port);
    g_assert (address != NULL);
  }

  g_free (host);
  JS_FreeValue (ctx, signal_val);

  return _gum_quick_datagram_bind_perform (parent, family, address,
      reuse_address, broadcast, multicast_loopback, (gint) multicast_ttl);

fail:
  g_free (host);
  g_clear_object (&address);
  JS_FreeValue (ctx, signal_val);
  return JS_EXCEPTION;
}

/* ── DatagramSocket ──────────────────────────────────────────────────────── */

static gboolean
gum_quick_datagram_socket_get (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->datagram_socket_class, core,
      (gpointer *) resource);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_datagram_socket_construct)
{
  return _gum_quick_throw_literal (ctx, "use Socket.bind()");
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_local_address)
{
  GumQuickResource * self;
  GSocketAddress * addr;
  JSValue res;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  addr = g_socket_get_local_address (G_SOCKET (self->handle), NULL);
  if (addr == NULL)
    return JS_NULL;
  res = _gum_quick_gsocket_address_to_js (ctx, addr, core);
  g_object_unref (addr);
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_port)
{
  GumQuickResource * self;
  GSocketAddress * addr;
  JSValue res = JS_NULL;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  addr = g_socket_get_local_address (G_SOCKET (self->handle), NULL);
  if (addr != NULL)
  {
    if (G_IS_INET_SOCKET_ADDRESS (addr))
    {
      res = JS_NewInt32 (ctx,
          g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (addr)));
    }
    g_object_unref (addr);
  }
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_path)
{
  GumQuickResource * self;
  GumQuickSocket * parent;
  GSocketAddress * addr;
  JSValue res = JS_NULL;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  parent = _gum_quick_socket_get_module (core);
  addr = g_socket_get_local_address (G_SOCKET (self->handle), NULL);
  if (addr != NULL)
  {
    if (parent != NULL && parent->unix_ops != NULL)
      res = parent->unix_ops->address_to_path (ctx, addr);
    g_object_unref (addr);
  }
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_fd)
{
  GumQuickResource * self;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  return JS_NewInt32 (ctx, g_socket_get_fd (G_SOCKET (self->handle)));
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_datagram_socket_close)
{
  GumQuickResource * self;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return _gum_quick_resource_close_async (self, ctx, JS_UNDEFINED);
}

static gboolean
gum_quick_datagram_close_sync (gpointer handle,
                               GError ** error)
{
  (void) error;
  g_socket_close (G_SOCKET (handle), NULL);
  return TRUE;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_datagram_socket_send)
{
  GumQuickResource * self;
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  GBytes * bytes = NULL;
  gchar * host = NULL;
  gchar * path = NULL;
  guint port = 0;
  JSValue type_val = JS_NULL;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel = { JS_UNDEFINED, NULL, FALSE };
  GSocketAddress * target = NULL;
  GSocketFamily sock_family;
  GumQuickPromise * p;
  GumQuickDatagramSendData * data;
  JSValue promise;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (args->count < 2)
    return _gum_quick_throw_literal (ctx, "missing argument");

  if (!_gum_quick_bytes_parse (ctx, args->elements[0], core, &bytes))
    return JS_EXCEPTION;

  if (!JS_IsNull (args->elements[1]) && JS_IsObject (args->elements[1]) &&
      !JS_IsFunction (ctx, args->elements[1]))
  {
    JSValueConst target_obj = args->elements[1];
    JSValue tv;

    if (!_gum_quick_opt_string (ctx, target_obj, "host", &host) ||
        !_gum_quick_socket_opt_uint (ctx, target_obj, "port", &port) ||
        !_gum_quick_opt_string (ctx, target_obj, "path", &path))
      goto fail;

    tv = JS_GetPropertyStr (ctx, target_obj, "type");
    if (JS_IsException (tv))
      goto fail;
    if (!JS_IsUndefined (tv))
      type_val = tv;
    else
      JS_FreeValue (ctx, tv);

    if (args->count > 2)
      options_val = args->elements[2];
  }
  else
  {
    if (!JS_IsNull (args->elements[1]) && !JS_IsUndefined (args->elements[1]))
    {
      const char * s;
      if (!_gum_quick_string_get (ctx, args->elements[1], &s))
        goto fail;
      host = g_strdup (s);
      JS_FreeCString (ctx, s);
    }
    if (args->count > 2 &&
        !JS_IsNull (args->elements[2]) && !JS_IsUndefined (args->elements[2]))
    {
      if (!_gum_quick_uint_get (ctx, args->elements[2], &port))
        goto fail;
    }
    if (args->count > 3)
      options_val = args->elements[3];
  }

  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    goto fail;

  if (port > G_MAXUINT16)
  {
    _gum_quick_throw_literal (ctx, "invalid port");
    goto fail;
  }

  sock_family = g_socket_get_family (G_SOCKET (self->handle));
  if (sock_family == G_SOCKET_FAMILY_UNIX)
  {
    if (parent == NULL || parent->unix_ops == NULL)
    {
      _gum_quick_throw_literal (ctx, "unix sockets are not supported");
      goto fail;
    }
    target = parent->unix_ops->parse_target (ctx, path, type_val);
    if (target == NULL)
      goto fail;
  }
  else
  {
    GInetAddress * inet;

    if (path != NULL)
    {
      _gum_quick_throw_literal (ctx,
          "path target requires unix datagram socket");
      goto fail;
    }
    if (host == NULL || host[0] == '\0')
    {
      _gum_quick_throw_literal (ctx, "target host is required");
      goto fail;
    }
    if (port == 0)
    {
      _gum_quick_throw_literal (ctx, "target port must be in [1, 65535]");
      goto fail;
    }
    inet = g_inet_address_new_from_string (host);
    if (inet != NULL)
    {
      target = g_inet_socket_address_new (inet, (guint16) port);
      g_object_unref (inet);
    }
  }

  JS_FreeValue (ctx, type_val);
  type_val = JS_NULL;
  g_clear_pointer (&path, g_free);

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_clear_pointer (&bytes, g_bytes_unref);
    g_clear_object (&target);
    g_free (host);
    return JS_EXCEPTION;
  }

  data = g_slice_new0 (GumQuickDatagramSendData);
  data->bytes = bytes;
  data->target = target;
  data->host = (target == NULL) ? host : NULL;
  data->port = (guint16) port;
  if (target != NULL)
    g_free (host);
  gum_quick_promise_set_user_data (p, data, gum_quick_datagram_send_data_free);

  if (data->target == NULL)
  {
    GResolver * resolver = g_resolver_get_default ();
    g_resolver_lookup_by_name_async (resolver, data->host,
        gum_quick_promise_get_cancellable (p),
        (GAsyncReadyCallback) gum_quick_datagram_send_resolve_finish, p);
    g_object_unref (resolver);
  }
  else
  {
    gum_quick_datagram_send_try_now (p);
  }

  return promise;

fail:
  JS_FreeValue (ctx, type_val);
  g_clear_pointer (&bytes, g_bytes_unref);
  g_clear_object (&target);
  g_free (host);
  g_free (path);
  _gum_quick_cancel_options_clear (ctx, core, &cancel);
  return JS_EXCEPTION;
}

static void
gum_quick_datagram_send_data_free (gpointer ptr)
{
  GumQuickDatagramSendData * data = ptr;

  if (data->source != NULL)
  {
    g_source_destroy (data->source);
    g_clear_pointer (&data->source, g_source_unref);
  }
  g_clear_pointer (&data->bytes, g_bytes_unref);
  g_clear_object (&data->target);
  g_free (data->host);
  g_slice_free (GumQuickDatagramSendData, data);
}

static void
gum_quick_datagram_send_resolve_finish (GResolver * resolver,
                                        GAsyncResult * result,
                                        GumQuickPromise * p)
{
  GumQuickDatagramSendData * data = gum_quick_promise_get_user_data (p);
  GSocketFamily family = g_socket_get_family (G_SOCKET (p->resource->handle));
  GError * error = NULL;
  GList * addrs = g_resolver_lookup_by_name_finish (resolver, result, &error);
  GInetAddress * chosen = NULL;

  if (error != NULL)
  {
    if (addrs != NULL)
      g_resolver_free_addresses (addrs);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  for (GList * l = addrs; l != NULL; l = l->next)
  {
    GInetAddress * a = G_INET_ADDRESS (l->data);
    if (g_inet_address_get_family (a) == family)
    {
      chosen = a;
      break;
    }
  }

  if (chosen == NULL)
  {
    g_resolver_free_addresses (addrs);
    g_set_error (&error, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND,
        "unable to resolve host '%s' for socket address family", data->host);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  data->target = g_inet_socket_address_new (chosen, data->port);
  g_resolver_free_addresses (addrs);

  gum_quick_datagram_send_try_now (p);
}

static gboolean
gum_quick_datagram_send_attempt (GumQuickPromise * p,
                                 GSocket * sock)
{
  GumQuickDatagramSendData * data = gum_quick_promise_get_user_data (p);
  GCancellable * cancel = gum_quick_promise_get_cancellable (p);
  gsize size = 0;
  gconstpointer buf = g_bytes_get_data (data->bytes, &size);
  GError * error = NULL;
  gssize sent;

  if (g_cancellable_set_error_if_cancelled (cancel, &error))
  {
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return FALSE;
  }

  sent = g_socket_send_to (sock, data->target, buf != NULL ? buf : "", size,
      cancel, &error);
  if (sent < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    g_clear_error (&error);
    return TRUE;
  }

  if (error != NULL)
  {
    _gum_quick_promise_reject_take_error (p, &error);
  }
  else if (p->core != NULL && p->core->ctx != NULL)
  {
    gum_quick_promise_resolve_js (p,
        JS_NewInt64 (p->core->ctx, (int64_t) sent));
  }
  gum_quick_promise_unref (p);
  return FALSE;
}

static void
gum_quick_datagram_send_try_now (GumQuickPromise * p)
{
  GumQuickDatagramSendData * data = gum_quick_promise_get_user_data (p);
  GSocket * sock = G_SOCKET (p->resource->handle);

  if (gum_quick_datagram_send_attempt (p, sock))
  {
    data->source = g_socket_create_source (sock, G_IO_OUT,
        gum_quick_promise_get_cancellable (p));
    g_source_set_callback (data->source,
        G_SOURCE_FUNC (gum_quick_datagram_send_on_ready), p, NULL);
    g_source_attach (data->source, p->core->js_context);
  }
}

static gboolean
gum_quick_datagram_send_on_ready (GSocket * socket,
                                  GIOCondition condition,
                                  GumQuickPromise * p)
{
  (void) condition;
  return gum_quick_datagram_send_attempt (p, socket)
      ? G_SOURCE_CONTINUE
      : G_SOURCE_REMOVE;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_datagram_socket_receive)
{
  GumQuickResource * self;
  gsize max_size = GUM_DATAGRAM_DEFAULT_MAX_SIZE;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  guint8 * buf;
  GumQuickPromise * p;
  GumQuickDatagramReceiveData * data;
  JSValue promise;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (args->count > 0 && !JS_IsUndefined (args->elements[0]))
  {
    if (!_gum_quick_size_get (ctx, args->elements[0], core, &max_size))
      return JS_EXCEPTION;
  }
  if (args->count > 1)
    options_val = args->elements[1];

  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return JS_EXCEPTION;
  if (max_size > (gsize) G_MAXINT32)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "receive buffer size too large");
  }

  buf = g_try_malloc (MAX (max_size, 1));
  if (buf == NULL)
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "out of memory");
  }

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_free (buf);
    return JS_EXCEPTION;
  }

  data = g_slice_new0 (GumQuickDatagramReceiveData);
  data->buffer = buf;
  data->buffer_size = max_size;
  gum_quick_promise_set_user_data (p, data,
      gum_quick_datagram_receive_data_free);

  {
    GSocket * sock = G_SOCKET (self->handle);
    if (gum_quick_datagram_receive_on_ready (sock, G_IO_IN, p) ==
        G_SOURCE_CONTINUE)
    {
      data->source = g_socket_create_source (sock, G_IO_IN,
          gum_quick_promise_get_cancellable (p));
      g_source_set_callback (data->source,
          G_SOURCE_FUNC (gum_quick_datagram_receive_on_ready), p, NULL);
      g_source_attach (data->source, core->js_context);
    }
  }

  return promise;
}

static void
gum_quick_datagram_receive_data_free (gpointer ptr)
{
  GumQuickDatagramReceiveData * data = ptr;

  if (data->source != NULL)
  {
    g_source_destroy (data->source);
    g_clear_pointer (&data->source, g_source_unref);
  }
  g_free (data->buffer);
  g_slice_free (GumQuickDatagramReceiveData, data);
}

static void
gum_quick_datagram_receive_deliver (GumQuickPromise * p,
                                    gssize n,
                                    GSocketAddress * from,
                                    GError ** error)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GumQuickDatagramReceiveData * data = gum_quick_promise_get_user_data (p);
  GumQuickScope scope;
  JSValue res;

  if (*error != NULL)
  {
    g_clear_object (&from);
    _gum_quick_promise_reject_take_error (p, error);
    gum_quick_promise_unref (p);
    return;
  }

  if (ctx == NULL)
  {
    g_clear_object (&from);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);
  res = JS_NewObject (ctx);
  {
    JSValue ab = JS_UNDEFINED;
    JSValue addr = JS_UNDEFINED;
    gboolean ok = !JS_IsException (res);

    if (ok)
    {
      size_t len = (n > 0) ? (size_t) n : 0;
      if (len > 0 && len >= data->buffer_size / 2)
      {
        gpointer stolen = g_steal_pointer (&data->buffer);
        ab = JS_NewArrayBuffer (ctx, stolen, len,
            _gum_quick_array_buffer_free, stolen, FALSE);
        if (JS_IsException (ab))
          g_free (stolen);
      }
      else
      {
        ab = JS_NewArrayBufferCopy (ctx, data->buffer, len);
      }
      ok = !JS_IsException (ab) &&
          JS_DefinePropertyValueStr (ctx, res, "data", ab,
              JS_PROP_C_W_E) >= 0;
    }

    if (ok)
    {
      addr = (from != NULL)
          ? _gum_quick_gsocket_address_to_js (ctx, from, core)
          : JS_NULL;
      ok = !JS_IsException (addr) &&
          JS_DefinePropertyValueStr (ctx, res, "address", addr,
              JS_PROP_C_W_E) >= 0;
    }

    g_clear_object (&from);

    if (ok)
    {
      _gum_quick_scope_leave (&scope);
      gum_quick_promise_resolve_js (p, res);
    }
    else
    {
      JSValue exc = JS_GetException (ctx);
      JS_FreeValue (ctx, res);
      _gum_quick_scope_leave (&scope);
      gum_quick_promise_reject_js (p, exc);
    }
    gum_quick_promise_unref (p);
  }
}

static gboolean
gum_quick_datagram_receive_on_ready (GSocket * socket,
                                     GIOCondition condition,
                                     GumQuickPromise * p)
{
  GumQuickDatagramReceiveData * data = gum_quick_promise_get_user_data (p);
  GCancellable * cancel = gum_quick_promise_get_cancellable (p);
  GSocketAddress * from = NULL;
  GError * error = NULL;
  gssize n;

  (void) condition;

  if (g_cancellable_set_error_if_cancelled (cancel, &error))
  {
    gum_quick_datagram_receive_deliver (p, -1, NULL, &error);
    return G_SOURCE_REMOVE;
  }

  n = g_socket_receive_from (socket, &from, (gchar *) data->buffer,
      data->buffer_size, cancel, &error);
  if (n < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    g_clear_error (&error);
    g_clear_object (&from);
    return G_SOURCE_CONTINUE;
  }

  gum_quick_datagram_receive_deliver (p, n, from, &error);
  return G_SOURCE_REMOVE;
}

static gboolean
gum_quick_datagram_require_inet_open (JSContext * ctx,
                                      GumQuickResource * self,
                                      GSocket * sock)
{
  if (!gum_quick_resource_is_open (self) || g_socket_is_closed (sock))
  {
    _gum_quick_throw_literal (ctx, "socket is closed");
    return FALSE;
  }
  if (g_socket_get_family (sock) == G_SOCKET_FAMILY_UNIX)
  {
    _gum_quick_throw_literal (ctx, "option is not supported on unix sockets");
    return FALSE;
  }
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_broadcast)
{
  GumQuickResource * self;
  GSocket * sock;
  gboolean enabled;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "t", &enabled))
    return JS_EXCEPTION;

  sock = G_SOCKET (self->handle);
  if (!gum_quick_datagram_require_inet_open (ctx, self, sock))
    return JS_EXCEPTION;

  g_socket_set_broadcast (sock, enabled);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_multicast_ttl)
{
  GumQuickResource * self;
  GSocket * sock;
  guint ttl;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &ttl))
    return JS_EXCEPTION;
  if (ttl > GUM_DATAGRAM_MAX_MULTICAST_TTL)
    return _gum_quick_throw_literal (ctx, "multicastTtl must be in [0, 255]");

  sock = G_SOCKET (self->handle);
  if (!gum_quick_datagram_require_inet_open (ctx, self, sock))
    return JS_EXCEPTION;

  g_socket_set_multicast_ttl (sock, ttl);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_multicast_loopback)
{
  GumQuickResource * self;
  GSocket * sock;
  gboolean enabled;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "t", &enabled))
    return JS_EXCEPTION;

  sock = G_SOCKET (self->handle);
  if (!gum_quick_datagram_require_inet_open (ctx, self, sock))
    return JS_EXCEPTION;

  g_socket_set_multicast_loopback (sock, enabled);
  return JS_UNDEFINED;
}

static JSValue
gum_quick_datagram_multicast_op (JSContext * ctx,
                                 JSValueConst this_val,
                                 GumQuickArgs * args,
                                 GumQuickCore * core,
                                 gboolean join)
{
  GumQuickResource * self;
  const gchar * group_str;
  const gchar * iface = NULL;
  GInetAddress * group;
  GError * error = NULL;
  gboolean ok;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|s?", &group_str, &iface))
    return JS_EXCEPTION;
  if (!gum_quick_resource_is_open (self))
    return _gum_quick_throw_literal (ctx, "socket is closed");

  group = g_inet_address_new_from_string (group_str);
  if (group == NULL)
    return _gum_quick_throw (ctx, "invalid multicast group address '%s'",
        group_str);

  ok = join
      ? g_socket_join_multicast_group (G_SOCKET (self->handle), group, FALSE,
          iface, &error)
      : g_socket_leave_multicast_group (G_SOCKET (self->handle), group, FALSE,
          iface, &error);
  g_object_unref (group);

  if (!ok)
    return _gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_join_multicast_group)
{
  return gum_quick_datagram_multicast_op (ctx, this_val, args, core, TRUE);
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_leave_multicast_group)
{
  return gum_quick_datagram_multicast_op (ctx, this_val, args, core, FALSE);
}
