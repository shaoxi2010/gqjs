/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_SOCKET_H__
#define __GUM_QUICK_SOCKET_H__

#include "gumquickstream.h"

#include <gio/gunixsocketaddress.h>

G_BEGIN_DECLS

typedef struct _GumQuickSocket GumQuickSocket;
typedef struct _GumQuickTlsConfig GumQuickTlsConfig;

struct _GumQuickSocket
{
  GumQuickStream * stream;
  GumQuickCore * core;

  GumQuickObjectManager objects;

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
  GTlsCertificate * certificate;
  GTlsDatabase * ca_database;
};

G_GNUC_INTERNAL void _gum_quick_socket_init (GumQuickSocket * self,
    JSValue ns, GumQuickStream * stream, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_socket_flush (GumQuickSocket * self);
G_GNUC_INTERNAL void _gum_quick_socket_dispose (GumQuickSocket * self);
G_GNUC_INTERNAL void _gum_quick_socket_finalize (GumQuickSocket * self);

/* Shared internal helpers across gumquicksocket.c / gumquicktls.c / gumquickdatagram.c */
G_GNUC_INTERNAL GumQuickSocket * _gum_quick_socket_get_module (
    GumQuickCore * core);
G_GNUC_INTERNAL gboolean _gum_quick_socket_family_get (JSContext * ctx,
    JSValue val, GSocketFamily * family);
G_GNUC_INTERNAL gboolean _gum_quick_unix_socket_address_type_get (
    JSContext * ctx, JSValue val, GUnixSocketAddressType * type);
G_GNUC_INTERNAL JSValue _gum_quick_gsocket_address_to_js (JSContext * ctx,
    GSocketAddress * addr, GumQuickCore * core);
G_GNUC_INTERNAL JSValue _gum_quick_socket_wrap_object (JSContext * ctx,
    JSClassID klass, gpointer handle, GumQuickSocket * parent);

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
