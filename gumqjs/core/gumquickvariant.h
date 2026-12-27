/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_VARIANT_H__
#define __GUM_QUICK_VARIANT_H__

#include "gumquickcore.h"
#include "gumquickvm.h"

G_BEGIN_DECLS

/*
 * Typed JS -> GVariant conversion driven by an explicit GVariantType
 * (used by D-Bus marshalling; validates object paths, signatures, UTF-8,
 * arbitrary dictionary key types, tuples, bytestrings, and nested variants).
 */
G_GNUC_INTERNAL GVariant * _gum_quick_js_to_variant_typed (JSContext * ctx,
    JSValueConst val, const GVariantType * type, GumQuickCore * core,
    GError ** error);

G_END_DECLS

#endif
