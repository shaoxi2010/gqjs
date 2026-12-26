/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QJS_SCRIPT_PRIV_H__
#define __GUM_QJS_SCRIPT_PRIV_H__

#include "gumqjsscript.h"
#include "gumquickcore.h"

#include <quickjs.h>

G_BEGIN_DECLS

G_GNUC_INTERNAL GumQuickCore * _gum_qjs_script_get_core (GumQjsScript * self);
G_GNUC_INTERNAL gboolean _gum_qjs_script_is_loaded (GumQjsScript * self);

G_GNUC_INTERNAL void _gum_quick_script_on_scope_entered (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_script_on_scope_left (GumQuickCore * core);

G_GNUC_INTERNAL JSValue _gum_quick_script_rethrow_parse_error_with_decorations (
    GumQjsScript * self, JSContext * ctx, const gchar * name);

G_END_DECLS

#endif
