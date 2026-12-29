/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_DBUS_PRIV_H__
#define __GUM_QUICK_DBUS_PRIV_H__

#include "gumquickdbus.h"

#include "gumquickmacros.h"
#include "gumquickvariant.h"

#include <string.h>

G_BEGIN_DECLS

#define GUM_DBUS_WITH_JS_MAIN_CONTEXT(core, stmt) \
  G_STMT_START { \
    GMainContext * _gum_dbus_ctx = (core)->js_context; \
    g_main_context_push_thread_default (_gum_dbus_ctx); \
    stmt; \
    g_main_context_pop_thread_default (_gum_dbus_ctx); \
  } G_STMT_END

typedef struct _GumQuickDBusSlot GumQuickDBusSlot;

typedef void (* GumQuickDBusSlotDetachFunc) (GumQuickDBusSlot * slot,
    GumQuickDBus * module);
typedef void (* GumQuickDBusSlotFreeFunc) (GumQuickDBusSlot * slot);

struct _GumQuickDBusInvocationContext
{
  const gchar * sender;
  const gchar * path;
  const gchar * iface;
  const gchar * member;
};

struct _GumQuickDBusSlot
{
  gint ref_count;
  gint active;
  GumQuickDBus * module;
  GDBusConnection * conn;
  GumQuickDBusSlotDetachFunc detach_fn;
  GumQuickDBusSlotFreeFunc free_fn;
};

/* Core slot & connection helpers (gumquickdbus.c) */
G_GNUC_INTERNAL void _gum_quick_dbus_slot_init (GumQuickDBusSlot * slot,
    GumQuickDBus * module, GDBusConnection * conn,
    GumQuickDBusSlotDetachFunc detach_fn, GumQuickDBusSlotFreeFunc free_fn);
G_GNUC_INTERNAL gpointer _gum_quick_dbus_slot_ref (gpointer data);
G_GNUC_INTERNAL void _gum_quick_dbus_slot_unref (gpointer data);
G_GNUC_INTERNAL void _gum_quick_dbus_slot_detach (gpointer data);
G_GNUC_INTERNAL gboolean _gum_quick_dbus_slot_is_live (GumQuickDBusSlot * slot,
    GumQuickDBus ** out_module);

G_GNUC_INTERNAL GumQuickDBus * _gum_quick_dbus_get_parent_module (
    GumQuickCore * core);
G_GNUC_INTERNAL gboolean _gum_quick_dbus_connection_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GDBusConnection ** out_conn);

G_GNUC_INTERNAL gboolean _gum_quick_dbus_is_valid_single_signature (
    const gchar * sig);
G_GNUC_INTERNAL gchar * _gum_quick_dbus_sanitize_utf8_message (
    const gchar * msg, gsize len, const gchar * fallback);
G_GNUC_INTERNAL gchar * _gum_quick_dbus_js_value_to_utf8_message (
    JSContext * ctx, JSValueConst val, const gchar * fallback);
G_GNUC_INTERNAL GVariant * _gum_quick_dbus_build_tuple (JSContext * ctx,
    const gchar * sig, JSValueConst args_val, GumQuickCore * core,
    GError ** error);
G_GNUC_INTERNAL JSValue _gum_quick_dbus_unpack_tuple (JSContext * ctx,
    GVariant * v);
G_GNUC_INTERNAL gboolean _gum_quick_dbus_define_nullable_string_prop (
    JSContext * ctx, JSValueConst obj, const gchar * prop_name,
    const gchar * str);

/* Submodule registration & lifecycle hooks */
G_GNUC_INTERNAL void _gum_quick_dbus_client_register (JSContext * ctx,
    JSValueConst proto);
G_GNUC_INTERNAL void _gum_quick_dbus_export_register (JSContext * ctx,
    JSValueConst proto);
G_GNUC_INTERNAL void _gum_quick_dbus_export_init_classes (GumQuickDBus * self,
    JSContext * ctx, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_dbus_export_flush_invocations (
    GumQuickDBus * self);

G_END_DECLS

#endif /* __GUM_QUICK_DBUS_PRIV_H__ */
