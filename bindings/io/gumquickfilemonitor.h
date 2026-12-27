/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_FILE_MONITOR_H__
#define __GUM_QUICK_FILE_MONITOR_H__

#include "gumquickcore.h"

G_BEGIN_DECLS

typedef struct _GumQuickFileMonitorModule GumQuickFileMonitorModule;

struct _GumQuickFileMonitorModule
{
  GumQuickCore * core;

  GHashTable * monitors;
  JSClassID monitor_class;
};

G_GNUC_INTERNAL void _gum_quick_file_monitor_init (
    GumQuickFileMonitorModule * self, JSValue ns, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_file_monitor_flush (
    GumQuickFileMonitorModule * self);
G_GNUC_INTERNAL void _gum_quick_file_monitor_dispose (
    GumQuickFileMonitorModule * self);
G_GNUC_INTERNAL void _gum_quick_file_monitor_finalize (
    GumQuickFileMonitorModule * self);
G_GNUC_INTERNAL gboolean _gum_quick_file_monitor_has_pending_activity (
    GumQuickFileMonitorModule * self);

G_END_DECLS

#endif
