/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QJS_BACKEND_H__
#define __GUM_QJS_BACKEND_H__

#include "gumqjsscript.h"
#include "gumscriptscheduler.h"

G_BEGIN_DECLS

#define GUM_MAX_ASSET_SIZE (100 * 1024 * 1024)

#define GUM_TYPE_QJS_BACKEND (gum_qjs_backend_get_type ())
G_GNUC_INTERNAL GType gum_qjs_backend_get_type (void);
G_DECLARE_FINAL_TYPE (GumQjsBackend, gum_qjs_backend, GUM, QJS_BACKEND, GObject)

typedef void (* GumQjsLockedFunc) (gpointer user_data);

G_GNUC_INTERNAL GumQjsBackend * gum_qjs_backend_new (
    GumScriptScheduler * scheduler);

G_GNUC_INTERNAL GumScriptScheduler * gum_qjs_backend_get_scheduler (
    GumQjsBackend * self);

G_GNUC_INTERNAL void gum_qjs_backend_create (GumQjsBackend * self,
    const gchar * name, const gchar * source, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
G_GNUC_INTERNAL GumQjsScript * gum_qjs_backend_create_finish (
    GumQjsBackend * self, GAsyncResult * result, GError ** error);
G_GNUC_INTERNAL GumQjsScript * gum_qjs_backend_create_sync (
    GumQjsBackend * self, const gchar * name, const gchar * source,
    GCancellable * cancellable, GError ** error);

G_GNUC_INTERNAL void gum_qjs_backend_create_from_bytes (GumQjsBackend * self,
    GBytes * bytes, GCancellable * cancellable, GAsyncReadyCallback callback,
    gpointer user_data);
G_GNUC_INTERNAL GumQjsScript * gum_qjs_backend_create_from_bytes_finish (
    GumQjsBackend * self, GAsyncResult * result, GError ** error);
G_GNUC_INTERNAL GumQjsScript * gum_qjs_backend_create_from_bytes_sync (
    GumQjsBackend * self, GBytes * bytes, GCancellable * cancellable,
    GError ** error);

G_GNUC_INTERNAL void gum_qjs_backend_compile (GumQjsBackend * self,
    const gchar * name, const gchar * source, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
G_GNUC_INTERNAL GBytes * gum_qjs_backend_compile_finish (GumQjsBackend * self,
    GAsyncResult * result, GError ** error);
G_GNUC_INTERNAL GBytes * gum_qjs_backend_compile_sync (GumQjsBackend * self,
    const gchar * name, const gchar * source, GCancellable * cancellable,
    GError ** error);

G_GNUC_INTERNAL void gum_qjs_backend_with_lock_held (GumQjsBackend * self,
    GumQjsLockedFunc func, gpointer user_data);
G_GNUC_INTERNAL gboolean gum_qjs_backend_is_locked (GumQjsBackend * self);

G_END_DECLS

#endif
