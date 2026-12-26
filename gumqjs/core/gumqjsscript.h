/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QJS_SCRIPT_H__
#define __GUM_QJS_SCRIPT_H__

#include <gio/gio.h>

#include "gum.h"
#include "gumqjsvm.h"

G_BEGIN_DECLS

#define GUM_TYPE_QJS_SCRIPT (gum_qjs_script_get_type ())
G_GNUC_INTERNAL GType gum_qjs_script_get_type (void);
G_DECLARE_FINAL_TYPE (GumQjsScript, gum_qjs_script, GUM, QJS_SCRIPT, GObject)

G_GNUC_INTERNAL gboolean gum_qjs_script_create_context (GumQjsScript * self,
    GError ** error);

G_GNUC_INTERNAL void gum_qjs_script_load (GumQjsScript * self,
    GCancellable * cancellable, GAsyncReadyCallback callback,
    gpointer user_data);
G_GNUC_INTERNAL void gum_qjs_script_load_finish (GumQjsScript * self,
    GAsyncResult * result);
G_GNUC_INTERNAL void gum_qjs_script_load_sync (GumQjsScript * self,
    GCancellable * cancellable);

G_GNUC_INTERNAL void gum_qjs_script_unload (GumQjsScript * self,
    GCancellable * cancellable, GAsyncReadyCallback callback,
    gpointer user_data);
G_GNUC_INTERNAL void gum_qjs_script_unload_finish (GumQjsScript * self,
    GAsyncResult * result);
G_GNUC_INTERNAL void gum_qjs_script_unload_sync (GumQjsScript * self,
    GCancellable * cancellable);

G_GNUC_INTERNAL void gum_qjs_script_interrupt (GumQjsScript * self);
G_GNUC_INTERNAL void gum_qjs_script_terminate (GumQjsScript * self);

G_GNUC_INTERNAL void gum_qjs_script_set_log_handler (GumQjsScript * self,
    GumQjsLogHandler handler, gpointer data, GDestroyNotify data_destroy);
G_GNUC_INTERNAL void gum_qjs_script_set_error_handler (GumQjsScript * self,
    GumQjsErrorHandler handler, gpointer data, GDestroyNotify data_destroy);

typedef void (* GumQjsExitNotify) (gint exit_code, gpointer user_data);

G_GNUC_INTERNAL void gum_qjs_script_set_args (GumQjsScript * self,
    gint argc, const gchar * const * argv);
G_GNUC_INTERNAL gchar ** gum_qjs_script_dup_args (GumQjsScript * self);
G_GNUC_INTERNAL void gum_qjs_script_set_script_path (GumQjsScript * self,
    const gchar * path);
G_GNUC_INTERNAL gchar * gum_qjs_script_dup_script_path (GumQjsScript * self);

G_GNUC_INTERNAL void gum_qjs_script_set_exit_notify (GumQjsScript * self,
    GumQjsExitNotify notify, gpointer user_data);
G_GNUC_INTERNAL void gum_qjs_script_set_exit_code (GumQjsScript * self,
    gint code);
G_GNUC_INTERNAL gint gum_qjs_script_get_exit_code (GumQjsScript * self,
    gboolean * out_has_exited);
G_GNUC_INTERNAL void gum_qjs_script_request_exit (GumQjsScript * self,
    gint code);
G_GNUC_INTERNAL gboolean gum_qjs_script_is_exit_requested (
    GumQjsScript * self);

/* Returns TRUE while timers, async GIO/DBus ops, exports, or JS jobs remain active. */
G_GNUC_INTERNAL gboolean gum_qjs_script_has_pending_activity (
    GumQjsScript * self);

G_GNUC_INTERNAL gpointer gum_qjs_script_get_quickjs_context (
    GumQjsScript * self);
G_GNUC_INTERNAL gpointer gum_qjs_script_get_quickjs_runtime (
    GumQjsScript * self);
G_GNUC_INTERNAL gpointer gum_qjs_script_enter_scope (GumQjsScript * self);
G_GNUC_INTERNAL void gum_qjs_script_leave_scope (GumQjsScript * self,
    gpointer scope_handle);

G_END_DECLS

#endif
