/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_GLIB_H__
#define __GUM_QUICK_GLIB_H__

#include "gumquickobject.h"

G_BEGIN_DECLS

#define GUM_QUICK_SIGNAL_SLOT_COUNT 6

typedef struct _GumQuickGlib GumQuickGlib;
typedef struct _GumQuickSignalSlot GumQuickSignalSlot;

struct _GumQuickGlib
{
  GumQuickCore * core;

  GumQuickObjectManager objects;
  GumQuickSignalSlot * signal_slots;
  gint signal_active_counts[GUM_QUICK_SIGNAL_SLOT_COUNT];   /* atomic */
  gint signal_dispatch_counts[GUM_QUICK_SIGNAL_SLOT_COUNT]; /* atomic */
  gint signal_external[GUM_QUICK_SIGNAL_SLOT_COUNT];        /* atomic */

  JSClassID signal_watcher_class;
  JSClassID key_file_class;
  JSClassID text_encoder_class;
  JSClassID text_decoder_class;
};

G_GNUC_INTERNAL void _gum_quick_glib_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_glib_flush (GumQuickGlib * self);
G_GNUC_INTERNAL void _gum_quick_glib_dispose (GumQuickGlib * self);
G_GNUC_INTERNAL void _gum_quick_glib_finalize (GumQuickGlib * self);
G_GNUC_INTERNAL gboolean _gum_quick_glib_has_pending_activity (
    GumQuickGlib * self);
G_GNUC_INTERNAL gboolean _gum_quick_glib_has_signal_handler (
    GumQuickGlib * self, gint signum, guint * out_dispatch_count);
G_GNUC_INTERNAL gint _gum_quick_glib_signal_slot_index (gint signum);
G_GNUC_INTERNAL void _gum_quick_glib_set_external_signal (GumQuickGlib * self,
    gint signum, gboolean external);
G_GNUC_INTERNAL void _gum_quick_glib_sync_signal_source (GumQuickGlib * self,
    gint signum);
G_GNUC_INTERNAL gboolean _gum_quick_glib_dispatch_signal (GumQuickGlib * self,
    gint signum);

G_GNUC_INTERNAL void _gum_quick_process_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_system_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_path_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_encoding_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_key_file_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_xml_init (GumQuickGlib * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_signal_init (GumQuickGlib * self,
    JSValue process_obj, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_signal_flush (GumQuickGlib * self);
G_GNUC_INTERNAL void _gum_quick_signal_finalize (GumQuickGlib * self);
G_GNUC_INTERNAL gboolean _gum_quick_signal_has_pending_activity (
    GumQuickGlib * self);
G_GNUC_INTERNAL gboolean _gum_quick_signal_has_handler (GumQuickGlib * self,
    gint signum, guint * out_dispatch_count);
G_GNUC_INTERNAL gint _gum_quick_signal_slot_index (gint signum);
G_GNUC_INTERNAL void _gum_quick_signal_set_external (GumQuickGlib * self,
    gint signum, gboolean external);
G_GNUC_INTERNAL void _gum_quick_signal_sync_source (GumQuickGlib * self,
    gint signum);
G_GNUC_INTERNAL gboolean _gum_quick_signal_dispatch (GumQuickGlib * self,
    gint signum);

G_GNUC_INTERNAL JSValue _gum_quick_define_namespace (JSContext * ctx,
    JSValue ns, const gchar * name, const JSCFunctionListEntry * entries,
    int count);
G_GNUC_INTERNAL JSValue _gum_quick_strv_to_js_array (JSContext * ctx,
    const gchar * const * strv, gssize length);

G_END_DECLS

#endif
