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

#define GUM_QUICK_VARIANT_MAX_DEPTH     64
#define GUM_QUICK_VARIANT_MAX_ARRAY_LEN (1024 * 1024)
#define GUM_QUICK_MAX_SAFE_INT          ((gint64) 9007199254740991LL)
#define GUM_QUICK_MAX_SAFE_UINT         ((guint64) 9007199254740991ULL)
#define GUM_QUICK_MAX_SAFE_INT_D        9007199254740991.0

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

static JSValue
gum_quick_variant_to_js_depth (JSContext * ctx,
                               GVariant * value,
                               guint depth)
{
  const GVariantType * t;

  if (value == NULL)
    return JS_NULL;
  if (depth > GUM_QUICK_VARIANT_MAX_DEPTH)
    return JS_ThrowRangeError (ctx, "GVariant exceeds maximum nesting depth");

  t = g_variant_get_type (value);

  switch (g_variant_classify (value))
  {
    case G_VARIANT_CLASS_VARIANT:
    {
      GVariant * inner = g_variant_get_variant (value);
      JSValue r = gum_quick_variant_to_js_depth (ctx, inner, depth + 1);
      g_variant_unref (inner);
      return r;
    }
    case G_VARIANT_CLASS_MAYBE:
    {
      GVariant * inner = g_variant_get_maybe (value);
      JSValue r;
      if (inner == NULL)
        return JS_NULL;
      r = gum_quick_variant_to_js_depth (ctx, inner, depth + 1);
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
    case G_VARIANT_CLASS_HANDLE:
      return JS_NewInt32 (ctx, g_variant_get_handle (value));
    case G_VARIANT_CLASS_INT64:
    {
      gint64 v = g_variant_get_int64 (value);
      if (v >= -GUM_QUICK_MAX_SAFE_INT && v <= GUM_QUICK_MAX_SAFE_INT)
        return JS_NewInt64 (ctx, v);
      return JS_NewBigInt64 (ctx, v);
    }
    case G_VARIANT_CLASS_UINT64:
    {
      guint64 u = g_variant_get_uint64 (value);
      if (u <= GUM_QUICK_MAX_SAFE_UINT)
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

        if (JS_IsException (obj))
          return JS_EXCEPTION;

        g_variant_iter_init (&iter, value);
        while ((entry = g_variant_iter_next_value (&iter)) != NULL)
        {
          GVariant * kv = g_variant_get_child_value (entry, 0);
          GVariant * vv = g_variant_get_child_value (entry, 1);
          const GVariantType * kt = g_variant_get_type (kv);
          JSValue jv = gum_quick_variant_to_js_depth (ctx, vv, depth + 1);
          int rc;

          if (JS_IsException (jv))
          {
            g_variant_unref (kv);
            g_variant_unref (vv);
            g_variant_unref (entry);
            JS_FreeValue (ctx, obj);
            return JS_EXCEPTION;
          }

          if (variant_type_is_string_like (kt))
          {
            rc = JS_DefinePropertyValueStr (ctx, obj,
                g_variant_get_string (kv, NULL), jv, JS_PROP_C_W_E);
          }
          else
          {
            gchar * printed = g_variant_print (kv, FALSE);
            rc = JS_DefinePropertyValueStr (ctx, obj, printed, jv,
                JS_PROP_C_W_E);
            g_free (printed);
          }

          g_variant_unref (kv);
          g_variant_unref (vv);
          g_variant_unref (entry);
          if (rc < 0)
          {
            JS_FreeValue (ctx, obj);
            return JS_EXCEPTION;
          }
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
      if (JS_IsException (arr))
        return JS_EXCEPTION;
      for (gsize i = 0; i < n; i++)
      {
        GVariant * c = g_variant_get_child_value (value, i);
        JSValue jv = gum_quick_variant_to_js_depth (ctx, c, depth + 1);
        g_variant_unref (c);
        if (JS_IsException (jv) ||
            JS_DefinePropertyValueUint32 (ctx, arr, (uint32_t) i, jv,
                JS_PROP_C_W_E) < 0)
        {
          JS_FreeValue (ctx, arr);
          return JS_EXCEPTION;
        }
      }
      return arr;
    }
    default:
      return JS_UNDEFINED;
  }
}

JSValue
gum_quick_variant_to_js (JSContext * ctx,
                         GVariant * value)
{
  return gum_quick_variant_to_js_depth (ctx, value, 0);
}

JSValue
gum_quick_variant_take_to_js (JSContext * ctx,
                            GVariant * value)
{
  JSValue res;

  if (value == NULL)
    return JS_NULL;

  g_variant_take_ref (value);
  res = gum_quick_variant_to_js (ctx, value);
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
js_number_to_auto_variant (JSContext * ctx,
                           JSValueConst value,
                           GError ** error)
{
  double d = 0.0;
  if (JS_ToFloat64 (ctx, &d, value) != 0)
  {
    variant_set_js_exception_error (ctx, "failed to convert JS number", error);
    return NULL;
  }
  if (isfinite (d) && floor (d) == d && !(d == 0.0 && signbit (d)))
  {
    if (d >= (double) G_MININT32 && d <= (double) G_MAXINT32)
      return g_variant_ref_sink (g_variant_new_int32 ((gint32) d));
    if (d >= -GUM_QUICK_MAX_SAFE_INT_D && d <= GUM_QUICK_MAX_SAFE_INT_D)
      return g_variant_ref_sink (g_variant_new_int64 ((gint64) d));
  }
  return g_variant_ref_sink (g_variant_new_double (d));
}

static GVariant *
js_to_variant_depth (JSContext * ctx,
                     JSValueConst value,
                     guint depth,
                     GError ** error)
{
  if (depth > GUM_QUICK_VARIANT_MAX_DEPTH)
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
    return js_number_to_auto_variant (ctx, value, error);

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

  if (JS_IsObject (value) && !JS_IsFunction (ctx, value))
  {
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

      if (len > GUM_QUICK_VARIANT_MAX_ARRAY_LEN)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "JS array exceeds maximum GVariant length");
        return NULL;
      }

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

    /* ArrayBuffer / SharedArrayBuffer / TypedArray / DataView -> GVariant 'ay' */
    {
      GumQuickBufferSpan span;
      if (_gum_quick_buffer_span_get (ctx, value, JS_GetContextOpaque (ctx),
          &span))
      {
        GVariant * v = g_variant_ref_sink (g_variant_new_fixed_array (
            G_VARIANT_TYPE_BYTE, span.data != NULL ? (gconstpointer) span.data : "",
            span.size, 1));
        _gum_quick_buffer_span_release (ctx, &span);
        return v;
      }
      if (JS_HasException (ctx))
      {
        variant_set_js_exception_error (ctx, "invalid or detached buffer",
            error);
        return NULL;
      }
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
gum_quick_js_to_variant (JSContext * ctx,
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
  const char * s;
  GVariant * v = NULL;

  if (!JS_IsString (val))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "expected string value");
    return NULL;
  }

  s = JS_ToCStringLen (ctx, &len, val);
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
js_dict_key_to_variant (JSContext * ctx,
                        JSValueConst kjs,
                        const GVariantType * kt,
                        GumQuickCore * core,
                        GError ** error)
{
  if (variant_type_is_string_like (kt))
    return js_to_variant_string_like (ctx, kjs, kt, error);

  if (g_variant_type_equal (kt, G_VARIANT_TYPE_BOOLEAN))
  {
    const char * ks = JS_ToCString (ctx, kjs);
    GVariant * kv = NULL;

    if (ks == NULL)
    {
      variant_set_js_exception_error (ctx, "expected boolean dictionary key",
          error);
      return NULL;
    }
    if (strcmp (ks, "true") == 0)
      kv = g_variant_ref_sink (g_variant_new_boolean (TRUE));
    else if (strcmp (ks, "false") == 0)
      kv = g_variant_ref_sink (g_variant_new_boolean (FALSE));
    else
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid boolean dictionary key '%s'", ks);
    JS_FreeCString (ctx, ks);
    return kv;
  }

  if (g_variant_type_equal (kt, G_VARIANT_TYPE_BYTE) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_UINT16) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_UINT32) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_UINT64))
  {
    guint64 ku = 0;
    if (!_gum_quick_uint64_parse (ctx, kjs, core, &ku))
    {
      variant_set_js_exception_error (ctx, "expected unsigned integer key",
          error);
      return NULL;
    }
    if (g_variant_type_equal (kt, G_VARIANT_TYPE_BYTE))
    {
      if (ku > G_MAXUINT8)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "byte dictionary key out of range");
        return NULL;
      }
      return g_variant_ref_sink (g_variant_new_byte ((guchar) ku));
    }
    if (g_variant_type_equal (kt, G_VARIANT_TYPE_UINT16))
    {
      if (ku > G_MAXUINT16)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "uint16 dictionary key out of range");
        return NULL;
      }
      return g_variant_ref_sink (g_variant_new_uint16 ((guint16) ku));
    }
    if (g_variant_type_equal (kt, G_VARIANT_TYPE_UINT32))
    {
      if (ku > G_MAXUINT32)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "uint32 dictionary key out of range");
        return NULL;
      }
      return g_variant_ref_sink (g_variant_new_uint32 ((guint32) ku));
    }
    return g_variant_ref_sink (g_variant_new_uint64 (ku));
  }

  if (g_variant_type_equal (kt, G_VARIANT_TYPE_INT16) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_INT32) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_HANDLE) ||
      g_variant_type_equal (kt, G_VARIANT_TYPE_INT64))
  {
    gint64 ki = 0;
    if (!_gum_quick_int64_parse (ctx, kjs, core, &ki))
    {
      variant_set_js_exception_error (ctx, "expected integer key", error);
      return NULL;
    }
    if (g_variant_type_equal (kt, G_VARIANT_TYPE_INT16))
    {
      if (ki < G_MININT16 || ki > G_MAXINT16)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "int16 dictionary key out of range");
        return NULL;
      }
      return g_variant_ref_sink (g_variant_new_int16 ((gint16) ki));
    }
    if (g_variant_type_equal (kt, G_VARIANT_TYPE_INT32) ||
        g_variant_type_equal (kt, G_VARIANT_TYPE_HANDLE))
    {
      if (ki < G_MININT32 || ki > G_MAXINT32)
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "int32 dictionary key out of range");
        return NULL;
      }
      return g_variant_type_equal (kt, G_VARIANT_TYPE_HANDLE)
          ? g_variant_ref_sink (g_variant_new_handle ((gint32) ki))
          : g_variant_ref_sink (g_variant_new_int32 ((gint32) ki));
    }
    return g_variant_ref_sink (g_variant_new_int64 (ki));
  }

  if (g_variant_type_equal (kt, G_VARIANT_TYPE_DOUBLE))
  {
    const char * ks = JS_ToCString (ctx, kjs);
    gchar * end = NULL;
    double d;

    if (ks == NULL)
    {
      variant_set_js_exception_error (ctx, "expected double dictionary key",
          error);
      return NULL;
    }
    d = g_ascii_strtod (ks, &end);
    if (end == ks || *end != '\0' || g_ascii_isspace (ks[0]))
    {
      JS_FreeCString (ctx, ks);
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid double dictionary key");
      return NULL;
    }
    JS_FreeCString (ctx, ks);
    return g_variant_ref_sink (g_variant_new_double (d));
  }

  g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
      "unsupported GVariant dictionary key type");
  return NULL;
}

static GVariant *
js_to_variant_typed_depth (JSContext * ctx,
                           JSValueConst val,
                           const GVariantType * t,
                           GumQuickCore * core,
                           guint depth,
                           GError ** error)
{
  if (depth > GUM_QUICK_VARIANT_MAX_DEPTH)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "JS value exceeds maximum nesting depth (possible cycle)");
    return NULL;
  }
  if (g_variant_type_is_maybe (t))
  {
    const GVariantType * elem = g_variant_type_element (t);
    GVariant * child;

    if (JS_IsNull (val) || JS_IsUndefined (val))
      return g_variant_ref_sink (g_variant_new_maybe (elem, NULL));

    child = js_to_variant_typed_depth (ctx, val, elem, core, depth + 1, error);
    if (child == NULL)
      return NULL;
    GVariant * wrapped = g_variant_ref_sink (g_variant_new_maybe (elem, child));
    g_variant_unref (child);
    return wrapped;
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_BOOLEAN))
  {
    if (!JS_IsBool (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected boolean");
      return NULL;
    }
    return g_variant_ref_sink (
        g_variant_new_boolean (JS_VALUE_GET_BOOL (val)));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_BYTE))
  {
    guint u = 0;
    if (!_gum_quick_uint_get (ctx, val, &u) || u > G_MAXUINT8)
    {
      variant_set_js_exception_error (ctx, "expected byte in [0, 255]", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_byte ((guchar) u));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_INT16))
  {
    gint i = 0;
    if (!_gum_quick_int_get (ctx, val, &i) || i < G_MININT16 || i > G_MAXINT16)
    {
      variant_set_js_exception_error (ctx, "expected int16", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int16 ((gint16) i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT16))
  {
    guint u = 0;
    if (!_gum_quick_uint_get (ctx, val, &u) || u > G_MAXUINT16)
    {
      variant_set_js_exception_error (ctx, "expected uint16", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_uint16 ((guint16) u));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_INT32))
  {
    gint i = 0;
    if (!_gum_quick_int_get (ctx, val, &i))
    {
      variant_set_js_exception_error (ctx, "expected int32", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int32 ((gint32) i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_HANDLE))
  {
    gint i = 0;
    if (!_gum_quick_int_get (ctx, val, &i))
    {
      variant_set_js_exception_error (ctx, "expected int32 handle", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_handle ((gint32) i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT32))
  {
    guint u = 0;
    if (!_gum_quick_uint_get (ctx, val, &u))
    {
      variant_set_js_exception_error (ctx, "expected uint32", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_uint32 ((guint32) u));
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
    gdouble d = 0.0;
    if (!_gum_quick_float64_get (ctx, val, &d))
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
          g_variant_new_boolean (JS_VALUE_GET_BOOL (val)));
    }
    else if (JS_IsNumber (val))
    {
      inner = js_number_to_auto_variant (ctx, val, error);
      if (inner == NULL)
        return NULL;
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
      GumQuickBufferSpan span;
      if (_gum_quick_buffer_span_get (ctx, val, core, &span))
      {
        inner = g_variant_ref_sink (g_variant_new_fixed_array (
            G_VARIANT_TYPE_BYTE, span.data != NULL ? (gconstpointer) span.data : "",
            span.size, 1));
        _gum_quick_buffer_span_release (ctx, &span);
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
    guint expected = (guint) g_variant_type_n_items (t);
    guint actual = 0;
    uint32_t idx = 0;

    if (!JS_IsArray (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected array for GVariant tuple");
      return NULL;
    }
    if (!_gum_quick_array_get_length (ctx, val, core, &actual))
    {
      variant_set_js_exception_error (ctx, "failed to read tuple length",
          error);
      return NULL;
    }
    if (actual != expected)
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "GVariant tuple expects %u elements, got %u", expected, actual);
      return NULL;
    }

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

      if (!JS_IsObject (val) || JS_IsArray (val) || JS_IsFunction (ctx, val))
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
        GVariant * kv;

        if (JS_IsException (kjs))
        {
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          variant_set_js_exception_error (ctx, "failed to read dictionary key",
              error);
          return NULL;
        }
        kv = js_dict_key_to_variant (ctx, kjs, kt, core, error);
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
    if (!JS_IsArray (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected array for GVariant array");
      return NULL;
    }
    if (!_gum_quick_array_get_length (ctx, val, core, &len))
    {
      variant_set_js_exception_error (ctx, "expected array for GVariant array",
          error);
      return NULL;
    }
    if (len > GUM_QUICK_VARIANT_MAX_ARRAY_LEN)
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "JS array exceeds maximum GVariant length");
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
