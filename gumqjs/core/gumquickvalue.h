/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_VALUE_H__
#define __GUM_QUICK_VALUE_H__

#include <stdarg.h>

#include "gumquickcore.h"

G_BEGIN_DECLS

typedef struct _GumQuickArgs GumQuickArgs;

struct _GumQuickArgs
{
  JSContext * ctx;
  int count;
  JSValueConst * elements;

  GumQuickCore * core;

  GArray * values;
  GSList * cstrings;
  GSList * bytes;
  GSList * variants;
};

G_GNUC_INTERNAL void _gum_quick_args_init (GumQuickArgs * args,
    JSContext * ctx, int count, JSValueConst * elements, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_args_destroy (GumQuickArgs * args);
G_GNUC_INTERNAL gboolean _gum_quick_args_parse (GumQuickArgs * self,
    const gchar * format, ...);
G_GNUC_INTERNAL gboolean _gum_quick_args_parse_va (GumQuickArgs * self,
    const gchar * format, va_list ap);
G_GNUC_INTERNAL GBytes * _gum_quick_args_steal_bytes (GumQuickArgs * self,
    GBytes * bytes);
G_GNUC_INTERNAL GVariant * _gum_quick_args_steal_variant (GumQuickArgs * self,
    GVariant * variant);

#define GUM_UTF8_HIGH_BIT_MASK 0x8080808080808080ULL
#define GUM_UTF8_LOW_BIT_MASK  0x0101010101010101ULL

typedef enum
{
  GUM_UTF8_VALIDATE_DEFAULT = 0,      /* RFC 3629 / WHATWG: allows embedded NUL */
  GUM_UTF8_VALIDATE_NO_NUL  = 1 << 0, /* C-string / XML / GVariant: rejects 0x00 */
} GumUtf8ValidateFlags;

G_GNUC_INTERNAL gboolean _gum_quick_utf8_validate (const guint8 * data,
    gsize len, GumUtf8ValidateFlags flags, const guint8 ** out_end);

G_GNUC_INTERNAL gboolean _gum_quick_string_get (JSContext * ctx,
    JSValueConst val, const char ** str);

G_GNUC_INTERNAL gboolean _gum_quick_buffer_view_get (JSContext * ctx,
    JSValueConst val, GBytes ** bytes);
G_GNUC_INTERNAL gboolean _gum_quick_bytes_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GBytes ** bytes);
G_GNUC_INTERNAL gboolean _gum_quick_bytes_parse (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GBytes ** bytes);

G_GNUC_INTERNAL gboolean _gum_quick_boolean_get (JSContext * ctx,
    JSValueConst val, gboolean * b);

G_GNUC_INTERNAL gboolean _gum_quick_int_get (JSContext * ctx, JSValueConst val,
    gint * i);

G_GNUC_INTERNAL gboolean _gum_quick_uint_get (JSContext * ctx, JSValueConst val,
    guint * u);

G_GNUC_INTERNAL JSValue _gum_quick_int64_new (JSContext * ctx, gint64 i,
    GumQuickCore * core);
G_GNUC_INTERNAL gboolean _gum_quick_int64_unwrap (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GumQuickInt64 ** instance);
G_GNUC_INTERNAL gboolean _gum_quick_int64_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gint64 * i);
G_GNUC_INTERNAL gboolean _gum_quick_int64_parse (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gint64 * i);

G_GNUC_INTERNAL JSValue _gum_quick_uint64_new (JSContext * ctx, guint64 u,
    GumQuickCore * core);
G_GNUC_INTERNAL gboolean _gum_quick_uint64_unwrap (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GumQuickUInt64 ** instance);
G_GNUC_INTERNAL gboolean _gum_quick_uint64_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, guint64 * u);
G_GNUC_INTERNAL gboolean _gum_quick_uint64_parse (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, guint64 * u);

G_GNUC_INTERNAL gboolean _gum_quick_size_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gsize * size);
G_GNUC_INTERNAL gboolean _gum_quick_ssize_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gssize * size);

G_GNUC_INTERNAL gboolean _gum_quick_float64_get (JSContext * ctx,
    JSValueConst val, gdouble * d);

G_GNUC_INTERNAL JSValue _gum_quick_enum_new (JSContext * ctx,
    gint value, GType type);
G_GNUC_INTERNAL gboolean _gum_quick_enum_get (JSContext * ctx,
    JSValueConst val, GType type, gint * value);

G_GNUC_INTERNAL JSValue _gum_quick_native_pointer_new (JSContext * ctx,
    gpointer ptr, GumQuickCore * core);
G_GNUC_INTERNAL gboolean _gum_quick_native_pointer_unwrap (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GumQuickNativePointer ** instance);
G_GNUC_INTERNAL gboolean _gum_quick_native_pointer_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gpointer * ptr);
G_GNUC_INTERNAL gboolean _gum_quick_native_pointer_try_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gpointer * ptr);
G_GNUC_INTERNAL gboolean _gum_quick_native_pointer_parse (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, gpointer * ptr);

G_GNUC_INTERNAL JSValue _gum_quick_native_resource_new (JSContext * ctx,
    gpointer data, GDestroyNotify notify, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_native_resource_unref (
    GumQuickNativeResource * resource);

G_GNUC_INTERNAL gboolean _gum_quick_array_get_length (JSContext * ctx,
    JSValueConst array, GumQuickCore * core, guint * length);
G_GNUC_INTERNAL gboolean _gum_quick_js_array_to_strv (JSContext * ctx,
    JSValueConst array, GumQuickCore * core, gboolean allow_empty,
    const gchar * empty_error, gchar *** out_strv, guint * out_len);

G_GNUC_INTERNAL void _gum_quick_array_buffer_free (JSRuntime * rt,
    void * opaque, void * ptr);

G_GNUC_INTERNAL JSValue _gum_quick_error_new (JSContext * ctx,
    const gchar * message, GumQuickCore * core);
G_GNUC_INTERNAL JSValue _gum_quick_error_new_take_error (JSContext * ctx,
    GError ** error, GumQuickCore * core);

G_GNUC_INTERNAL gboolean _gum_quick_unwrap (JSContext * ctx, JSValue val,
    JSClassID klass, GumQuickCore * core, gpointer * instance);
G_GNUC_INTERNAL gboolean _gum_quick_try_unwrap (JSValue val, JSClassID klass,
    GumQuickCore * core, gpointer * instance);
G_GNUC_INTERNAL void _gum_quick_create_class (JSContext * ctx,
    const JSClassDef * def, GumQuickCore * core, JSClassID * klass,
    JSValue * prototype);
G_GNUC_INTERNAL void _gum_quick_create_subclass (JSContext * ctx,
    const JSClassDef * def, JSClassID parent_class, JSValue parent_prototype,
    GumQuickCore * core, JSClassID * klass, JSValue * prototype);

G_GNUC_INTERNAL JSValue _gum_quick_throw (JSContext * ctx, const gchar * format,
    ...);
G_GNUC_INTERNAL JSValue _gum_quick_throw_literal (JSContext * ctx,
    const gchar * message);
G_GNUC_INTERNAL JSValue _gum_quick_throw_error (JSContext * ctx,
    GError ** error);

G_END_DECLS

#endif
