/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_H__
#define __GUM_H__

#include <glib.h>
#include <glib-object.h>
#include "gumdefs.h"
#include "gum-init.h"

G_BEGIN_DECLS

#define GUM_TYPE_MODULE (gum_module_get_type ())
GUM_API GType gum_module_get_type (void);
G_DECLARE_FINAL_TYPE (GumModule, gum_module, GUM, MODULE, GObject)

GUM_API GumModule * gum_module_load (const gchar * module_name,
    GError ** error);
GUM_API GumAddress gum_module_find_global_export_by_name (
    const gchar * symbol_name);
GUM_API const gchar * gum_module_get_name (GumModule * self);
GUM_API const gchar * gum_module_get_path (GumModule * self);
GUM_API GumAddress gum_module_find_export_by_name (GumModule * self,
    const gchar * symbol_name);

GUM_API guint gum_process_get_id (void);
GUM_API GumThreadId gum_process_get_current_thread_id (void);

GUM_API gint gum_thread_get_system_error (void);
GUM_API void gum_thread_set_system_error (gint value);

G_END_DECLS

#endif
