/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_INIT_H__
#define __GUM_INIT_H__

#include "gumdefs.h"

G_BEGIN_DECLS

typedef void (* GumDestructorFunc) (void);

GUM_API void gum_init_embedded (void);
GUM_API void gum_deinit_embedded (void);

G_GNUC_INTERNAL void _gum_register_early_destructor (
    GumDestructorFunc destructor);
G_GNUC_INTERNAL void _gum_register_destructor (GumDestructorFunc destructor);

G_END_DECLS

#endif
