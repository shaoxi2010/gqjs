/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_SOCKET_H__
#define __GUM_QUICK_SOCKET_H__

#include "gumquickstream.h"

G_BEGIN_DECLS

typedef struct _GumQuickSocket GumQuickSocket;
typedef struct _GumQuickTlsConfig GumQuickTlsConfig;
typedef struct _GumQuickUnixAddressOps GumQuickUnixAddressOps;

struct _GumQuickUnixAddressOps
{
  JSValue (* address_to_js) (JSContext * ctx, GSocketAddress * addr,
      GumQuickCore * core);
  JSValue (* address_to_path) (JSContext * ctx, GSocketAddress * addr);
  GSocketAddress * (* parse_target) (JSContext * ctx, const gchar * path,
      JSValue type_val);
  gchar * (* get_unlink_path) (GSocketAddress * addr);
};

struct _GumQuickSocket
{
  GumQuickStream * stream;
  GumQuickCore * core;

  const GumQuickUnixAddressOps * unix_ops;

  JSClassID socket_listener_class;
  JSClassID socket_connection_class;
  JSClassID datagram_socket_class;
};

struct _GumQuickTlsConfig
{
  gint ref_count;
  gboolean enabled;
  gboolean reject_unauthorized;
  GTlsAuthenticationMode auth_mode;
  gchar * server_name;
  gchar ** alpn_protocols;
  GTlsCertificate * certificate;
  GTlsDatabase * ca_database;
};

G_GNUC_INTERNAL void _gum_quick_socket_init (GumQuickSocket * self,
    JSValue ns, GumQuickStream * stream, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_socket_flush (GumQuickSocket * self);
G_GNUC_INTERNAL void _gum_quick_socket_dispose (GumQuickSocket * self);
G_GNUC_INTERNAL void _gum_quick_socket_finalize (GumQuickSocket * self);

#define GUM_SOCKET_DEFAULT_BACKLOG     10
#define GUM_DATAGRAM_MAX_MULTICAST_TTL 255

/* Shared internal helpers across gumquicksocket.c / gumquicktls.c / gumquickdatagram.c / bindings/os */
G_GNUC_INTERNAL GumQuickSocket * _gum_quick_socket_get_module (
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_socket_set_unix_ops (GumQuickSocket * self,
    const GumQuickUnixAddressOps * ops);
G_GNUC_INTERNAL gboolean _gum_quick_socket_opt_uint (JSContext * ctx,
    JSValueConst obj, const gchar * key, guint * out);
G_GNUC_INTERNAL gboolean _gum_quick_socket_reject_unix_fields (JSContext * ctx,
    JSValueConst opts_val);
G_GNUC_INTERNAL gboolean _gum_quick_socket_parse_family_opt (JSContext * ctx,
    JSValueConst opts_val, GSocketFamily * family);
G_GNUC_INTERNAL gboolean _gum_quick_socket_parse_tls_opt (JSContext * ctx,
    JSValueConst opts_val, gboolean is_server, GumQuickTlsConfig ** out_tls);
G_GNUC_INTERNAL gboolean _gum_quick_socket_family_get (JSContext * ctx,
    JSValue val, GSocketFamily * family);
G_GNUC_INTERNAL JSValue _gum_quick_gsocket_address_to_js (JSContext * ctx,
    GSocketAddress * addr, GumQuickCore * core);
G_GNUC_INTERNAL JSValue _gum_quick_socket_wrap_resource (JSContext * ctx,
    JSClassID klass, gpointer handle, const GumQuickResourceOps * ops,
    guint32 flags, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_socket_unlink_path_destroy (gpointer data);
G_GNUC_INTERNAL JSValue _gum_quick_socket_listen_perform (
    GumQuickSocket * parent, GSocketAddress * address, guint16 port,
    const gchar * path, gint backlog, GumQuickTlsConfig * tls_cfg);
G_GNUC_INTERNAL JSValue _gum_quick_socket_connect_start (
    GumQuickSocket * parent, GSocketFamily family, const gchar * host,
    guint16 port, GSocketConnectable * connectable, gboolean keep_alive,
    GumQuickTlsConfig * tls_cfg, GumQuickAsyncCancel * cancel);
G_GNUC_INTERNAL JSValue _gum_quick_datagram_bind_perform (
    GumQuickSocket * parent, GSocketFamily family, GSocketAddress * address,
    gboolean reuse_address, gboolean broadcast, gboolean multicast_loopback,
    gint multicast_ttl);

/* Pure-GIO TLS helpers (gumquicktls.c) */
G_GNUC_INTERNAL gboolean _gum_quick_tls_config_parse (JSContext * ctx,
    JSValueConst val, gboolean is_server, GumQuickTlsConfig ** out_config);
G_GNUC_INTERNAL GumQuickTlsConfig * _gum_quick_tls_config_ref (
    GumQuickTlsConfig * cfg);
G_GNUC_INTERNAL void _gum_quick_tls_config_unref (GumQuickTlsConfig * cfg);
G_GNUC_INTERNAL void _gum_quick_tls_config_closure_unref (gpointer data,
    GClosure * closure);
G_GNUC_INTERNAL void _gum_quick_tls_configure_client (GSocketClient * client,
    GumQuickTlsConfig * cfg);
G_GNUC_INTERNAL GIOStream * _gum_quick_tls_wrap_server_connection (
    GSocketConnection * tcp_conn, GumQuickTlsConfig * cfg, GError ** error);

/* UDP / Unix DGRAM binding (gumquickdatagram.c) */
G_GNUC_INTERNAL void _gum_quick_datagram_init (GumQuickSocket * self,
    JSValue ns, JSValue socket_obj, GumQuickCore * core);

G_END_DECLS

#endif
