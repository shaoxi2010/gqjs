/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvariant.h"

#include "gumquickvalue.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#define GUM_QJS_VARIANT_MAX_DEPTH 64
#define GUM_QJS_MAX_SAFE_INT      ((gint64) 9007199254740991LL)
#define GUM_QJS_MAX_SAFE_UINT     ((guint64) 9007199254740991ULL)
#define GUM_QJS_MAX_SAFE_INT_D    9007199254740991.0

static gboolean
variant_validate_utf8_no_nul (const char * s,
                              size_t len,
                              const gchar * nul_msg,
                              const gchar * utf8_msg,
                              GError ** error)
{
  const guint8 * end = NULL;

  if (_gum_quick_utf8_validate ((const guint8 *) s, len,
      GUM_UTF8_VALIDATE_NO_NUL, &end))
    return TRUE;

  g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
      (*end == '\0') ? nul_msg : utf8_msg);
  return FALSE;
}

static gboolean
variant_type_is_string_like (const GVariantType * t)
{
  return g_variant_type_equal (t, G_VARIANT_TYPE_STRING) ||
      g_variant_type_equal (t, G_VARIANT_TYPE_OBJECT_PATH) ||
      g_variant_type_equal (t, G_VARIANT_TYPE_SIGNATURE);
}

static gboolean
variant_set_js_exception_error (JSContext * ctx,
                                const gchar * fallback,
                                GError ** error)
{
  if (JS_HasException (ctx))
  {
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    if (msg == NULL && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT, "%s",
        msg != NULL ? msg : fallback);
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, exc);
  }
  else
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        fallback);
  }
  return FALSE;
}

JSValue
gum_qjs_variant_to_js (JSContext * ctx,
                       GVariant * value)
{
  const GVariantType * t;

  if (value == NULL)
    return JS_NULL;

  t = g_variant_get_type (value);

  switch (g_variant_classify (value))
  {
    case G_VARIANT_CLASS_VARIANT:
    {
      GVariant * inner = g_variant_get_variant (value);
      JSValue r = gum_qjs_variant_to_js (ctx, inner);
      g_variant_unref (inner);
      return r;
    }
    case G_VARIANT_CLASS_MAYBE:
    {
      GVariant * inner = g_variant_get_maybe (value);
      JSValue r;
      if (inner == NULL)
        return JS_NULL;
      r = gum_qjs_variant_to_js (ctx, inner);
      g_variant_unref (inner);
      return r;
    }
    case G_VARIANT_CLASS_BOOLEAN:
      return JS_NewBool (ctx, g_variant_get_boolean (value));
    case G_VARIANT_CLASS_BYTE:
      return JS_NewUint32 (ctx, g_variant_get_byte (value));
    case G_VARIANT_CLASS_INT16:
      return JS_NewInt32 (ctx, g_variant_get_int16 (value));
    case G_VARIANT_CLASS_UINT16:
      return JS_NewUint32 (ctx, g_variant_get_uint16 (value));
    case G_VARIANT_CLASS_INT32:
      return JS_NewInt32 (ctx, g_variant_get_int32 (value));
    case G_VARIANT_CLASS_UINT32:
      return JS_NewUint32 (ctx, g_variant_get_uint32 (value));
    case G_VARIANT_CLASS_INT64:
    {
      gint64 v = g_variant_get_int64 (value);
      if (v >= -GUM_QJS_MAX_SAFE_INT && v <= GUM_QJS_MAX_SAFE_INT)
        return JS_NewInt64 (ctx, v);
      return JS_NewBigInt64 (ctx, v);
    }
    case G_VARIANT_CLASS_UINT64:
    {
      guint64 u = g_variant_get_uint64 (value);
      if (u <= GUM_QJS_MAX_SAFE_UINT)
        return JS_NewInt64 (ctx, (int64_t) u);
      return JS_NewBigUint64 (ctx, u);
    }
    case G_VARIANT_CLASS_DOUBLE:
      return JS_NewFloat64 (ctx, g_variant_get_double (value));
    case G_VARIANT_CLASS_STRING:
    case G_VARIANT_CLASS_OBJECT_PATH:
    case G_VARIANT_CLASS_SIGNATURE:
    {
      gsize len = 0;
      const char * s = g_variant_get_string (value, &len);
      return JS_NewStringLen (ctx, s, len);
    }
    case G_VARIANT_CLASS_ARRAY:
    {
      if (g_variant_type_equal (t, G_VARIANT_TYPE_BYTESTRING))
      {
        gsize len = 0;
        gconstpointer data = g_variant_get_fixed_array (value, &len, 1);
        return JS_NewArrayBufferCopy (ctx, data, (size_t) len);
      }
      if (g_variant_type_is_dict_entry (g_variant_type_element (t)))
      {
        JSValue obj = JS_NewObject (ctx);
        GVariantIter iter;
        GVariant * entry = NULL;

        g_variant_iter_init (&iter, value);
        while ((entry = g_variant_iter_next_value (&iter)) != NULL)
        {
          GVariant * kv = g_variant_get_child_value (entry, 0);
          GVariant * vv = g_variant_get_child_value (entry, 1);
          const GVariantType * kt = g_variant_get_type (kv);
          JSValue jv = gum_qjs_variant_to_js (ctx, vv);

          if (variant_type_is_string_like (kt))
          {
            JS_DefinePropertyValueStr (ctx, obj,
                g_variant_get_string (kv, NULL), jv, JS_PROP_C_W_E);
          }
          else
          {
            gchar * printed = g_variant_print (kv, FALSE);
            JS_DefinePropertyValueStr (ctx, obj, printed, jv, JS_PROP_C_W_E);
            g_free (printed);
          }

          g_variant_unref (kv);
          g_variant_unref (vv);
          g_variant_unref (entry);
        }
        return obj;
      }
      /* fall through to generic array */
    }
    /* FALLTHROUGH */
    case G_VARIANT_CLASS_TUPLE:
    {
      gsize n = g_variant_n_children (value);
      JSValue arr = JS_NewArray (ctx);
      for (gsize i = 0; i < n; i++)
      {
        GVariant * c = g_variant_get_child_value (value, i);
        JS_DefinePropertyValueUint32 (ctx, arr, (uint32_t) i,
            gum_qjs_variant_to_js (ctx, c), JS_PROP_C_W_E);
        g_variant_unref (c);
      }
      return arr;
    }
    default:
      return JS_UNDEFINED;
  }
}

JSValue
gum_qjs_variant_take_to_js (JSContext * ctx,
                            GVariant * value)
{
  JSValue res;

  if (value == NULL)
    return JS_NULL;

  g_variant_take_ref (value);
  res = gum_qjs_variant_to_js (ctx, value);
  g_variant_unref (value);
  return res;
}

static GVariant *
js_bigint_to_variant (JSContext * ctx,
                      JSValueConst val,
                      GError ** error)
{
  /* QuickJS-NG JS_ToBigInt64 wraps mod 2^64 without error; parse decimal string strictly. */
  const char * s = JS_ToCString (ctx, val);
  gchar * end = NULL;
  GVariant * res = NULL;

  if (s == NULL)
  {
    variant_set_js_exception_error (ctx, "failed to read BigInt", error);
    return NULL;
  }

  errno = 0;
  if (s[0] == '-')
  {
    gint64 i64 = g_ascii_strtoll (s, &end, 10);
    if (errno != ERANGE && end != NULL && *end == '\0')
      res = g_variant_ref_sink (g_variant_new_int64 (i64));
  }
  else
  {
    guint64 u64 = g_ascii_strtoull (s, &end, 10);
    if (errno != ERANGE && end != NULL && *end == '\0')
    {
      res = (u64 <= (guint64) G_MAXINT64)
          ? g_variant_ref_sink (g_variant_new_int64 ((gint64) u64))
          : g_variant_ref_sink (g_variant_new_uint64 (u64));
    }
  }
  JS_FreeCString (ctx, s);

  if (res == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "BigInt out of 64-bit range");
  }
  return res;
}

static GVariant *
js_to_variant_depth (JSContext * ctx,
                     JSValueConst value,
                     guint depth,
                     GError ** error)
{
  GumQuickCore * core;

  if (depth > GUM_QJS_VARIANT_MAX_DEPTH)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "JS value exceeds maximum nesting depth (possible cycle)");
    return NULL;
  }

  if (JS_IsUndefined (value) || JS_IsNull (value))
    return NULL;

  if (JS_IsBool (value))
    return g_variant_ref_sink (g_variant_new_boolean (JS_ToBool (ctx, value) > 0));

  if (JS_IsNumber (value))
  {
    double d = 0;
    if (JS_ToFloat64 (ctx, &d, value) != 0)
    {
      variant_set_js_exception_error (ctx, "failed to convert JS number", error);
      return NULL;
    }
    if (isfinite (d) && floor (d) == d && !(d == 0.0 && signbit (d)))
    {
      if (d >= (double) G_MININT32 && d <= (double) G_MAXINT32)
        return g_variant_ref_sink (g_variant_new_int32 ((gint32) d));
      if (d >= -GUM_QJS_MAX_SAFE_INT_D && d <= GUM_QJS_MAX_SAFE_INT_D)
        return g_variant_ref_sink (g_variant_new_int64 ((gint64) d));
    }
    return g_variant_ref_sink (g_variant_new_double (d));
  }

  if (JS_IsBigInt (ctx, value))
    return js_bigint_to_variant (ctx, value, error);

  if (JS_IsString (value))
  {
    size_t len = 0;
    const char * s = JS_ToCStringLen (ctx, &len, value);
    GVariant * v;
    if (s == NULL)
    {
      variant_set_js_exception_error (ctx, "failed to read JS string", error);
      return NULL;
    }
    if (!variant_validate_utf8_no_nul (s, len,
        "string contains embedded NUL byte", "invalid UTF-8 string", error))
    {
      JS_FreeCString (ctx, s);
      return NULL;
    }
    v = g_variant_ref_sink (g_variant_new_string (s));
    JS_FreeCString (ctx, s);
    return v;
  }

  core = JS_GetContextOpaque (ctx);

  if (JS_IsObject (value) && !JS_IsFunction (ctx, value))
  {
    if (core != NULL)
    {
      GumQuickInt64 * qi64 = JS_GetOpaque (value, core->int64_class);
      if (qi64 != NULL)
        return g_variant_ref_sink (g_variant_new_int64 (qi64->value));

      GumQuickUInt64 * qu64 = JS_GetOpaque (value, core->uint64_class);
      if (qu64 != NULL)
        return g_variant_ref_sink (g_variant_new_uint64 (qu64->value));

      GumQuickNativePointer * qptr =
          JS_GetOpaque (value, core->native_pointer_class);
      if (qptr != NULL)
        return g_variant_ref_sink (
            g_variant_new_uint64 ((guint64) (uintptr_t) qptr->value));
    }

    /* ArrayBuffer / TypedArray / DataView -> GVariant 'ay' */
    {
      GBytes * b = NULL;
      if (_gum_quick_buffer_view_get (ctx, value, &b))
      {
        GVariant * v = g_variant_ref_sink (
            g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING, b, TRUE));
        g_bytes_unref (b);
        return v;
      }
      if (JS_HasException (ctx))
      {
        variant_set_js_exception_error (ctx, "invalid or detached buffer",
            error);
        return NULL;
      }
    }

    if (JS_IsArray (value))
    {
      JSValue len_val = JS_GetPropertyStr (ctx, value, "length");
      uint32_t len = 0;
      GVariantBuilder b;

      if (JS_IsException (len_val) || JS_ToUint32 (ctx, &len, len_val) != 0)
      {
        JS_FreeValue (ctx, len_val);
        variant_set_js_exception_error (ctx, "failed to read array length",
            error);
        return NULL;
      }
      JS_FreeValue (ctx, len_val);

      g_variant_builder_init (&b, G_VARIANT_TYPE ("av"));
      for (uint32_t i = 0; i < len; i++)
      {
        JSValue elem = JS_GetPropertyUint32 (ctx, value, i);
        GError * local_err = NULL;
        GVariant * child;

        if (JS_IsException (elem))
        {
          g_variant_builder_clear (&b);
          variant_set_js_exception_error (ctx, "failed to read array element",
              error);
          return NULL;
        }
        child = js_to_variant_depth (ctx, elem, depth + 1, &local_err);
        JS_FreeValue (ctx, elem);
        if (local_err != NULL)
        {
          g_variant_builder_clear (&b);
          g_propagate_error (error, local_err);
          return NULL;
        }
        if (child == NULL)
          child = g_variant_ref_sink (
              g_variant_new_maybe (G_VARIANT_TYPE_VARIANT, NULL));
        g_variant_builder_add (&b, "v", child);
        g_variant_unref (child);
      }
      return g_variant_ref_sink (g_variant_builder_end (&b));
    }

    {
      JSPropertyEnum * props = NULL;
      uint32_t count = 0;
      GVariantBuilder b;

      if (JS_GetOwnPropertyNames (ctx, &props, &count, value,
          JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0)
      {
        variant_set_js_exception_error (ctx,
            "failed to enumerate object properties", error);
        return NULL;
      }

      g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
      for (uint32_t i = 0; i < count; i++)
      {
        JSValue kstr = JS_AtomToString (ctx, props[i].atom);
        size_t klen = 0;
        const char * k = NULL;
        JSValue pv;
        GError * local_err = NULL;
        GVariant * child;

        if (!JS_IsException (kstr))
          k = JS_ToCStringLen (ctx, &klen, kstr);
        JS_FreeValue (ctx, kstr);

        if (k == NULL)
        {
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          variant_set_js_exception_error (ctx, "failed to read property name",
              error);
          return NULL;
        }
        if (!_gum_quick_utf8_validate ((const guint8 *) k, klen,
            GUM_UTF8_VALIDATE_NO_NUL, NULL))
        {
          JS_FreeCString (ctx, k);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid UTF-8 object property key");
          return NULL;
        }

        pv = JS_GetProperty (ctx, value, props[i].atom);
        if (JS_IsException (pv))
        {
          JS_FreeCString (ctx, k);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          variant_set_js_exception_error (ctx, "failed to read property value",
              error);
          return NULL;
        }

        child = js_to_variant_depth (ctx, pv, depth + 1, &local_err);
        JS_FreeValue (ctx, pv);
        if (local_err != NULL)
        {
          JS_FreeCString (ctx, k);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          g_propagate_error (error, local_err);
          return NULL;
        }

        if (child == NULL)
          child = g_variant_ref_sink (
              g_variant_new_maybe (G_VARIANT_TYPE_VARIANT, NULL));
        g_variant_builder_add (&b, "{sv}", k, child);
        g_variant_unref (child);
        JS_FreeCString (ctx, k);
      }

      JS_FreePropertyEnum (ctx, props, count);
      return g_variant_ref_sink (g_variant_builder_end (&b));
    }
  }

  g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
      "unsupported JS value type for GVariant conversion");
  return NULL;
}

GVariant *
gum_qjs_js_to_variant (JSContext * ctx,
                       JSValueConst value,
                       GError ** error)
{
  return js_to_variant_depth (ctx, value, 0, error);
}

static GVariant *
js_to_variant_string_like (JSContext * ctx,
                           JSValueConst val,
                           const GVariantType * t,
                           GError ** error)
{
  size_t len = 0;
  const char * s = JS_ToCStringLen (ctx, &len, val);
  GVariant * v = NULL;

  if (s == NULL)
  {
    variant_set_js_exception_error (ctx, "expected string value", error);
    return NULL;
  }

  if (!variant_validate_utf8_no_nul (s, len,
      "string contains embedded NUL byte", "invalid UTF-8 string", error))
  {
    /* error already populated */
  }
  else if (g_variant_type_equal (t, G_VARIANT_TYPE_OBJECT_PATH))
  {
    if (!g_variant_is_object_path (s))
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus object path '%s'", s);
    else
      v = g_variant_ref_sink (g_variant_new_object_path (s));
  }
  else if (g_variant_type_equal (t, G_VARIANT_TYPE_SIGNATURE))
  {
    if (!g_variant_is_signature (s))
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus signature '%s'", s);
    else
      v = g_variant_ref_sink (g_variant_new_signature (s));
  }
  else
  {
    v = g_variant_ref_sink (g_variant_new_string (s));
  }

  JS_FreeCString (ctx, s);
  return v;
}

static GVariant *
js_to_variant_typed_depth (JSContext * ctx,
                           JSValueConst val,
                           const GVariantType * t,
                           GumQuickCore * core,
                           guint depth,
                           GError ** error)
{
  if (depth > GUM_QJS_VARIANT_MAX_DEPTH)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "JS value exceeds maximum nesting depth (possible cycle)");
    return NULL;
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_BOOLEAN))
  {
    int b = JS_ToBool (ctx, val);
    if (b < 0)
    {
      variant_set_js_exception_error (ctx, "expected boolean", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_boolean (b > 0));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_BYTE))
  {
    uint32_t u = 0;
    if (JS_ToUint32 (ctx, &u, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected byte", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_byte ((guchar) (u & 0xFF)));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_INT16))
  {
    int32_t i = 0;
    if (JS_ToInt32 (ctx, &i, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected int16", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int16 ((gint16) i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT16))
  {
    uint32_t u = 0;
    if (JS_ToUint32 (ctx, &u, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected uint16", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_uint16 ((guint16) u));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_INT32))
  {
    int32_t i = 0;
    if (JS_ToInt32 (ctx, &i, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected int32", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int32 (i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT32))
  {
    uint32_t u = 0;
    if (JS_ToUint32 (ctx, &u, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected uint32", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_uint32 (u));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_INT64))
  {
    gint64 i = 0;
    if (!_gum_quick_int64_get (ctx, val, core, &i))
    {
      variant_set_js_exception_error (ctx, "expected int64", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int64 (i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT64))
  {
    guint64 u = 0;
    if (!_gum_quick_uint64_get (ctx, val, core, &u))
    {
      variant_set_js_exception_error (ctx, "expected uint64", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_uint64 (u));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_DOUBLE))
  {
    double d = 0;
    if (JS_ToFloat64 (ctx, &d, val) != 0)
    {
      variant_set_js_exception_error (ctx, "expected double", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_double (d));
  }
  if (variant_type_is_string_like (t))
    return js_to_variant_string_like (ctx, val, t, error);
  if (g_variant_type_equal (t, G_VARIANT_TYPE_BYTESTRING))
  {
    GBytes * b = NULL;
    if (!_gum_quick_bytes_parse (ctx, val, core, &b))
    {
      variant_set_js_exception_error (ctx,
          "expected buffer-like value for bytestring", error);
      return NULL;
    }
    GVariant * v = g_variant_ref_sink (
        g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING, b, TRUE));
    g_bytes_unref (b);
    return v;
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_VARIANT))
  {
    GVariant * inner = NULL;
    if (JS_IsNull (val) || JS_IsUndefined (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "D-Bus variant cannot be null or undefined");
      return NULL;
    }
    if (JS_IsBool (val))
    {
      inner = g_variant_ref_sink (
          g_variant_new_boolean (JS_ToBool (ctx, val) > 0));
    }
    else if (JS_IsNumber (val))
    {
      double d = 0;
      if (JS_ToFloat64 (ctx, &d, val) != 0)
      {
        variant_set_js_exception_error (ctx, "expected number", error);
        return NULL;
      }
      if (isfinite (d) && floor (d) == d && !(d == 0.0 && signbit (d)))
      {
        if (d >= (double) G_MININT32 && d <= (double) G_MAXINT32)
          inner = g_variant_ref_sink (g_variant_new_int32 ((gint32) d));
        else if (d >= -9007199254740991.0 && d <= 9007199254740991.0)
          inner = g_variant_ref_sink (g_variant_new_int64 ((gint64) d));
        else
          inner = g_variant_ref_sink (g_variant_new_double (d));
      }
      else
      {
        inner = g_variant_ref_sink (g_variant_new_double (d));
      }
    }
    else if (JS_IsBigInt (ctx, val))
    {
      inner = js_bigint_to_variant (ctx, val, error);
      if (inner == NULL)
        return NULL;
    }
    else if (JS_IsArray (val))
    {
      inner = js_to_variant_typed_depth (ctx, val, G_VARIANT_TYPE ("av"),
          core, depth + 1, error);
      if (inner == NULL)
        return NULL;
    }
    else if (JS_IsObject (val) && !JS_IsFunction (ctx, val))
    {
      GBytes * b = NULL;
      if (core != NULL)
      {
        GumQuickInt64 * qi64 = JS_GetOpaque (val, core->int64_class);
        if (qi64 != NULL)
          inner = g_variant_ref_sink (g_variant_new_int64 (qi64->value));
        if (inner == NULL)
        {
          GumQuickUInt64 * qu64 = JS_GetOpaque (val, core->uint64_class);
          if (qu64 != NULL)
            inner = g_variant_ref_sink (g_variant_new_uint64 (qu64->value));
        }
        if (inner == NULL)
        {
          GumQuickNativePointer * qptr =
              JS_GetOpaque (val, core->native_pointer_class);
          if (qptr != NULL)
            inner = g_variant_ref_sink (
                g_variant_new_uint64 ((guint64) (uintptr_t) qptr->value));
        }
      }

      if (inner == NULL)
      {
        if (_gum_quick_buffer_view_get (ctx, val, &b))
        {
          inner = g_variant_ref_sink (
              g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING, b, TRUE));
          g_bytes_unref (b);
        }
        else if (JS_HasException (ctx))
        {
          variant_set_js_exception_error (ctx, "invalid or detached buffer",
              error);
          return NULL;
        }
        else
        {
          inner = js_to_variant_typed_depth (ctx, val, G_VARIANT_TYPE ("a{sv}"),
              core, depth + 1, error);
        }
      }
      if (inner == NULL)
        return NULL;
    }
    else if (JS_IsString (val))
    {
      inner = js_to_variant_string_like (ctx, val, G_VARIANT_TYPE_STRING, error);
      if (inner == NULL)
        return NULL;
    }
    else
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "unsupported JS value type for D-Bus variant");
      return NULL;
    }
    GVariant * boxed = g_variant_ref_sink (g_variant_new_variant (inner));
    g_variant_unref (inner);
    return boxed;
  }
  if (g_variant_type_is_tuple (t))
  {
    GVariantBuilder b;
    const GVariantType * elem = g_variant_type_first (t);
    uint32_t idx = 0;
    g_variant_builder_init (&b, t);
    while (elem != NULL)
    {
      JSValue item = JS_GetPropertyUint32 (ctx, val, idx++);
      if (JS_IsException (item))
      {
        g_variant_builder_clear (&b);
        variant_set_js_exception_error (ctx, "failed to read tuple element",
            error);
        return NULL;
      }
      GVariant * child = js_to_variant_typed_depth (ctx, item, elem,
          core, depth + 1, error);
      JS_FreeValue (ctx, item);
      if (child == NULL)
      {
        g_variant_builder_clear (&b);
        return NULL;
      }
      g_variant_builder_add_value (&b, child);
      g_variant_unref (child);
      elem = g_variant_type_next (elem);
    }
    return g_variant_ref_sink (g_variant_builder_end (&b));
  }
  if (g_variant_type_is_array (t))
  {
    const GVariantType * elem = g_variant_type_element (t);
    if (g_variant_type_is_dict_entry (elem))
    {
      const GVariantType * kt = g_variant_type_key (elem);
      const GVariantType * vt = g_variant_type_value (elem);
      GVariantBuilder b;
      JSPropertyEnum * props = NULL;
      uint32_t count = 0;

      if (!JS_IsObject (val) || JS_IsFunction (ctx, val))
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "expected object for dictionary");
        return NULL;
      }

      g_variant_builder_init (&b, t);
      if (JS_GetOwnPropertyNames (ctx, &props, &count, val,
          JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0)
      {
        g_variant_builder_clear (&b);
        variant_set_js_exception_error (ctx, "failed to enumerate dictionary",
            error);
        return NULL;
      }
      for (uint32_t i = 0; i < count; i++)
      {
        JSValue kjs = JS_AtomToString (ctx, props[i].atom);
        GVariant * kv = NULL;
        if (g_variant_type_equal (kt, G_VARIANT_TYPE_BOOLEAN))
        {
          const char * ks = JS_ToCString (ctx, kjs);
          gboolean bv = (ks != NULL && g_strcmp0 (ks, "true") == 0);
          JS_FreeCString (ctx, ks);
          kv = g_variant_ref_sink (g_variant_new_boolean (bv));
        }
        else if (g_variant_type_equal (kt, G_VARIANT_TYPE_INT64))
        {
          gint64 ki = 0;
          if (_gum_quick_int64_parse (ctx, kjs, core, &ki))
            kv = g_variant_ref_sink (g_variant_new_int64 (ki));
          else
            variant_set_js_exception_error (ctx, "expected int64 dictionary key",
                error);
        }
        else if (g_variant_type_equal (kt, G_VARIANT_TYPE_UINT64))
        {
          guint64 ku = 0;
          if (_gum_quick_uint64_parse (ctx, kjs, core, &ku))
            kv = g_variant_ref_sink (g_variant_new_uint64 (ku));
          else
            variant_set_js_exception_error (ctx, "expected uint64 dictionary key",
                error);
        }
        else
        {
          kv = js_to_variant_typed_depth (ctx, kjs, kt, core, depth + 1, error);
        }
        JS_FreeValue (ctx, kjs);
        if (kv == NULL)
        {
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          return NULL;
        }
        JSValue pv = JS_GetProperty (ctx, val, props[i].atom);
        if (JS_IsException (pv))
        {
          g_variant_unref (kv);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          variant_set_js_exception_error (ctx, "failed to read dictionary value",
              error);
          return NULL;
        }
        GVariant * cv = js_to_variant_typed_depth (ctx, pv, vt,
            core, depth + 1, error);
        JS_FreeValue (ctx, pv);
        if (cv == NULL)
        {
          g_variant_unref (kv);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          return NULL;
        }
        GVariant * de = g_variant_ref_sink (g_variant_new_dict_entry (kv, cv));
        g_variant_builder_add_value (&b, de);
        g_variant_unref (kv);
        g_variant_unref (cv);
        g_variant_unref (de);
      }
      JS_FreePropertyEnum (ctx, props, count);
      return g_variant_ref_sink (g_variant_builder_end (&b));
    }

    guint len = 0;
    GVariantBuilder b;
    if (!_gum_quick_array_get_length (ctx, val, core, &len))
    {
      variant_set_js_exception_error (ctx, "expected array for GVariant array",
          error);
      return NULL;
    }
    g_variant_builder_init (&b, t);
    for (guint i = 0; i < len; i++)
    {
      JSValue item = JS_GetPropertyUint32 (ctx, val, i);
      if (JS_IsException (item))
      {
        g_variant_builder_clear (&b);
        variant_set_js_exception_error (ctx, "failed to read array element",
            error);
        return NULL;
      }
      GVariant * child = js_to_variant_typed_depth (ctx, item, elem,
          core, depth + 1, error);
      JS_FreeValue (ctx, item);
      if (child == NULL)
      {
        g_variant_builder_clear (&b);
        return NULL;
      }
      g_variant_builder_add_value (&b, child);
      g_variant_unref (child);
    }
    return g_variant_ref_sink (g_variant_builder_end (&b));
  }

  g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
      "unsupported GVariant signature");
  return NULL;
}

GVariant *
_gum_quick_js_to_variant_typed (JSContext * ctx,
                                JSValueConst val,
                                const GVariantType * t,
                                GumQuickCore * core,
                                GError ** error)
{
  return js_to_variant_typed_depth (ctx, val, t, core, 0, error);
}
