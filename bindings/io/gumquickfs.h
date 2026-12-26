/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_FS_H__
#define __GUM_QUICK_FS_H__

#include "gumquickcore.h"

G_BEGIN_DECLS

typedef struct _GumQuickFs GumQuickFs;

struct _GumQuickFs
{
  GumQuickCore * core;

  JSClassID dir_class;
};

G_GNUC_INTERNAL void _gum_quick_fs_init (GumQuickFs * self, JSValue ns,
    GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_fs_dispose (GumQuickFs * self);
G_GNUC_INTERNAL void _gum_quick_fs_finalize (GumQuickFs * self);

G_END_DECLS

#endif
