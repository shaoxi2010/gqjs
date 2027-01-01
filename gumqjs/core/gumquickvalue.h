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
typedef struct _GumQuickBufferSpan GumQuickBufferSpan;

struct _GumQuickValueState
{
  GHashTable * subclasses;
  JSClassID shared_array_buffer_class;
  JSValue dv_buffer_getter;
  JSValue dv_byte_offset_getter;
  JSValue dv_byte_length_getter;
};

G_GNUC_INTERNAL void _gum_quick_value_init (GumQuickValueState * self,
    JSContext * ctx, JSValue global_obj);
G_GNUC_INTERNAL void _gum_quick_value_dispose (GumQuickValueState * self,
    JSContext * ctx);
G_GNUC_INTERNAL void _gum_quick_value_finalize (GumQuickValueState * self);

struct _GumQuickBufferSpan
{
  guint8 * data;
  gsize size;
  JSValue backing;
};

typedef enum
{
  GUM_ARG_CLEANUP_NONE = 0,
  GUM_ARG_CLEANUP_JSVALUE,
  GUM_ARG_CLEANUP_CSTRING,
  GUM_ARG_CLEANUP_BYTES,
  GUM_ARG_CLEANUP_VARIANT,
} GumQuickArgCleanupKind;

typedef struct
{
  GumQuickArgCleanupKind kind;
  union
  {
    JSValue js_val;
    const char * cstr;
    GBytes * bytes;
    GVariant * variant;
  } u;
} GumQuickArgCleanup;

#define GUM_QUICK_ARGS_INLINE_CLEANUPS 4

typedef void (* GumQuickArgsAuxClearFunc) (JSContext * ctx,
    GumQuickCore * core, gpointer aux);

struct _GumQuickArgs
{
  JSContext * ctx;
  int count;
  JSValueConst * elements;

  GumQuickCore * core;

  GumQuickArgCleanup inline_cleanups[GUM_QUICK_ARGS_INLINE_CLEANUPS];
  guint n_inline_cleanups;
  GArray * overflow_cleanups;

  /* Zero-heap-alloc inline auxiliary slot (64B, 8B-aligned) used by upper
   * layers such as async parse_options() without coupling value.h to async.h. */
  guint64 aux_inline[8];
  GumQuickArgsAuxClearFunc aux_clear;
  gboolean has_aux;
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
G_GNUC_INTERNAL const guint8 * _gum_quick_utf8_replace_surrogates (
    const guint8 * src, gsize src_len, guint8 ** out_owned);

G_GNUC_INTERNAL gboolean _gum_quick_string_get (JSContext * ctx,
    JSValueConst val, const char ** str);

G_GNUC_INTERNAL gboolean _gum_quick_buffer_span_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GumQuickBufferSpan * span);
G_GNUC_INTERNAL void _gum_quick_buffer_span_release (JSContext * ctx,
    GumQuickBufferSpan * span);
G_GNUC_INTERNAL gboolean _gum_quick_bytes_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GBytes ** bytes);
G_GNUC_INTERNAL gboolean _gum_quick_bytes_parse (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GBytes ** bytes);

G_GNUC_INTERNAL gboolean _gum_quick_boolean_get (JSContext * ctx,
    JSValueConst val, gboolean * b);
G_GNUC_INTERNAL gboolean _gum_quick_args_opt_bool (GumQuickArgs * self,
    JSValueConst obj, const gchar * key, gboolean * out);

G_GNUC_INTERNAL gboolean _gum_quick_int_get (JSContext * ctx, JSValueConst val,
    gint * i);

G_GNUC_INTERNAL gboolean _gum_quick_uint_get (JSContext * ctx, JSValueConst val,
    guint * u);

G_GNUC_INTERNAL gboolean _gum_quick_int64_get (JSContext * ctx,
    JSValueConst val, gint64 * i);
G_GNUC_INTERNAL gboolean _gum_quick_int64_parse (JSContext * ctx,
    JSValueConst val, gint64 * i);

G_GNUC_INTERNAL gboolean _gum_quick_uint64_get (JSContext * ctx,
    JSValueConst val, guint64 * u);
G_GNUC_INTERNAL gboolean _gum_quick_uint64_parse (JSContext * ctx,
    JSValueConst val, guint64 * u);

G_GNUC_INTERNAL gboolean _gum_quick_size_get (JSContext * ctx,
    JSValueConst val, gsize * size);
G_GNUC_INTERNAL gboolean _gum_quick_ssize_get (JSContext * ctx,
    JSValueConst val, gssize * size);

G_GNUC_INTERNAL gboolean _gum_quick_float64_get (JSContext * ctx,
    JSValueConst val, gdouble * d);

G_GNUC_INTERNAL gboolean _gum_quick_js_array_to_strv (JSContext * ctx,
    JSValueConst array, GumQuickCore * core, gboolean allow_empty,
    const gchar * empty_error, gchar *** out_strv, guint * out_len);

G_GNUC_INTERNAL JSValue _gum_quick_create_instance (JSContext * ctx,
    JSValueConst new_target, JSClassID class_id, GumQuickCore * core);

G_GNUC_INTERNAL JSValue _gum_quick_error_new (JSContext * ctx,
    const gchar * message);
G_GNUC_INTERNAL JSValue _gum_quick_error_new_take_error (JSContext * ctx,
    GError ** error);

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

G_GNUC_INTERNAL JSValue _gum_quick_throw_literal (JSContext * ctx,
    const gchar * message);
G_GNUC_INTERNAL JSValue _gum_quick_throw_errno (JSContext * ctx,
    int errnum, const gchar * format, ...) G_GNUC_PRINTF (3, 4);

G_END_DECLS

#endif
