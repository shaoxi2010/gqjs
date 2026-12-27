/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Asynchronous UDP and Unix datagram sockets (DatagramSocket / Socket.bind)
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <gio/gnetworking.h>
#include <string.h>

typedef struct _GumQuickBindOperation GumQuickBindOperation;
typedef struct _GumQuickCloseDatagramOperation GumQuickCloseDatagramOperation;
typedef struct _GumQuickDatagramSendOperation GumQuickDatagramSendOperation;
typedef struct _GumQuickDatagramReceiveOperation
    GumQuickDatagramReceiveOperation;

struct _GumQuickBindOperation
{
  GumQuickModuleOperation operation;

  GSocketFamily family;
  GSocketAddress * address;
  gchar * path;
  gboolean reuse_address;
  gboolean broadcast;
  gboolean multicast_loopback;
  gint multicast_ttl;
};

struct _GumQuickCloseDatagramOperation
{
  GumQuickObjectOperation operation;
};

struct _GumQuickDatagramSendOperation
{
  GumQuickObjectOperation operation;

  GBytes * bytes;
  GSocketAddress * target;
  gchar * host;
  guint16 port;
  GSource * source;
};

struct _GumQuickDatagramReceiveOperation
{
  GumQuickObjectOperation operation;

  guint8 * buffer;
  gsize buffer_size;
  GSource * source;
};

GUMJS_DECLARE_FUNCTION (gumjs_socket_bind)
static void gum_quick_bind_operation_dispose (GumQuickBindOperation * self);
static void gum_quick_bind_operation_perform (GumQuickBindOperation * self);

static JSValue gum_quick_datagram_socket_new (JSContext * ctx,
    GSocket * socket, GumQuickSocket * parent);
GUMJS_DECLARE_CONSTRUCTOR (gumjs_datagram_socket_construct)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_local_address)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_port)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_path)
GUMJS_DECLARE_GETTER (gumjs_datagram_socket_get_fd)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_close)
static void gum_quick_close_datagram_operation_perform (
    GumQuickCloseDatagramOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_send)
static void gum_quick_datagram_send_operation_dispose (
    GumQuickDatagramSendOperation * self);
static void gum_quick_datagram_send_operation_start (
    GumQuickDatagramSendOperation * self);
static void gum_quick_datagram_send_resolve_finish (GResolver * resolver,
    GAsyncResult * result, GumQuickDatagramSendOperation * self);
static void gum_quick_datagram_send_try_now (
    GumQuickDatagramSendOperation * self);
static gboolean gum_quick_datagram_send_on_ready (GSocket * socket,
    GIOCondition condition, GumQuickDatagramSendOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_receive)
static void gum_quick_datagram_receive_operation_dispose (
    GumQuickDatagramReceiveOperation * self);
static void gum_quick_datagram_receive_operation_start (
    GumQuickDatagramReceiveOperation * self);
static gboolean gum_quick_datagram_receive_on_ready (GSocket * socket,
    GIOCondition condition, GumQuickDatagramReceiveOperation * self);
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_broadcast)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_multicast_ttl)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_set_multicast_loopback)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_join_multicast_group)
GUMJS_DECLARE_FUNCTION (gumjs_datagram_socket_leave_multicast_group)

static const JSClassDef gumjs_datagram_socket_def =
{
  .class_name = "DatagramSocket",
};

static const JSCFunctionListEntry gumjs_datagram_socket_entries[] =
{
  JS_CGETSET_DEF ("localAddress", gumjs_datagram_socket_get_local_address,
      NULL),
  JS_CGETSET_DEF ("port", gumjs_datagram_socket_get_port, NULL),
  JS_CGETSET_DEF ("path", gumjs_datagram_socket_get_path, NULL),
  JS_CGETSET_DEF ("fd", gumjs_datagram_socket_get_fd, NULL),
  JS_CFUNC_DEF ("_close", 0, gumjs_datagram_socket_close),
  JS_CFUNC_DEF ("_send", 0, gumjs_datagram_socket_send),
  JS_CFUNC_DEF ("_receive", 0, gumjs_datagram_socket_receive),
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

  JS_DefinePropertyValueStr (ctx, socket_obj, "_bind",
      JS_NewCFunction (ctx, gumjs_socket_bind, "_bind", 0), JS_PROP_C_W_E);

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

GUMJS_DEFINE_FUNCTION (gumjs_socket_bind)
{
  GumQuickSocket * parent = _gum_quick_socket_get_module (core);
  JSValue family_value, type_val;
  GSocketFamily family;
  GUnixSocketAddressType unix_type;
  const gchar * host, * path;
  guint port;
  gboolean reuse_address, broadcast, multicast_loopback;
  guint multicast_ttl;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GSocketAddress * address = NULL;
  GumQuickBindOperation * op;

  if (!_gum_quick_args_parse (args, "V?s?uV?s?tttuF|V?",
      &family_value, &host, &port, &type_val, &path,
      &reuse_address, &broadcast, &multicast_loopback, &multicast_ttl,
      &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_socket_family_get (ctx, family_value, &family))
    return JS_EXCEPTION;
  if (!_gum_quick_unix_socket_address_type_get (ctx, type_val, &unix_type))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  if (port > G_MAXUINT16)
    return _gum_quick_throw_literal (ctx, "invalid port");
  if (multicast_ttl > 255)
    return _gum_quick_throw_literal (ctx, "multicastTtl must be in [0, 255]");

  if (family == G_SOCKET_FAMILY_INVALID)
    family = (path != NULL) ? G_SOCKET_FAMILY_UNIX : G_SOCKET_FAMILY_IPV4;

  if (family == G_SOCKET_FAMILY_UNIX)
  {
    if (host != NULL)
      return _gum_quick_throw_literal (ctx, "unix socket cannot specify host");
    if (path != NULL)
      address = g_unix_socket_address_new_with_type (path, -1, unix_type);
    else if (unix_type == G_UNIX_SOCKET_ADDRESS_ANONYMOUS)
      address = g_unix_socket_address_new_with_type ("", 0, unix_type);
    else
      return _gum_quick_throw_literal (ctx,
          "unix datagram socket requires path");
  }
  else
  {
    const gchar * bind_host;
    if (path != NULL)
      return _gum_quick_throw_literal (ctx, "path requires unix family");
    bind_host = (host != NULL) ? host
        : ((family == G_SOCKET_FAMILY_IPV6) ? "::" : "0.0.0.0");
    address = g_inet_socket_address_new_from_string (bind_host, (guint16) port);
    if (address == NULL)
      return _gum_quick_throw_literal (ctx, "invalid host");
  }

  op = _gum_quick_module_operation_new (GumQuickBindOperation, parent,
      callback, gum_quick_bind_operation_perform,
      gum_quick_bind_operation_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->family = family;
  op->address = address;
  op->path = g_strdup (path);
  op->reuse_address = reuse_address;
  op->broadcast = broadcast;
  op->multicast_loopback = multicast_loopback;
  op->multicast_ttl = (gint) multicast_ttl;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_bind_operation_dispose (GumQuickBindOperation * self)
{
  g_clear_object (&self->address);
  g_free (self->path);
}

static void
gum_quick_bind_operation_perform (GumQuickBindOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GSocket * sock = NULL;
  GError * error = NULL;
  GumQuickScope scope;
  JSValue argv[2];

  if (!g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    sock = g_socket_new (self->family, G_SOCKET_TYPE_DATAGRAM,
        G_SOCKET_PROTOCOL_DEFAULT, &error);
    if (sock != NULL)
    {
      g_socket_set_blocking (sock, FALSE);
      if (self->family != G_SOCKET_FAMILY_UNIX)
      {
        g_socket_set_broadcast (sock, self->broadcast);
        g_socket_set_multicast_loopback (sock, self->multicast_loopback);
        g_socket_set_multicast_ttl (sock, (guint) self->multicast_ttl);
      }

      if (!g_socket_bind (sock, self->address, self->reuse_address, &error))
        g_clear_object (&sock);
    }
  }

  _gum_quick_scope_enter (&scope, core);

  if (error == NULL)
  {
    argv[0] = JS_NULL;
    argv[1] = gum_quick_datagram_socket_new (ctx, sock, op->module);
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

/* ── DatagramSocket ──────────────────────────────────────────────────────── */

static JSValue
gum_quick_datagram_socket_new (JSContext * ctx,
                               GSocket * socket,
                               GumQuickSocket * parent)
{
  JSValue wrapper = JS_NewObjectClass (ctx, parent->datagram_socket_class);
  if (JS_IsException (wrapper))
  {
    g_object_unref (socket);
    return JS_EXCEPTION;
  }

  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper, socket);
  return wrapper;
}

static gboolean
gum_quick_datagram_socket_get (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      _gum_quick_socket_get_module (core)->datagram_socket_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_datagram_socket_construct)
{
  return _gum_quick_throw_literal (ctx, "use Socket.bind()");
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_local_address)
{
  GumQuickObject * self;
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
  GumQuickObject * self;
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
  GumQuickObject * self;
  GSocketAddress * addr;
  JSValue res = JS_NULL;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  addr = g_socket_get_local_address (G_SOCKET (self->handle), NULL);
  if (addr != NULL)
  {
    if (G_IS_UNIX_SOCKET_ADDRESS (addr))
    {
      GUnixSocketAddress * uaddr = G_UNIX_SOCKET_ADDRESS (addr);
      res = JS_NewStringLen (ctx, g_unix_socket_address_get_path (uaddr),
          g_unix_socket_address_get_path_len (uaddr));
    }
    g_object_unref (addr);
  }
  return res;
}

GUMJS_DEFINE_GETTER (gumjs_datagram_socket_get_fd)
{
  GumQuickObject * self;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  return JS_NewInt32 (ctx, g_socket_get_fd (G_SOCKET (self->handle)));
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_close)
{
  GumQuickObject * self;
  JSValue callback;
  GumQuickCloseDatagramOperation * op;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  g_cancellable_cancel (self->cancellable);

  op = _gum_quick_object_operation_new (GumQuickCloseDatagramOperation, self,
      callback, gum_quick_close_datagram_operation_perform, NULL);
  _gum_quick_object_operation_schedule_when_idle (op, NULL);
  return JS_UNDEFINED;
}

static void
gum_quick_close_datagram_operation_perform (
    GumQuickCloseDatagramOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickScope scope;

  g_socket_close (G_SOCKET (op->object->handle), NULL);

  _gum_quick_scope_enter (&scope, op->core);
  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED, 0, NULL);
  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_send)
{
  GumQuickObject * self;
  GBytes * bytes;
  const gchar * host, * path;
  guint port;
  JSValue type_val, callback;
  JSValue cancel_val = JS_NULL;
  GUnixSocketAddressType unix_type;
  GCancellable * user_cancellable = NULL;
  GSocketAddress * target = NULL;
  GSocketFamily sock_family;
  GumQuickDatagramSendOperation * op;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "B~s?uV?s?F|V?", &bytes, &host, &port,
      &type_val, &path, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_unix_socket_address_type_get (ctx, type_val, &unix_type))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;
  if (port > G_MAXUINT16)
    return _gum_quick_throw_literal (ctx, "invalid port");

  sock_family = g_socket_get_family (G_SOCKET (self->handle));
  if (sock_family == G_SOCKET_FAMILY_UNIX)
  {
    if (path == NULL)
      return _gum_quick_throw_literal (ctx,
          "unix datagram socket requires target path");
    target = g_unix_socket_address_new_with_type (path, -1, unix_type);
  }
  else
  {
    GInetAddress * inet;
    if (path != NULL)
      return _gum_quick_throw_literal (ctx,
          "path target requires unix datagram socket");
    if (host == NULL || host[0] == '\0')
      return _gum_quick_throw_literal (ctx, "target host is required");
    if (port == 0)
      return _gum_quick_throw_literal (ctx, "target port must be in [1, 65535]");
    inet = g_inet_address_new_from_string (host);
    if (inet != NULL)
    {
      target = g_inet_socket_address_new (inet, (guint16) port);
      g_object_unref (inet);
    }
  }

  op = _gum_quick_object_operation_new (GumQuickDatagramSendOperation, self,
      callback, gum_quick_datagram_send_operation_start,
      gum_quick_datagram_send_operation_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->bytes = _gum_quick_args_steal_bytes (args, bytes);
  op->target = target;
  op->host = (target == NULL) ? g_strdup (host) : NULL;
  op->port = (guint16) port;
  op->source = NULL;
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_datagram_send_operation_dispose (GumQuickDatagramSendOperation * self)
{
  if (self->source != NULL)
  {
    g_source_destroy (self->source);
    g_clear_pointer (&self->source, g_source_unref);
  }
  g_clear_pointer (&self->bytes, g_bytes_unref);
  g_clear_object (&self->target);
  g_free (self->host);
}

static void
gum_quick_datagram_send_deliver (GumQuickDatagramSendOperation * self,
                                 gssize sent,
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
    argv[0] = JS_NULL;
    argv[1] = JS_NewInt64 (ctx, (gint64) sent);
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
gum_quick_datagram_send_operation_start (GumQuickDatagramSendOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  if (self->target == NULL)
  {
    GResolver * resolver = g_resolver_get_default ();
    GMainContext * js_ctx =
        gum_script_scheduler_get_js_context (op->core->scheduler);
    g_main_context_push_thread_default (js_ctx);
    g_resolver_lookup_by_name_async (resolver, self->host, op->cancellable,
        (GAsyncReadyCallback) gum_quick_datagram_send_resolve_finish, self);
    g_main_context_pop_thread_default (js_ctx);
    g_object_unref (resolver);
    return;
  }

  gum_quick_datagram_send_try_now (self);
}

static void
gum_quick_datagram_send_resolve_finish (GResolver * resolver,
                                        GAsyncResult * result,
                                        GumQuickDatagramSendOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GSocketFamily family = g_socket_get_family (G_SOCKET (op->object->handle));
  GError * error = NULL;
  GList * addrs = g_resolver_lookup_by_name_finish (resolver, result, &error);
  GInetAddress * chosen = NULL;

  if (error != NULL)
  {
    gum_quick_datagram_send_deliver (self, -1, &error);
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
  if (chosen == NULL && addrs != NULL)
    chosen = G_INET_ADDRESS (addrs->data);

  if (chosen == NULL)
  {
    g_resolver_free_addresses (addrs);
    g_set_error (&error, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND,
        "unable to resolve host '%s'", self->host);
    gum_quick_datagram_send_deliver (self, -1, &error);
    return;
  }

  self->target = g_inet_socket_address_new (chosen, self->port);
  g_resolver_free_addresses (addrs);

  gum_quick_datagram_send_try_now (self);
}

static void
gum_quick_datagram_send_try_now (GumQuickDatagramSendOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GSocket * sock = G_SOCKET (op->object->handle);
  gsize size = 0;
  gconstpointer data = g_bytes_get_data (self->bytes, &size);
  GError * error = NULL;
  gssize sent;

  if (g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    gum_quick_datagram_send_deliver (self, -1, &error);
    return;
  }

  sent = g_socket_send_to (sock, self->target, data != NULL ? data : "", size,
      op->cancellable, &error);
  if (sent < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    GMainContext * js_ctx =
        gum_script_scheduler_get_js_context (op->core->scheduler);
    g_clear_error (&error);
    self->source = g_socket_create_source (sock, G_IO_OUT, op->cancellable);
    g_source_set_callback (self->source,
        G_SOURCE_FUNC (gum_quick_datagram_send_on_ready), self, NULL);
    g_source_attach (self->source, js_ctx);
    return;
  }

  gum_quick_datagram_send_deliver (self, sent, &error);
}

static gboolean
gum_quick_datagram_send_on_ready (GSocket * socket,
                                  GIOCondition condition,
                                  GumQuickDatagramSendOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  gsize size = 0;
  gconstpointer data = g_bytes_get_data (self->bytes, &size);
  GError * error = NULL;
  gssize sent;

  (void) condition;

  if (g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    g_clear_pointer (&self->source, g_source_unref);
    gum_quick_datagram_send_deliver (self, -1, &error);
    return G_SOURCE_REMOVE;
  }

  sent = g_socket_send_to (socket, self->target, data != NULL ? data : "", size,
      op->cancellable, &error);
  if (sent < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    g_clear_error (&error);
    return G_SOURCE_CONTINUE;
  }

  g_clear_pointer (&self->source, g_source_unref);
  gum_quick_datagram_send_deliver (self, sent, &error);
  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_receive)
{
  GumQuickObject * self;
  gsize max_size;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  guint8 * buf;
  GumQuickDatagramReceiveOperation * op;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ZF|V?", &max_size, &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  buf = g_try_malloc (MAX (max_size, 1));
  if (buf == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  op = _gum_quick_object_operation_new (GumQuickDatagramReceiveOperation, self,
      callback, gum_quick_datagram_receive_operation_start,
      gum_quick_datagram_receive_operation_dispose);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  op->buffer = buf;
  op->buffer_size = max_size;
  op->source = NULL;
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_datagram_receive_operation_dispose (
    GumQuickDatagramReceiveOperation * self)
{
  if (self->source != NULL)
  {
    g_source_destroy (self->source);
    g_clear_pointer (&self->source, g_source_unref);
  }
  g_free (self->buffer);
}

static void
gum_quick_datagram_receive_deliver (GumQuickDatagramReceiveOperation * self,
                                    gssize n,
                                    GSocketAddress * from,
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
    JSValue res = JS_NewObject (ctx);
    JSValue data = JS_NewArrayBufferCopy (ctx, self->buffer,
        n > 0 ? (size_t) n : 0);
    JSValue addr = (from != NULL)
        ? _gum_quick_gsocket_address_to_js (ctx, from, core)
        : JS_NULL;
    JS_DefinePropertyValueStr (ctx, res, "data", data, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr (ctx, res, "address", addr, JS_PROP_C_W_E);
    argv[0] = JS_NULL;
    argv[1] = res;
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

  g_clear_object (&from);
  _gum_quick_object_operation_finish (op);
}

static void
gum_quick_datagram_receive_operation_start (
    GumQuickDatagramReceiveOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GSocket * sock = G_SOCKET (op->object->handle);
  GMainContext * js_ctx =
      gum_script_scheduler_get_js_context (op->core->scheduler);
  GSocketAddress * from = NULL;
  GError * error = NULL;
  gssize n;

  if (g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    gum_quick_datagram_receive_deliver (self, -1, NULL, &error);
    return;
  }

  n = g_socket_receive_from (sock, &from, (gchar *) self->buffer,
      self->buffer_size, op->cancellable, &error);
  if (n < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    g_clear_error (&error);
    g_clear_object (&from);
    self->source = g_socket_create_source (sock, G_IO_IN, op->cancellable);
    g_source_set_callback (self->source,
        G_SOURCE_FUNC (gum_quick_datagram_receive_on_ready), self, NULL);
    g_source_attach (self->source, js_ctx);
    return;
  }

  gum_quick_datagram_receive_deliver (self, n, from, &error);
}

static gboolean
gum_quick_datagram_receive_on_ready (GSocket * socket,
                                     GIOCondition condition,
                                     GumQuickDatagramReceiveOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GSocketAddress * from = NULL;
  GError * error = NULL;
  gssize n;

  (void) condition;

  if (g_cancellable_set_error_if_cancelled (op->cancellable, &error))
  {
    g_clear_pointer (&self->source, g_source_unref);
    gum_quick_datagram_receive_deliver (self, -1, NULL, &error);
    return G_SOURCE_REMOVE;
  }

  n = g_socket_receive_from (socket, &from, (gchar *) self->buffer,
      self->buffer_size, op->cancellable, &error);
  if (n < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
  {
    g_clear_error (&error);
    g_clear_object (&from);
    return G_SOURCE_CONTINUE;
  }

  g_clear_pointer (&self->source, g_source_unref);
  gum_quick_datagram_receive_deliver (self, n, from, &error);
  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_broadcast)
{
  GumQuickObject * self;
  gboolean enabled;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "t", &enabled))
    return JS_EXCEPTION;

  g_socket_set_broadcast (G_SOCKET (self->handle), enabled);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_multicast_ttl)
{
  GumQuickObject * self;
  guint ttl;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &ttl))
    return JS_EXCEPTION;
  if (ttl > 255)
    return _gum_quick_throw_literal (ctx, "multicastTtl must be in [0, 255]");

  g_socket_set_multicast_ttl (G_SOCKET (self->handle), ttl);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_datagram_socket_set_multicast_loopback)
{
  GumQuickObject * self;
  gboolean enabled;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "t", &enabled))
    return JS_EXCEPTION;

  g_socket_set_multicast_loopback (G_SOCKET (self->handle), enabled);
  return JS_UNDEFINED;
}

static JSValue
gum_quick_datagram_multicast_op (JSContext * ctx,
                                 JSValueConst this_val,
                                 GumQuickArgs * args,
                                 GumQuickCore * core,
                                 gboolean join)
{
  GumQuickObject * self;
  const gchar * group_str;
  const gchar * iface = NULL;
  GInetAddress * group;
  GError * error = NULL;
  gboolean ok;

  if (!gum_quick_datagram_socket_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|s?", &group_str, &iface))
    return JS_EXCEPTION;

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
