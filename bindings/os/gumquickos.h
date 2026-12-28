/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — OS-specific bindings subsystem (Os.Unix, etc.)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_OS_H__
#define __GUM_QUICK_OS_H__

#include "gumquickobject.h"
#include "gumquicksocket.h"
#include "gumquickstream.h"

G_BEGIN_DECLS

#define GUM_QUICK_SIGNAL_SLOT_COUNT 6

typedef struct _GumQuickOs GumQuickOs;
typedef struct _GumQuickSignalSlot GumQuickSignalSlot;

struct _GumQuickOs
{
  GumQuickCore * core;
  GumQuickSocket * socket;

  GumQuickObjectManager objects;
  JSClassID unix_input_stream_class;
  JSClassID unix_output_stream_class;

  GumQuickSignalSlot * signal_slots;
  gint signal_active_counts[GUM_QUICK_SIGNAL_SLOT_COUNT];   /* atomic */
  gint signal_dispatch_counts[GUM_QUICK_SIGNAL_SLOT_COUNT]; /* atomic */
  gint signal_external[GUM_QUICK_SIGNAL_SLOT_COUNT];        /* atomic */
  JSClassID signal_watcher_class;
};

G_GNUC_INTERNAL void _gum_quick_os_init (GumQuickOs * self, JSValue ns,
    GumQuickStream * stream, GumQuickSocket * socket, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_os_flush (GumQuickOs * self);
G_GNUC_INTERNAL void _gum_quick_os_dispose (GumQuickOs * self);
G_GNUC_INTERNAL void _gum_quick_os_finalize (GumQuickOs * self);
G_GNUC_INTERNAL gboolean _gum_quick_os_has_pending_activity (GumQuickOs * self);

G_GNUC_INTERNAL gboolean _gum_quick_os_has_signal_handler (GumQuickOs * self,
    gint signum, guint * out_dispatch_count);
G_GNUC_INTERNAL gint _gum_quick_os_signal_slot_index (gint signum);
G_GNUC_INTERNAL void _gum_quick_os_set_external_signal (GumQuickOs * self,
    gint signum, gboolean external);
G_GNUC_INTERNAL void _gum_quick_os_sync_signal_source (GumQuickOs * self,
    gint signum);
G_GNUC_INTERNAL gboolean _gum_quick_os_dispatch_signal (GumQuickOs * self,
    gint signum);

/* Internal helpers implemented by bindings/os/gumquickunix*.c */
G_GNUC_INTERNAL void _gum_quick_unix_init (GumQuickOs * self, JSValue os_obj,
    GumQuickStream * stream, GumQuickSocket * socket, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_unix_socket_init (GumQuickOs * self,
    JSValue unix_obj, GumQuickSocket * socket, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_unix_signal_init (GumQuickOs * self,
    JSValue unix_obj, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_unix_signal_flush (GumQuickOs * self);
G_GNUC_INTERNAL void _gum_quick_unix_signal_finalize (GumQuickOs * self);
G_GNUC_INTERNAL gboolean _gum_quick_unix_signal_has_pending_activity (
    GumQuickOs * self);
G_GNUC_INTERNAL gboolean _gum_quick_unix_signal_has_handler (GumQuickOs * self,
    gint signum, guint * out_dispatch_count);
G_GNUC_INTERNAL gint _gum_quick_unix_signal_slot_index (gint signum);
G_GNUC_INTERNAL void _gum_quick_unix_signal_set_external (GumQuickOs * self,
    gint signum, gboolean external);
G_GNUC_INTERNAL void _gum_quick_unix_signal_sync_source (GumQuickOs * self,
    gint signum);
G_GNUC_INTERNAL gboolean _gum_quick_unix_signal_dispatch (GumQuickOs * self,
    gint signum);

G_END_DECLS

#endif
