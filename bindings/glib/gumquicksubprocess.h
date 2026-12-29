/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_SUBPROCESS_H__
#define __GUM_QUICK_SUBPROCESS_H__

#include "gumquickasync.h"

G_BEGIN_DECLS

typedef struct _GumQuickSubprocess GumQuickSubprocess;

struct _GumQuickSubprocess
{
  GumQuickCore * core;

  JSClassID subprocess_class;
  JSAtom cached_stdin_atom;
  JSAtom cached_stdout_atom;
  JSAtom cached_stderr_atom;
};

G_GNUC_INTERNAL void _gum_quick_subprocess_init (GumQuickSubprocess * self,
    JSValue ns, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_subprocess_flush (GumQuickSubprocess * self);
G_GNUC_INTERNAL void _gum_quick_subprocess_dispose (GumQuickSubprocess * self);
G_GNUC_INTERNAL void _gum_quick_subprocess_finalize (GumQuickSubprocess * self);

G_END_DECLS

#endif
