/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Pure-GIO TLS configuration and certificate verification (zero OpenSSL link dep)
 */

#include "gumquicksocket.h"

#include "gumquickmacros.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

static void
gum_tls_clear_free (gchar * secret)
{
  if (secret == NULL)
    return;
  {
    volatile unsigned char * p = (volatile unsigned char *) secret;
    gsize len = strlen (secret);
    while (len-- > 0)
      *p++ = 0;
  }
  g_free (secret);
}

static void
gum_tls_unlink_tmpfile (gpointer data)
{
  gchar * path = data;
  if (path != NULL)
  {
    g_unlink (path);
    g_free (path);
  }
}

/* Load inline PEM CA bundle via pure-GLib/GIO GTlsFileDatabase backed by a
 * private temporary file whose lifetime is bound to the GTlsDatabase object
 * (glib-networking may re-open the anchor path lazily during handshake). */
static GTlsDatabase *
gum_tls_database_new_from_pem (const gchar * pem,
                               GError ** error)
{
  gsize len = strlen (pem);
  gchar * tmp_path = NULL;
  int tfd;
  FILE * fp;
  GTlsDatabase * db = NULL;

  if (strstr (pem, "-----BEGIN CERTIFICATE-----") == NULL &&
      strstr (pem, "-----BEGIN TRUSTED CERTIFICATE-----") == NULL)
  {
    g_set_error_literal (error, G_TLS_ERROR, G_TLS_ERROR_BAD_CERTIFICATE,
        "no PEM certificate blocks found in tls.ca");
    return NULL;
  }

  tfd = g_file_open_tmp ("gqjs-tls-ca-XXXXXX.pem", &tmp_path, error);
  if (tfd < 0)
    return NULL;
  g_close (tfd, NULL);

  fp = g_fopen (tmp_path, "wb");
  if (fp == NULL)
  {
    int saved = errno;
    g_unlink (tmp_path);
    g_free (tmp_path);
    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved),
        "failed to open temporary CA bundle: %s", g_strerror (saved));
    return NULL;
  }
  {
    gboolean write_ok = (len == 0 || fwrite (pem, 1, len, fp) == len);
    int saved = errno;
    if (fclose (fp) != 0 && write_ok)
    {
      write_ok = FALSE;
      saved = errno;
    }
    if (!write_ok)
    {
      g_unlink (tmp_path);
      g_free (tmp_path);
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved),
          "failed to write temporary CA bundle: %s", g_strerror (saved));
      return NULL;
    }
  }

  db = g_tls_file_database_new (tmp_path, error);
  if (db != NULL)
  {
    g_object_set_data_full (G_OBJECT (db), "gum-tls-tmpfile", tmp_path,
        gum_tls_unlink_tmpfile);
  }
  else
  {
    g_unlink (tmp_path);
    g_free (tmp_path);
  }
  return db;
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
  g_strfreev (cfg->alpn_protocols);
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
      gum_tls_clear_free (combined);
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
    gum_tls_clear_free (key_data);
    *out_cert = g_tls_certificate_new_from_pem (combined, -1, error);
    gum_tls_clear_free (combined);
  }
  else if (key != NULL)
  {
    gchar * combined = g_strconcat (cert, "\n", key, NULL);
    *out_cert = g_tls_certificate_new_from_pem (combined, -1, error);
    gum_tls_clear_free (combined);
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

  {
    JSValue en = JS_GetPropertyStr (ctx, val, "enabled");
    if (JS_IsException (en))
      goto cleanup;
    if (!JS_IsUndefined (en) && !JS_IsNull (en))
    {
      if (!JS_IsBool (en))
      {
        JS_FreeValue (ctx, en);
        JS_ThrowTypeError (ctx, "tls.enabled must be a boolean");
        goto cleanup;
      }
      if (JS_ToBool (ctx, en) <= 0)
      {
        JS_FreeValue (ctx, en);
        ok = TRUE;
        goto cleanup;
      }
    }
    JS_FreeValue (ctx, en);
  }

  if (!gum_tls_read_opt_string (ctx, val, "ca", &ca) ||
      !gum_tls_read_opt_string (ctx, val, "caFile", &ca_file) ||
      !gum_tls_read_opt_string (ctx, val, "cert", &cert) ||
      !gum_tls_read_opt_string (ctx, val, "certFile", &cert_file) ||
      !gum_tls_read_opt_string (ctx, val, "key", &key) ||
      !gum_tls_read_opt_string (ctx, val, "keyFile", &key_file) ||
      !gum_tls_read_opt_string (ctx, val, "serverName", &cfg->server_name) ||
      !gum_tls_read_opt_string (ctx, val, "authMode", &auth_mode))
    goto cleanup;

  if (cfg->server_name != NULL)
  {
    gsize sn_len = strlen (cfg->server_name);
    if (sn_len == 0)
    {
      _gum_quick_throw_literal (ctx, "tls.serverName must not be empty");
      goto cleanup;
    }
    /* Strip optional IPv6 brackets like "[::1]" for SNI/identity matching. */
    if (sn_len >= 2 && cfg->server_name[0] == '[' &&
        cfg->server_name[sn_len - 1] == ']')
    {
      gchar * stripped = g_strndup (cfg->server_name + 1, sn_len - 2);
      g_free (cfg->server_name);
      cfg->server_name = stripped;
    }
  }

  {
    JSValue alpn = JS_GetPropertyStr (ctx, val, "alpnProtocols");
    if (JS_IsException (alpn))
      goto cleanup;
    if (!JS_IsUndefined (alpn) && !JS_IsNull (alpn))
    {
      int64_t alpn_len64 = 0;
      guint alpn_len = 0;
      GPtrArray * arr;
      if (!JS_IsArray (alpn))
      {
        JS_FreeValue (ctx, alpn);
        JS_ThrowTypeError (ctx, "tls.alpnProtocols must be an array of strings");
        goto cleanup;
      }
      if (JS_GetLength (ctx, alpn, &alpn_len64) < 0)
      {
        JS_FreeValue (ctx, alpn);
        goto cleanup;
      }
      if (alpn_len64 > 1024)
      {
        JS_FreeValue (ctx, alpn);
        JS_ThrowRangeError (ctx, "tls.alpnProtocols array too large");
        goto cleanup;
      }
      alpn_len = (guint) alpn_len64;
      arr = g_ptr_array_sized_new (alpn_len + 1);
      for (guint i = 0; i < alpn_len; i++)
      {
        JSValue item = JS_GetPropertyUint32 (ctx, alpn, i);
        const char * s;
        size_t slen = 0;
        if (JS_IsException (item) || !JS_IsString (item))
        {
          if (!JS_IsException (item))
            JS_ThrowTypeError (ctx, "tls.alpnProtocols entries must be strings");
          JS_FreeValue (ctx, item);
          g_ptr_array_set_free_func (arr, g_free);
          g_ptr_array_unref (arr);
          JS_FreeValue (ctx, alpn);
          goto cleanup;
        }
        s = JS_ToCStringLen (ctx, &slen, item);
        JS_FreeValue (ctx, item);
        if (s == NULL || slen == 0 || memchr (s, '\0', slen) != NULL)
        {
          if (s != NULL)
          {
            JS_FreeCString (ctx, s);
            JS_ThrowTypeError (ctx,
                "tls.alpnProtocols entries must be non-empty strings without NUL");
          }
          g_ptr_array_set_free_func (arr, g_free);
          g_ptr_array_unref (arr);
          JS_FreeValue (ctx, alpn);
          goto cleanup;
        }
        g_ptr_array_add (arr, g_strndup (s, slen));
        JS_FreeCString (ctx, s);
      }
      g_ptr_array_add (arr, NULL);
      cfg->alpn_protocols = (gchar **) g_ptr_array_free (arr, FALSE);
    }
    JS_FreeValue (ctx, alpn);
  }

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
      gum_quick_throw_error (ctx, &error);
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
      gum_quick_throw_error (ctx, &error);
      goto cleanup;
    }
  }
  else if (ca != NULL)
  {
    cfg->ca_database = gum_tls_database_new_from_pem (ca, &error);
    if (cfg->ca_database == NULL)
    {
      gum_quick_throw_error (ctx, &error);
      goto cleanup;
    }
  }

  *out_config = cfg;
  cfg = NULL;
  ok = TRUE;

cleanup:
  g_free (ca);
  g_free (ca_file);
  g_free (cert);
  g_free (cert_file);
  gum_tls_clear_free (key);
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
  if (cfg->alpn_protocols != NULL)
    g_tls_connection_set_advertised_protocols (tls_conn,
        (const gchar * const *) cfg->alpn_protocols);
  if (!cfg->reject_unauthorized)
  {
    g_signal_connect (tls_conn, "accept-certificate",
        G_CALLBACK (gum_quick_tls_accept_all_certificates), NULL);
  }
}

void
_gum_quick_tls_configure_client (GSocketClient * client,
                                 GumQuickTlsConfig * cfg)
{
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
  if (cfg->alpn_protocols != NULL)
  {
    g_tls_connection_set_advertised_protocols (G_TLS_CONNECTION (tls_conn),
        (const gchar * const *) cfg->alpn_protocols);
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
