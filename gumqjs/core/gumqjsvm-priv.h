/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — internal VM hooks shared with GumQuickCore & bindings/
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QJS_VM_PRIV_H__
#define __GUM_QJS_VM_PRIV_H__

#include "gumqjsvm.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL void _gum_qjs_vm_on_scope_entered (GumQjsVm * self);
G_GNUC_INTERNAL void _gum_qjs_vm_on_scope_left (GumQjsVm * self);

G_GNUC_INTERNAL gchar ** _gum_qjs_vm_dup_args (GumQjsVm * self);
G_GNUC_INTERNAL gchar * _gum_qjs_vm_dup_script_path (GumQjsVm * self);
G_GNUC_INTERNAL void _gum_qjs_vm_set_exit_code (GumQjsVm * self, gint code);
G_GNUC_INTERNAL void _gum_qjs_vm_request_exit (GumQjsVm * self, gint code);
G_GNUC_INTERNAL gboolean _gum_qjs_vm_is_exit_requested (GumQjsVm * self);

G_END_DECLS

#endif
