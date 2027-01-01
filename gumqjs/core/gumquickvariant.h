/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_VARIANT_H__
#define __GUM_QUICK_VARIANT_H__

#include "gumquickcore.h"

G_BEGIN_DECLS

struct _GumQuickVariantState
{
  JSClassID variant_class;
};

G_GNUC_INTERNAL void _gum_quick_variant_init (GumQuickVariantState * self,
    GumQuickCore * core, JSValue ns);

/*
 * Typed JS -> GVariant conversion driven by an explicit GVariantType
 * (used by Variant and D-Bus marshalling; validates object paths, signatures,
 * UTF-8, arbitrary dictionary key types, tuples, bytestrings, and nested variants).
 */
G_GNUC_INTERNAL GVariant * _gum_quick_js_to_variant_typed (JSContext * ctx,
    JSValueConst val, const GVariantType * type, GumQuickCore * core,
    GError ** error);

/* JS-callable auto conversion: leaves uncatchable termination exceptions on @ctx. */
G_GNUC_INTERNAL gboolean _gum_quick_js_to_variant_for_js (JSContext * ctx,
    JSValueConst value, GVariant ** out_variant, GError ** error);

/*
 * Returns TRUE if @value can be serialized on the D-Bus wire (rejects GVariant
 * Maybe types 'm*', empty nested tuples '()', etc. recursively inside 'v').
 */
G_GNUC_INTERNAL gboolean _gum_quick_variant_is_dbus_compatible (
    GVariant * value, gboolean allow_empty_top_tuple);

G_END_DECLS

#endif
