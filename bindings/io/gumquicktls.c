/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Pure-GIO TLS configuration and certificate verification (zero OpenSSL link dep)
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <string.h>

/*
 * In-memory GTlsDatabase backed strictly by caller-supplied CA certificates so
 * inline tls.ca replaces (rather than supplements) the OS system trust store.
 */
#define GUM_TYPE_QUICK_MEMORY_TLS_DATABASE \
    (gum_quick_memory_tls_database_get_type ())
G_DECLARE_FINAL_TYPE (GumQuickMemoryTlsDatabase, gum_quick_memory_tls_database,
    GUM, QUICK_MEMORY_TLS_DATABASE, GTlsDatabase)

struct _GumQuickMemoryTlsDatabase
{
  GTlsDatabase parent_instance;
  GList * ca_certs;
};

G_DEFINE_TYPE (GumQuickMemoryTlsDatabase, gum_quick_memory_tls_database,
    G_TYPE_TLS_DATABASE)

static void
gum_quick_memory_tls_database_finalize (GObject * object)
{
  GumQuickMemoryTlsDatabase * self = GUM_QUICK_MEMORY_TLS_DATABASE (object);

  g_list_free_full (self->ca_certs, g_object_unref);
  self->ca_certs = NULL;

  G_OBJECT_CLASS (gum_quick_memory_tls_database_parent_class)->finalize (
      object);
}

static GTlsCertificateFlags
gum_quick_memory_tls_database_verify_chain (GTlsDatabase * database,
                                            GTlsCertificate * chain,
                                            const gchar * purpose,
                                            GSocketConnectable * identity,
                                            GTlsInteraction * interaction,
                                            GTlsDatabaseVerifyFlags flags,
                                            GCancellable * cancellable,
                                            GError ** error)
{
  GumQuickMemoryTlsDatabase * self = GUM_QUICK_MEMORY_TLS_DATABASE (database);
  GTlsCertificateFlags best_errors = G_TLS_CERTIFICATE_UNKNOWN_CA;
  gboolean matched_issuer = FALSE;

  (void) purpose;
  (void) interaction;
  (void) flags;

  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return G_TLS_CERTIFICATE_GENERIC_ERROR;

  for (GList * l = self->ca_certs; l != NULL; l = l->next)
  {
    GTlsCertificateFlags errs = g_tls_certificate_verify (chain, identity,
        G_TLS_CERTIFICATE (l->data));
    if (errs == 0)
      return 0;

    if (!matched_issuer && (errs & G_TLS_CERTIFICATE_UNKNOWN_CA) == 0)
    {
      best_errors = errs;
      matched_issuer = TRUE;
    }
    else if (!matched_issuer)
    {
      best_errors = errs;
    }
  }

  return best_errors;
}

static void
gum_quick_memory_tls_database_class_init (
    GumQuickMemoryTlsDatabaseClass * klass)
{
  GObjectClass * object_class = G_OBJECT_CLASS (klass);
  GTlsDatabaseClass * db_class = G_TLS_DATABASE_CLASS (klass);

  object_class->finalize = gum_quick_memory_tls_database_finalize;
  db_class->verify_chain = gum_quick_memory_tls_database_verify_chain;
}

static void
gum_quick_memory_tls_database_init (GumQuickMemoryTlsDatabase * self)
{
  self->ca_certs = NULL;
}

static GTlsDatabase *
gum_quick_memory_tls_database_new (GList * ca_certs)
{
  GumQuickMemoryTlsDatabase * db = g_object_new (
      GUM_TYPE_QUICK_MEMORY_TLS_DATABASE, NULL);
  db->ca_certs = ca_certs;
  return G_TLS_DATABASE (db);
}

GumQuickTlsConfig *
_gum_quick_tls_config_ref (GumQuickTlsConfig * cfg)
{
  if (cfg != NULL)
    g_atomic_int_inc (&cfg->ref_count);
  return cfg;
}

void
_gum_quick_tls_config_unref (GumQuickTlsConfig * cfg)
{
  if (cfg == NULL || !g_atomic_int_dec_and_test (&cfg->ref_count))
    return;

  g_free (cfg->server_name);
  g_clear_object (&cfg->certificate);
  g_clear_object (&cfg->ca_database);
  g_free (cfg);
}

void
_gum_quick_tls_config_closure_unref (gpointer data,
                                     GClosure * closure)
{
  (void) closure;
  _gum_quick_tls_config_unref (data);
}

static gboolean
gum_tls_parse_ca_pem_list (const gchar * pem,
                           GList ** out_list,
                           GError ** error)
{
  const gchar * cursor = pem;
  const gchar * begin_marker = "-----BEGIN CERTIFICATE-----";
  const gchar * end_marker = "-----END CERTIFICATE-----";
  GList * list = NULL;

  while ((cursor = strstr (cursor, begin_marker)) != NULL)
  {
    const gchar * end = strstr (cursor, end_marker);
    GTlsCertificate * cert;
    gsize block_len;

    if (end == NULL)
    {
      g_list_free_full (list, g_object_unref);
      g_set_error_literal (error, G_TLS_ERROR, G_TLS_ERROR_BAD_CERTIFICATE,
          "unterminated PEM certificate block in tls.ca");
      return FALSE;
    }

    block_len = (gsize) (end + strlen (end_marker) - cursor);
    cert = g_tls_certificate_new_from_pem (cursor, (gssize) block_len, error);
    if (cert == NULL)
    {
      g_list_free_full (list, g_object_unref);
      return FALSE;
    }
    list = g_list_prepend (list, cert);
    cursor = end + strlen (end_marker);
  }

  if (list == NULL)
  {
    g_set_error_literal (error, G_TLS_ERROR, G_TLS_ERROR_BAD_CERTIFICATE,
        "no PEM certificate blocks found in tls.ca");
    return FALSE;
  }

  *out_list = g_list_reverse (list);
  return TRUE;
}

static gboolean
gum_tls_read_opt_string (JSContext * ctx,
                         JSValueConst obj,
                         const gchar * prop,
                         gchar ** out_str)
{
  JSValue v = JS_GetPropertyStr (ctx, obj, prop);
  const char * s;
  size_t len = 0;

  *out_str = NULL;
  if (JS_IsException (v))
    return FALSE;
  if (JS_IsUndefined (v) || JS_IsNull (v))
  {
    JS_FreeValue (ctx, v);
    return TRUE;
  }
  if (!JS_IsString (v))
  {
    JS_FreeValue (ctx, v);
    JS_ThrowTypeError (ctx, "tls.%s must be a string", prop);
    return FALSE;
  }

  s = JS_ToCStringLen (ctx, &len, v);
  JS_FreeValue (ctx, v);
  if (s == NULL)
    return FALSE;
  if (memchr (s, '\0', len) != NULL)
  {
    JS_FreeCString (ctx, s);
    JS_ThrowTypeError (ctx, "tls.%s must not contain embedded NUL bytes", prop);
    return FALSE;
  }
  *out_str = g_strndup (s, len);
  JS_FreeCString (ctx, s);
  return TRUE;
}

static gboolean
gum_tls_load_certificate (const gchar * cert,
                          const gchar * cert_file,
                          const gchar * key,
                          const gchar * key_file,
                          GTlsCertificate ** out_cert,
                          GError ** error)
{
  if (cert_file != NULL)
  {
    if (key_file != NULL)
    {
      *out_cert = g_tls_certificate_new_from_files (cert_file, key_file, error);
    }
    else if (key != NULL)
    {
      gchar * cert_data = NULL;
      gchar * combined;

      if (!g_file_get_contents (cert_file, &cert_data, NULL, error))
        return FALSE;
      combined = g_strconcat (cert_data, "\n", key, NULL);
      g_free (cert_data);
      *out_cert = g_tls_certificate_new_from_pem (combined, -1, error);
      g_free (combined);
    }
    else
    {
      *out_cert = g_tls_certificate_new_from_file (cert_file, error);
    }
    return *out_cert != NULL;
  }

  if (key_file != NULL)
  {
    gchar * key_data = NULL;
    gchar * combined;

    if (!g_file_get_contents (key_file, &key_data, NULL, error))
      return FALSE;
    combined = g_strconcat (cert, "\n", key_data, NULL);
    g_free (key_data);
    *out_cert = g_tls_certificate_new_from_pem (combined, -1, error);
    g_free (combined);
  }
  else if (key != NULL)
  {
    gchar * combined = g_strconcat (cert, "\n", key, NULL);
    *out_cert = g_tls_certificate_new_from_pem (combined, -1, error);
    g_free (combined);
  }
  else
  {
    *out_cert = g_tls_certificate_new_from_pem (cert, -1, error);
  }

  return *out_cert != NULL;
}

gboolean
_gum_quick_tls_config_parse (JSContext * ctx,
                             JSValueConst val,
                             gboolean is_server,
                             GumQuickTlsConfig ** out_config)
{
  GumQuickTlsConfig * cfg = NULL;
  gchar * ca = NULL, * ca_file = NULL;
  gchar * cert = NULL, * cert_file = NULL;
  gchar * key = NULL, * key_file = NULL;
  gchar * auth_mode = NULL;
  GError * error = NULL;
  gboolean ok = FALSE;

  *out_config = NULL;

  if (JS_IsNull (val) || JS_IsUndefined (val))
    return TRUE;

  if (JS_IsBool (val))
  {
    if (JS_ToBool (ctx, val) <= 0)
      return TRUE;
    if (is_server)
    {
      _gum_quick_throw_literal (ctx,
          "TLS server requires an options object with cert/certFile");
      return FALSE;
    }
    cfg = g_new0 (GumQuickTlsConfig, 1);
    cfg->ref_count = 1;
    cfg->enabled = TRUE;
    cfg->reject_unauthorized = TRUE;
    *out_config = cfg;
    return TRUE;
  }

  if (!JS_IsObject (val) || JS_IsArray (val) || JS_IsFunction (ctx, val))
  {
    JS_ThrowTypeError (ctx, "tls option must be a boolean or object");
    return FALSE;
  }

  cfg = g_new0 (GumQuickTlsConfig, 1);
  cfg->ref_count = 1;
  cfg->enabled = TRUE;
  cfg->reject_unauthorized = TRUE;
  cfg->auth_mode = G_TLS_AUTHENTICATION_NONE;

  if (!gum_tls_read_opt_string (ctx, val, "ca", &ca) ||
      !gum_tls_read_opt_string (ctx, val, "caFile", &ca_file) ||
      !gum_tls_read_opt_string (ctx, val, "cert", &cert) ||
      !gum_tls_read_opt_string (ctx, val, "certFile", &cert_file) ||
      !gum_tls_read_opt_string (ctx, val, "key", &key) ||
      !gum_tls_read_opt_string (ctx, val, "keyFile", &key_file) ||
      !gum_tls_read_opt_string (ctx, val, "serverName", &cfg->server_name) ||
      !gum_tls_read_opt_string (ctx, val, "authMode", &auth_mode))
    goto cleanup;

  {
    JSValue rej = JS_GetPropertyStr (ctx, val, "rejectUnauthorized");
    if (JS_IsException (rej))
      goto cleanup;
    if (!JS_IsUndefined (rej) && !JS_IsNull (rej))
    {
      if (!JS_IsBool (rej))
      {
        JS_FreeValue (ctx, rej);
        JS_ThrowTypeError (ctx, "tls.rejectUnauthorized must be a boolean");
        goto cleanup;
      }
      cfg->reject_unauthorized = JS_ToBool (ctx, rej) > 0;
    }
    JS_FreeValue (ctx, rej);
  }

  if (auth_mode != NULL)
  {
    if (strcmp (auth_mode, "none") == 0)
      cfg->auth_mode = G_TLS_AUTHENTICATION_NONE;
    else if (strcmp (auth_mode, "requested") == 0)
      cfg->auth_mode = G_TLS_AUTHENTICATION_REQUESTED;
    else if (strcmp (auth_mode, "required") == 0)
      cfg->auth_mode = G_TLS_AUTHENTICATION_REQUIRED;
    else
    {
      _gum_quick_throw_literal (ctx,
          "tls.authMode must be 'none', 'requested', or 'required'");
      goto cleanup;
    }
  }

  if (cert != NULL && cert_file != NULL)
  {
    _gum_quick_throw_literal (ctx, "cannot specify both tls.cert and tls.certFile");
    goto cleanup;
  }
  if (key != NULL && key_file != NULL)
  {
    _gum_quick_throw_literal (ctx, "cannot specify both tls.key and tls.keyFile");
    goto cleanup;
  }
  if (ca != NULL && ca_file != NULL)
  {
    _gum_quick_throw_literal (ctx, "cannot specify both tls.ca and tls.caFile");
    goto cleanup;
  }
  if ((key != NULL || key_file != NULL) && cert == NULL && cert_file == NULL)
  {
    _gum_quick_throw_literal (ctx,
        "tls.key/tls.keyFile requires tls.cert or tls.certFile");
    goto cleanup;
  }

  if (cert != NULL || cert_file != NULL)
  {
    if (!gum_tls_load_certificate (cert, cert_file, key, key_file,
        &cfg->certificate, &error))
    {
      _gum_quick_throw_error (ctx, &error);
      goto cleanup;
    }
  }
  else if (is_server)
  {
    _gum_quick_throw_literal (ctx,
        "TLS server requires tls.cert or tls.certFile");
    goto cleanup;
  }

  if (ca_file != NULL)
  {
    cfg->ca_database = g_tls_file_database_new (ca_file, &error);
    if (cfg->ca_database == NULL)
    {
      _gum_quick_throw_error (ctx, &error);
      goto cleanup;
    }
  }
  else if (ca != NULL)
  {
    GList * ca_certs = NULL;

    if (!gum_tls_parse_ca_pem_list (ca, &ca_certs, &error))
    {
      _gum_quick_throw_error (ctx, &error);
      goto cleanup;
    }
    cfg->ca_database = gum_quick_memory_tls_database_new (ca_certs);
  }

  *out_config = cfg;
  cfg = NULL;
  ok = TRUE;

cleanup:
  g_free (ca);
  g_free (ca_file);
  g_free (cert);
  g_free (cert_file);
  g_free (key);
  g_free (key_file);
  g_free (auth_mode);
  _gum_quick_tls_config_unref (cfg);
  return ok;
}

static gboolean
gum_quick_tls_accept_all_certificates (GTlsConnection * conn,
                                       GTlsCertificate * peer_cert,
                                       GTlsCertificateFlags errors,
                                       gpointer user_data)
{
  (void) conn;
  (void) peer_cert;
  (void) errors;
  (void) user_data;
  return TRUE;
}

static gboolean
gum_quick_tls_accept_valid_client_certificate (GTlsConnection * conn,
                                               GTlsCertificate * peer_cert,
                                               GTlsCertificateFlags errors,
                                               gpointer user_data)
{
  (void) conn;
  (void) peer_cert;
  (void) user_data;
  return errors == 0;
}

static void
gum_quick_socket_client_on_event (GSocketClient * client,
                                  GSocketClientEvent event,
                                  GSocketConnectable * connectable,
                                  GIOStream * connection,
                                  gpointer user_data)
{
  GumQuickTlsConfig * cfg = user_data;

  (void) client;
  (void) connectable;

  if (event != G_SOCKET_CLIENT_TLS_HANDSHAKING ||
      !G_IS_TLS_CLIENT_CONNECTION (connection))
    return;

  GTlsClientConnection * tls_client = G_TLS_CLIENT_CONNECTION (connection);
  GTlsConnection * tls_conn = G_TLS_CONNECTION (connection);

  if (cfg->server_name != NULL)
  {
    GSocketConnectable * id = g_network_address_new (cfg->server_name, 0);
    g_tls_client_connection_set_server_identity (tls_client, id);
    g_object_unref (id);
  }
  if (cfg->certificate != NULL)
    g_tls_connection_set_certificate (tls_conn, cfg->certificate);
  if (cfg->ca_database != NULL)
    g_tls_connection_set_database (tls_conn, cfg->ca_database);
  if (!cfg->reject_unauthorized)
  {
    g_tls_client_connection_set_validation_flags (tls_client, 0);
    g_signal_connect (tls_conn, "accept-certificate",
        G_CALLBACK (gum_quick_tls_accept_all_certificates), NULL);
  }
}

void
_gum_quick_tls_configure_client (GSocketClient * client,
                                 GumQuickTlsConfig * cfg)
{
  if (!cfg->reject_unauthorized)
    g_socket_client_set_tls_validation_flags (client, 0);

  g_signal_connect_data (client, "event",
      G_CALLBACK (gum_quick_socket_client_on_event),
      _gum_quick_tls_config_ref (cfg),
      _gum_quick_tls_config_closure_unref, 0);
}

GIOStream *
_gum_quick_tls_wrap_server_connection (GSocketConnection * tcp_conn,
                                       GumQuickTlsConfig * cfg,
                                       GError ** error)
{
  GIOStream * tls_conn;

  tls_conn = g_tls_server_connection_new (G_IO_STREAM (tcp_conn),
      cfg->certificate, error);
  if (tls_conn == NULL)
    return NULL;

  g_object_set (tls_conn,
      "authentication-mode", cfg->auth_mode,
      NULL);
  if (cfg->ca_database != NULL)
  {
    g_tls_connection_set_database (G_TLS_CONNECTION (tls_conn),
        cfg->ca_database);
  }
  if (!cfg->reject_unauthorized)
  {
    g_signal_connect (tls_conn, "accept-certificate",
        G_CALLBACK (gum_quick_tls_accept_all_certificates), NULL);
  }
  else if (cfg->auth_mode != G_TLS_AUTHENTICATION_NONE)
  {
    /* GIO GTlsServerConnection always emits accept-certificate (even when
     * errors == 0) and rejects peer certs unless a handler returns TRUE. */
    g_signal_connect (tls_conn, "accept-certificate",
        G_CALLBACK (gum_quick_tls_accept_valid_client_certificate), NULL);
  }

  return tls_conn;
}
