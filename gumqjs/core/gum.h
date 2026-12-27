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

GUM_API guint gum_process_get_id (void);
GUM_API GumThreadId gum_process_get_current_thread_id (void);

G_END_DECLS

#endif
