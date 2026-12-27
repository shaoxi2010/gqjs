/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — internal VM hooks shared with GumQuickCore & bindings/
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_VM_PRIV_H__
#define __GUM_QUICK_VM_PRIV_H__

#include "gumquickvm.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL void _gum_quick_vm_on_scope_entered (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_on_scope_left (GumQuickVm * self);

G_GNUC_INTERNAL gchar ** _gum_quick_vm_dup_args (GumQuickVm * self);
G_GNUC_INTERNAL gchar * _gum_quick_vm_dup_script_path (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_set_exit_code (GumQuickVm * self, gint code);
G_GNUC_INTERNAL void _gum_quick_vm_request_exit (GumQuickVm * self, gint code);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_exit_requested (GumQuickVm * self);

G_END_DECLS

#endif
