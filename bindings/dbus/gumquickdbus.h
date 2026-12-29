/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_DBUS_H__
#define __GUM_QUICK_DBUS_H__

#include "gumquickasync.h"

G_BEGIN_DECLS

typedef struct _GumQuickDBus GumQuickDBus;
typedef struct _GumQuickDBusInvocationContext GumQuickDBusInvocationContext;

struct _GumQuickDBus
{
  GumQuickCore * core;

  JSClassID connection_class;
  JSClassID async_inv_box_class;

  GHashTable * connections;
  GHashTable * exports;
  guint next_export_id;
  GHashTable * subscriptions;
  GHashTable * owned_names;
  GHashTable * watched_names;
  GHashTable * pending_invocations;
  const GumQuickDBusInvocationContext * current_invocation;
  gboolean flushing;
};

G_GNUC_INTERNAL void _gum_quick_dbus_init (GumQuickDBus * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_dbus_flush (GumQuickDBus * self);
G_GNUC_INTERNAL void _gum_quick_dbus_dispose (GumQuickDBus * self);
G_GNUC_INTERNAL void _gum_quick_dbus_finalize (GumQuickDBus * self);
G_GNUC_INTERNAL gboolean _gum_quick_dbus_has_pending_activity (
    GumQuickDBus * self);

G_END_DECLS

#endif
