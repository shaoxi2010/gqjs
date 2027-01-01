/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvariant.h"

#include "gumquickvalue.h"
#include "gumquickvm-priv.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#define GUM_QUICK_VARIANT_MAX_DEPTH     64
#define GUM_QUICK_VARIANT_MAX_ARRAY_LEN (1024 * 1024)
#define GUM_QUICK_MAX_SAFE_INT          ((gint64) 9007199254740991LL)
#define GUM_QUICK_MAX_SAFE_UINT         ((guint64) 9007199254740991ULL)
#define GUM_QUICK_MAX_SAFE_INT_D        9007199254740991.0

static GVariant * js_to_variant_typed_depth (JSContext * ctx,
    JSValueConst val, const GVariantType * t, GumQuickCore * core,
    guint depth, GError ** error);

static JSValue
gum_quick_variant_wrap_proto (JSContext * ctx,
                              JSValueConst proto,
                              GumQuickCore * core,
                              GVariant * value)
{
  JSValue obj;

  if (value == NULL)
    return JS_NULL;

  obj = JS_NewObjectProtoClass (ctx, proto, core->variant->variant_class);
  if (JS_IsException (obj))
  {
    g_variant_unref (g_variant_ref_sink (value));
    return JS_EXCEPTION;
  }

  JS_SetOpaque (obj, g_variant_ref_sink (value));
  return obj;
}

JSValue
gum_quick_variant_new_object (JSContext * ctx,
                              GVariant * value)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  JSValue proto, obj;

  if (value == NULL)
    return JS_NULL;
  if (core == NULL || core->variant == NULL || core->variant->variant_class == 0)
  {
    g_variant_unref (g_variant_ref_sink (value));
    return _gum_quick_throw_literal (ctx, "Variant class is not initialized");
  }

  proto = JS_GetClassProto (ctx, core->variant->variant_class);
  obj = gum_quick_variant_wrap_proto (ctx, proto, core, value);
  JS_FreeValue (ctx, proto);
  return obj;
}

GVariant *
gum_quick_variant_peek_from_object (JSContext * ctx,
                                    JSValueConst value)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);

  if (core == NULL || core->variant == NULL || core->variant->variant_class == 0 || !JS_IsObject (value))
    return NULL;

  return JS_GetOpaque (value, core->variant->variant_class);
}

static gboolean
gum_variant_unwrap (JSContext * ctx,
                    JSValueConst val,
                    GumQuickCore * core,
                    GVariant ** out)
{
  return _gum_quick_unwrap (ctx, val, core->variant->variant_class, core,
      (gpointer *) out);
}

static void
gum_quick_variant_finalize (JSRuntime * rt,
                            JSValue val)
{
  GumQuickCore * core = JS_GetRuntimeOpaque (rt);
  GVariant * v;

  if (core == NULL || core->variant == NULL || core->variant->variant_class == 0)
    return;

  v = JS_GetOpaque (val, core->variant->variant_class);
  if (v == NULL)
    return;

  JS_SetOpaque (val, NULL);
  g_variant_unref (v);
}

static JSValue
gumjs_variant_construct (JSContext * ctx,
                         JSValueConst new_target,
                         int argc,
                         JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs args;
  const gchar * type_str;
  JSValue val;
  GError * error = NULL;
  GVariant * v;
  JSValue res;

  if (JS_IsUndefined (new_target))
    return JS_ThrowTypeError (ctx, "Variant constructor requires 'new'");

  _gum_quick_args_init (&args, ctx, argc, argv, core);
  if (!_gum_quick_args_parse (&args, "sv", &type_str, &val))
  {
    _gum_quick_args_destroy (&args);
    return JS_EXCEPTION;
  }

  if (type_str[0] == '\0' || !g_variant_type_string_is_valid (type_str))
  {
    res = gum_quick_throw (ctx, "invalid GVariant type '%s'", type_str);
    _gum_quick_args_destroy (&args);
    return res;
  }

  if (!g_variant_type_is_definite (G_VARIANT_TYPE (type_str)))
  {
    res = gum_quick_throw (ctx,
        "GVariant type '%s' must be a definite type", type_str);
    _gum_quick_args_destroy (&args);
    return res;
  }

  /* Explicit new Variant('v', existingVariant) preserves nested v-in-v boxing
   * (e.g. for D-Bus Properties.Set(ssv) on a 'v'-typed property). */
  if (g_variant_type_equal (G_VARIANT_TYPE (type_str), G_VARIANT_TYPE_VARIANT))
  {
    GVariant * existing = gum_quick_variant_peek_from_object (ctx, val);
    if (existing != NULL)
    {
      v = g_variant_ref_sink (g_variant_new_variant (existing));
    }
    else
    {
      v = _gum_quick_js_to_variant_typed (ctx, val, G_VARIANT_TYPE (type_str),
          core, &error);
    }
  }
  else
  {
    v = _gum_quick_js_to_variant_typed (ctx, val, G_VARIANT_TYPE (type_str),
        core, &error);
  }
  _gum_quick_args_destroy (&args);
  if (v == NULL)
  {
    if (JS_HasException (ctx))
    {
      g_clear_error (&error);
      return JS_EXCEPTION;
    }
    return gum_quick_throw_error (ctx, &error);
  }

  res = _gum_quick_create_instance (ctx, new_target, core->variant->variant_class, core);
  if (JS_IsException (res))
  {
    g_variant_unref (v);
    return JS_EXCEPTION;
  }
  JS_SetOpaque (res, v);
  return res;
}

static JSValue
gumjs_variant_from (JSContext * ctx,
                    JSValueConst this_val,
                    int argc,
                    JSValueConst * argv)
{
  GError * error = NULL;
  GVariant * v;
  JSValue res;

  (void) this_val;
  if (argc < 1)
    return JS_ThrowTypeError (ctx, "Variant.from requires a value argument");

  if (!_gum_quick_js_to_variant_for_js (ctx, argv[0], &v, &error))
  {
    if (JS_HasException (ctx))
    {
      g_clear_error (&error);
      return JS_EXCEPTION;
    }
    return gum_quick_throw_error (ctx, &error);
  }
  if (v == NULL)
    return _gum_quick_throw_literal (ctx,
        "cannot infer GVariant type for null or undefined (use new Variant('m*', null))");

  res = gum_quick_variant_new_object (ctx, v);
  g_variant_unref (v);
  return res;
}

static JSValue
gumjs_variant_from_bytes (JSContext * ctx,
                          JSValueConst this_val,
                          int argc,
                          JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs args;
  const gchar * type_str;
  GBytes * bytes;
  GVariant * raw, * normal;
  JSValue res;

  (void) this_val;
  _gum_quick_args_init (&args, ctx, argc, argv, core);
  if (!_gum_quick_args_parse (&args, "sB", &type_str, &bytes))
  {
    _gum_quick_args_destroy (&args);
    return JS_EXCEPTION;
  }

  if (type_str[0] == '\0' || !g_variant_type_string_is_valid (type_str) ||
      !g_variant_type_is_definite (G_VARIANT_TYPE (type_str)))
  {
    res = gum_quick_throw (ctx, "invalid definite GVariant type '%s'",
        type_str);
    _gum_quick_args_destroy (&args);
    return res;
  }

  raw = g_variant_new_from_bytes (G_VARIANT_TYPE (type_str), bytes, FALSE);
  _gum_quick_args_destroy (&args);
  normal = g_variant_get_normal_form (raw);
  g_variant_unref (g_variant_ref_sink (raw));

  res = gum_quick_variant_new_object (ctx, normal);
  g_variant_unref (normal);
  return res;
}

static JSValue
gumjs_variant_parse (JSContext * ctx,
                     JSValueConst this_val,
                     int argc,
                     JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs args;
  const gchar * type_str = NULL;
  const gchar * text;
  const GVariantType * vtype = NULL;
  GError * error = NULL;
  GVariant * v;
  JSValue res;

  (void) this_val;
  _gum_quick_args_init (&args, ctx, argc, argv, core);
  if (!_gum_quick_args_parse (&args, "s?s", &type_str, &text))
  {
    _gum_quick_args_destroy (&args);
    return JS_EXCEPTION;
  }

  if (type_str != NULL)
  {
    if (type_str[0] == '\0' || !g_variant_type_string_is_valid (type_str))
    {
      res = gum_quick_throw (ctx, "invalid GVariant type '%s'", type_str);
      _gum_quick_args_destroy (&args);
      return res;
    }
    vtype = G_VARIANT_TYPE (type_str);
  }

  v = g_variant_parse (vtype, text, NULL, NULL, &error);
  _gum_quick_args_destroy (&args);
  if (v == NULL)
    return gum_quick_throw_error (ctx, &error);

  res = gum_quick_variant_new_object (ctx, v);
  g_variant_unref (v);
  return res;
}

static JSValue
gumjs_variant_get_type (JSContext * ctx,
                        JSValueConst this_val)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  return JS_NewString (ctx, g_variant_get_type_string (v));
}

static JSValue
gumjs_variant_get_is_container (JSContext * ctx,
                                JSValueConst this_val)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_variant_is_container (v));
}

static JSValue
gumjs_variant_get_length (JSContext * ctx,
                          JSValueConst this_val)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  return JS_NewInt64 (ctx,
      g_variant_is_container (v) ? (int64_t) g_variant_n_children (v) : 0);
}

static JSValue
gumjs_variant_unpack (JSContext * ctx,
                      JSValueConst this_val,
                      int argc,
                      JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;

  (void) argc; (void) argv;
  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  return gum_quick_variant_to_js (ctx, v);
}

static JSValue
gumjs_variant_get_child (JSContext * ctx,
                         JSValueConst this_val,
                         int argc,
                         JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs args;
  GVariant * v, * child;
  gsize index = 0;
  gsize n;
  JSValue res;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;
  if (!g_variant_is_container (v))
    return JS_ThrowTypeError (ctx, "Variant of type '%s' is not a container",
        g_variant_get_type_string (v));

  _gum_quick_args_init (&args, ctx, argc, argv, core);
  if (!_gum_quick_args_parse (&args, "Z", &index))
  {
    _gum_quick_args_destroy (&args);
    return JS_EXCEPTION;
  }
  _gum_quick_args_destroy (&args);

  n = g_variant_n_children (v);
  if (index >= n)
    return JS_ThrowRangeError (ctx,
        "child index %" G_GSIZE_FORMAT " out of range [0, %" G_GSIZE_FORMAT ")",
        index, n);

  child = g_variant_get_child_value (v, index);
  res = gum_quick_variant_new_object (ctx, child);
  g_variant_unref (child);
  return res;
}

static JSValue
gumjs_variant_children (JSContext * ctx,
                        JSValueConst this_val,
                        int argc,
                        JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;
  gsize n;
  JSValue arr;

  (void) argc; (void) argv;
  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;
  if (!g_variant_is_container (v))
    return JS_ThrowTypeError (ctx, "Variant of type '%s' is not a container",
        g_variant_get_type_string (v));

  n = g_variant_n_children (v);
  if (n > GUM_QUICK_VARIANT_MAX_ARRAY_LEN)
    return JS_ThrowRangeError (ctx, "GVariant container exceeds maximum length");
  arr = JS_NewArray (ctx);
  if (JS_IsException (arr))
    return JS_EXCEPTION;

  for (gsize i = 0; i < n; i++)
  {
    GVariant * child = g_variant_get_child_value (v, i);
    JSValue jv = gum_quick_variant_new_object (ctx, child);
    g_variant_unref (child);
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

static JSValue
gumjs_variant_lookup (JSContext * ctx,
                      JSValueConst this_val,
                      int argc,
                      JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickArgs args;
  GVariant * v, * found;
  const gchar * key;
  JSValue res;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;
  if (!g_variant_is_of_type (v, G_VARIANT_TYPE ("a{s*}")))
    return JS_ThrowTypeError (ctx,
        "Variant.lookup requires a string-keyed dictionary (a{s*}), got '%s'",
        g_variant_get_type_string (v));

  _gum_quick_args_init (&args, ctx, argc, argv, core);
  if (!_gum_quick_args_parse (&args, "s", &key))
  {
    _gum_quick_args_destroy (&args);
    return JS_EXCEPTION;
  }

  found = g_variant_lookup_value (v, key, NULL);
  _gum_quick_args_destroy (&args);
  if (found == NULL)
    return JS_NULL;

  res = gum_quick_variant_new_object (ctx, found);
  g_variant_unref (found);
  return res;
}

static JSValue
gumjs_variant_equals (JSContext * ctx,
                      JSValueConst this_val,
                      int argc,
                      JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * a, * b;

  if (!gum_variant_unwrap (ctx, this_val, core, &a))
    return JS_EXCEPTION;
  if (argc < 1)
    return JS_FALSE;

  b = gum_quick_variant_peek_from_object (ctx, argv[0]);
  if (b == NULL)
    return JS_FALSE;

  return JS_NewBool (ctx, g_variant_equal (a, b));
}

static JSValue
gumjs_variant_to_string (JSContext * ctx,
                         JSValueConst this_val,
                         int argc,
                         JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;
  gboolean type_annotate = TRUE;
  gchar * printed;
  JSValue res;

  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  if (argc >= 1 && !JS_IsUndefined (argv[0]))
  {
    if (!_gum_quick_boolean_get (ctx, argv[0], &type_annotate))
      return JS_EXCEPTION;
  }

  printed = g_variant_print (v, type_annotate);
  res = JS_NewString (ctx, printed);
  g_free (printed);
  return res;
}

static JSValue
gumjs_variant_to_bytes (JSContext * ctx,
                        JSValueConst this_val,
                        int argc,
                        JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GVariant * v;
  GBytes * bytes;

  (void) argc; (void) argv;
  if (!gum_variant_unwrap (ctx, this_val, core, &v))
    return JS_EXCEPTION;

  bytes = g_variant_get_data_as_bytes (v);
  return gum_quick_bytes_take_to_js (ctx, bytes);
}

static const JSClassDef gumjs_variant_def =
{
  .class_name = "Variant",
  .finalizer = gum_quick_variant_finalize,
};

static const JSCFunctionListEntry gumjs_variant_static_entries[] =
{
  JS_CFUNC_DEF ("from", 1, gumjs_variant_from),
  JS_CFUNC_DEF ("fromBytes", 2, gumjs_variant_from_bytes),
  JS_CFUNC_DEF ("parse", 2, gumjs_variant_parse),
};

static const JSCFunctionListEntry gumjs_variant_entries[] =
{
  JS_CGETSET_DEF ("type", gumjs_variant_get_type, NULL),
  JS_CGETSET_DEF ("isContainer", gumjs_variant_get_is_container, NULL),
  JS_CGETSET_DEF ("length", gumjs_variant_get_length, NULL),
  JS_CFUNC_DEF ("unpack", 0, gumjs_variant_unpack),
  JS_CFUNC_DEF ("getChild", 1, gumjs_variant_get_child),
  JS_CFUNC_DEF ("children", 0, gumjs_variant_children),
  JS_CFUNC_DEF ("lookup", 1, gumjs_variant_lookup),
  JS_CFUNC_DEF ("equals", 1, gumjs_variant_equals),
  JS_CFUNC_DEF ("toString", 0, gumjs_variant_to_string),
  JS_CFUNC_DEF ("toBytes", 0, gumjs_variant_to_bytes),
};

void
_gum_quick_variant_init (GumQuickVariantState * self,
                         GumQuickCore * core,
                         JSValue ns)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->variant_class = 0;
  _gum_quick_create_class (ctx, &gumjs_variant_def, core,
      &self->variant_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_variant_construct,
      gumjs_variant_def.class_name, 2, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_variant_static_entries,
      G_N_ELEMENTS (gumjs_variant_static_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_variant_entries,
      G_N_ELEMENTS (gumjs_variant_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_variant_def.class_name, ctor,
      JS_PROP_C_W_E | JS_PROP_THROW);
}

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
    if (JS_IsUncatchableError (exc))
    {
      /* Never swallow uncatchable termination exceptions (Process.exit/terminate). */
      JS_Throw (ctx, exc);
      return FALSE;
    }
    _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
  }
  else
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        fallback);
  }
  return FALSE;
}

static gboolean
variant_is_rejected_non_plain_object (JSContext * ctx,
                                      JSValueConst val,
                                      GumQuickCore * core)
{
  (void) ctx;
  (void) core;

  return JS_IsError (val) ||
      JS_IsPromise (val) ||
      JS_IsMap (val) ||
      JS_IsSet (val) ||
      JS_IsDate (val) ||
      JS_IsRegExp (val) ||
      JS_IsWeakMap (val) ||
      JS_IsWeakSet (val) ||
      JS_IsWeakRef (val) ||
      JS_IsDataView (val);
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
          else if (g_variant_classify (kv) == G_VARIANT_CLASS_BYTE)
          {
            gchar num_buf[8];
            g_snprintf (num_buf, sizeof (num_buf), "%u",
                (guint) g_variant_get_byte (kv));
            rc = JS_DefinePropertyValueStr (ctx, obj, num_buf, jv,
                JS_PROP_C_W_E);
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
    case G_VARIANT_CLASS_DICT_ENTRY:
    {
      gsize n = g_variant_n_children (value);
      if (n > GUM_QUICK_VARIANT_MAX_ARRAY_LEN)
        return JS_ThrowRangeError (ctx, "GVariant array exceeds maximum length");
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
  JSValue res;

  if (value == NULL)
    return JS_NULL;

  g_variant_ref_sink (value);
  res = gum_quick_variant_to_js_depth (ctx, value, 0);
  g_variant_unref (value);
  return res;
}

JSValue
gum_quick_variant_take_to_js (JSContext * ctx,
                              GVariant * take_value)
{
  JSValue res;

  if (take_value == NULL)
    return JS_NULL;

  g_variant_take_ref (take_value);
  res = gum_quick_variant_to_js_depth (ctx, take_value, 0);
  g_variant_unref (take_value);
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

static GVariant * js_to_variant_string_like (JSContext * ctx,
    JSValueConst val, const GVariantType * t, GError ** error);
static GVariant * js_to_variant_typed_depth (JSContext * ctx,
    JSValueConst val, const GVariantType * t, GumQuickCore * core,
    guint depth, GError ** error);

static GVariant *
js_to_variant_auto_depth (JSContext * ctx,
                          JSValueConst value,
                          GumQuickCore * core,
                          guint depth,
                          gboolean dbus_mode,
                          GError ** error)
{
  if (depth > GUM_QUICK_VARIANT_MAX_DEPTH)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "JS value exceeds maximum nesting depth (possible cycle)");
    return NULL;
  }

  if (JS_IsUndefined (value) || JS_IsNull (value))
  {
    if (dbus_mode)
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "D-Bus variant cannot be null or undefined");
    }
    return NULL;
  }

  if (JS_IsBool (value))
    return g_variant_ref_sink (g_variant_new_boolean (JS_VALUE_GET_BOOL (value)));

  if (JS_IsNumber (value))
    return js_number_to_auto_variant (ctx, value, error);

  if (JS_IsBigInt (value))
    return js_bigint_to_variant (ctx, value, error);

  if (JS_IsString (value))
    return js_to_variant_string_like (ctx, value, G_VARIANT_TYPE_STRING, error);

  if (JS_IsObject (value) && !JS_IsFunction (ctx, value))
  {
    if (!dbus_mode)
    {
      GVariant * wrapped = gum_quick_variant_peek_from_object (ctx, value);
      if (wrapped != NULL)
        return g_variant_ref (wrapped);
    }

    if (JS_IsArray (value))
    {
      if (dbus_mode)
      {
        return js_to_variant_typed_depth (ctx, value, G_VARIANT_TYPE ("av"),
            core, depth + 1, error);
      }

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
        child = js_to_variant_auto_depth (ctx, elem, core, depth + 1, FALSE,
            &local_err);
        JS_FreeValue (ctx, elem);
        if (local_err != NULL || JS_HasException (ctx))
        {
          g_clear_pointer (&child, g_variant_unref);
          g_variant_builder_clear (&b);
          if (local_err != NULL)
            g_propagate_error (error, local_err);
          return NULL;
        }
        if (child == NULL)
          child = g_variant_ref_sink (
              g_variant_new_maybe (G_VARIANT_TYPE_VARIANT, NULL));
        if (g_variant_is_of_type (child, G_VARIANT_TYPE_VARIANT))
          g_variant_builder_add_value (&b, child);
        else
          g_variant_builder_add (&b, "v", child);
        g_variant_unref (child);
      }
      return g_variant_ref_sink (g_variant_builder_end (&b));
    }

    /* ArrayBuffer / SharedArrayBuffer / TypedArray / DataView -> GVariant 'ay' */
    {
      GumQuickBufferSpan span;
      if (_gum_quick_buffer_span_get (ctx, value,
          core != NULL ? core : JS_GetContextOpaque (ctx), &span))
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

    if (dbus_mode)
    {
      return js_to_variant_typed_depth (ctx, value, G_VARIANT_TYPE ("a{sv}"),
          core, depth + 1, error);
    }

    {
      JSPropertyEnum * props = NULL;
      uint32_t count = 0;
      GVariantBuilder b;

      if (variant_is_rejected_non_plain_object (ctx, value, core))
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "cannot convert non-plain built-in object (Promise/Map/Set/Date/RegExp/Error) to GVariant");
        return NULL;
      }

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

        child = js_to_variant_auto_depth (ctx, pv, core, depth + 1, FALSE,
            &local_err);
        JS_FreeValue (ctx, pv);
        if (local_err != NULL || JS_HasException (ctx))
        {
          g_clear_pointer (&child, g_variant_unref);
          JS_FreeCString (ctx, k);
          JS_FreePropertyEnum (ctx, props, count);
          g_variant_builder_clear (&b);
          if (local_err != NULL)
            g_propagate_error (error, local_err);
          return NULL;
        }

        if (child == NULL)
          child = g_variant_ref_sink (
              g_variant_new_maybe (G_VARIANT_TYPE_VARIANT, NULL));
        if (g_variant_is_of_type (child, G_VARIANT_TYPE_VARIANT))
        {
          GVariant * kv = g_variant_ref_sink (g_variant_new_string (k));
          GVariant * de = g_variant_ref_sink (
              g_variant_new_dict_entry (kv, child));
          g_variant_builder_add_value (&b, de);
          g_variant_unref (de);
          g_variant_unref (kv);
        }
        else
        {
          g_variant_builder_add (&b, "{sv}", k, child);
        }
        g_variant_unref (child);
        JS_FreeCString (ctx, k);
      }

      JS_FreePropertyEnum (ctx, props, count);
      return g_variant_ref_sink (g_variant_builder_end (&b));
    }
  }

  g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
      dbus_mode ? "unsupported JS value type for D-Bus variant"
                : "unsupported JS value type for GVariant conversion");
  return NULL;
}

gboolean
_gum_quick_js_to_variant_for_js (JSContext * ctx,
                                 JSValueConst value,
                                 GVariant ** out_variant,
                                 GError ** error)
{
  GError * local_err = NULL;
  GVariant * v;

  if (out_variant != NULL)
    *out_variant = NULL;

  v = js_to_variant_auto_depth (ctx, value, JS_GetContextOpaque (ctx), 0,
      FALSE, &local_err);
  if (local_err != NULL || JS_HasException (ctx))
  {
    g_clear_pointer (&v, g_variant_unref);
    if (local_err != NULL)
      g_propagate_error (error, local_err);
    return FALSE;
  }

  if (out_variant != NULL)
    *out_variant = v;
  else
    g_clear_pointer (&v, g_variant_unref);

  return TRUE;
}

gboolean
gum_quick_js_to_variant (JSContext * ctx,
                         JSValueConst value,
                         GVariant ** out_variant,
                         GError ** error)
{
  GError * local_err = NULL;
  GVariant * v;

  if (out_variant != NULL)
    *out_variant = NULL;

  v = js_to_variant_auto_depth (ctx, value, JS_GetContextOpaque (ctx), 0,
      FALSE, &local_err);
  if (JS_HasException (ctx))
  {
    JSValue exc = JS_GetException (ctx);
    g_clear_pointer (&v, g_variant_unref);
    if (local_err == NULL)
      _gum_quick_set_error_from_exception (ctx, exc, &local_err);
    JS_FreeValue (ctx, exc);
  }
  if (local_err != NULL)
  {
    g_clear_pointer (&v, g_variant_unref);
    g_propagate_error (error, local_err);
    return FALSE;
  }

  if (out_variant != NULL)
    *out_variant = v;
  else
    g_clear_pointer (&v, g_variant_unref);

  return TRUE;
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
    size_t klen = 0;
    const char * ks = JS_ToCStringLen (ctx, &klen, kjs);
    GVariant * kv = NULL;

    if (ks == NULL)
    {
      variant_set_js_exception_error (ctx, "expected boolean dictionary key",
          error);
      return NULL;
    }
    if (klen == 4 && memcmp (ks, "true", 4) == 0)
      kv = g_variant_ref_sink (g_variant_new_boolean (TRUE));
    else if (klen == 5 && memcmp (ks, "false", 5) == 0)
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
    if (!_gum_quick_uint64_parse (ctx, kjs, &ku))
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
    if (!_gum_quick_int64_parse (ctx, kjs, &ki))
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
    size_t klen = 0;
    const char * ks = JS_ToCStringLen (ctx, &klen, kjs);
    gchar * end = NULL;
    double d;

    if (ks == NULL)
    {
      variant_set_js_exception_error (ctx, "expected double dictionary key",
          error);
      return NULL;
    }
    if (klen == 0 || memchr (ks, '\0', klen) != NULL || g_ascii_isspace (ks[0]))
    {
      JS_FreeCString (ctx, ks);
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid double dictionary key");
      return NULL;
    }
    d = g_ascii_strtod (ks, &end);
    if (end == ks || *end != '\0')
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
  if (core != NULL && core->variant != NULL && core->variant->variant_class != 0 && JS_IsObject (val))
  {
    GVariant * existing = JS_GetOpaque (val, core->variant->variant_class);
    if (existing != NULL)
    {
      if (g_variant_is_of_type (existing, t))
        return g_variant_ref (existing);
      if (g_variant_type_equal (t, G_VARIANT_TYPE_VARIANT))
        return g_variant_ref_sink (g_variant_new_variant (existing));
      if (!g_variant_type_is_maybe (t))
      {
        gchar * expected_str = g_variant_type_dup_string (t);
        g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "expected GVariant type '%s', got Variant('%s')",
            expected_str, g_variant_get_type_string (existing));
        g_free (expected_str);
        return NULL;
      }
      /* Fall through to maybe branch so 'mv', 'mms', etc. recurse cleanly. */
    }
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
    if (!_gum_quick_int64_get (ctx, val, &i))
    {
      variant_set_js_exception_error (ctx, "expected int64", error);
      return NULL;
    }
    return g_variant_ref_sink (g_variant_new_int64 (i));
  }
  if (g_variant_type_equal (t, G_VARIANT_TYPE_UINT64))
  {
    guint64 u = 0;
    if (!_gum_quick_uint64_get (ctx, val, &u))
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
    GVariant * inner = js_to_variant_auto_depth (ctx, val, core, depth, TRUE,
        error);
    GVariant * boxed;
    if (inner == NULL)
      return NULL;
    boxed = g_variant_ref_sink (g_variant_new_variant (inner));
    g_variant_unref (inner);
    return boxed;
  }
  if (g_variant_type_is_dict_entry (t))
  {
    const GVariantType * kt = g_variant_type_key (t);
    const GVariantType * vt = g_variant_type_value (t);
    int64_t len = 0;
    JSValue kjs, vjs;
    GVariant * kv, * vv, * entry;

    if (!JS_IsArray (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected [key, value] array for GVariant dict entry");
      return NULL;
    }
    if (JS_GetLength (ctx, val, &len) < 0)
    {
      variant_set_js_exception_error (ctx, "failed to read array length",
          error);
      return NULL;
    }
    if (len != 2)
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "dict entry expects 2 elements, got %" G_GINT64_FORMAT, (gint64) len);
      return NULL;
    }

    kjs = JS_GetPropertyUint32 (ctx, val, 0);
    if (JS_IsException (kjs))
    {
      variant_set_js_exception_error (ctx, "failed to read dict entry key",
          error);
      return NULL;
    }
    kv = js_to_variant_typed_depth (ctx, kjs, kt, core, depth + 1, error);
    JS_FreeValue (ctx, kjs);
    if (kv == NULL)
      return NULL;

    vjs = JS_GetPropertyUint32 (ctx, val, 1);
    if (JS_IsException (vjs))
    {
      g_variant_unref (kv);
      variant_set_js_exception_error (ctx, "failed to read dict entry value",
          error);
      return NULL;
    }
    vv = js_to_variant_typed_depth (ctx, vjs, vt, core, depth + 1, error);
    JS_FreeValue (ctx, vjs);
    if (vv == NULL)
    {
      g_variant_unref (kv);
      return NULL;
    }

    entry = g_variant_ref_sink (g_variant_new_dict_entry (kv, vv));
    g_variant_unref (kv);
    g_variant_unref (vv);
    return entry;
  }
  if (g_variant_type_is_tuple (t))
  {
    GVariantBuilder b;
    const GVariantType * elem = g_variant_type_first (t);
    guint expected = (guint) g_variant_type_n_items (t);
    int64_t actual = 0;
    uint32_t idx = 0;

    if (!JS_IsArray (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected array for GVariant tuple");
      return NULL;
    }
    if (JS_GetLength (ctx, val, &actual) < 0)
    {
      variant_set_js_exception_error (ctx, "failed to read tuple length",
          error);
      return NULL;
    }
    if (actual != (int64_t) expected)
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "GVariant tuple expects %u elements, got %" G_GINT64_FORMAT,
          expected, (gint64) actual);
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

      if (!JS_IsObject (val) || JS_IsArray (val) || JS_IsFunction (ctx, val) ||
          variant_is_rejected_non_plain_object (ctx, val, core))
      {
        g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "expected plain object for dictionary");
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

    int64_t len64 = 0;
    guint len = 0;
    GVariantBuilder b;
    if (!JS_IsArray (val))
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "expected array for GVariant array");
      return NULL;
    }
    if (JS_GetLength (ctx, val, &len64) < 0)
    {
      variant_set_js_exception_error (ctx, "expected array for GVariant array",
          error);
      return NULL;
    }
    if (len64 > GUM_QUICK_VARIANT_MAX_ARRAY_LEN)
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "JS array exceeds maximum GVariant length");
      return NULL;
    }
    len = (guint) len64;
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

static gboolean
variant_type_may_contain_variant (const GVariantType * t)
{
  if (g_variant_type_equal (t, G_VARIANT_TYPE_VARIANT))
    return TRUE;
  if (g_variant_type_is_array (t))
    return variant_type_may_contain_variant (g_variant_type_element (t));
  if (g_variant_type_is_tuple (t) || g_variant_type_is_dict_entry (t))
  {
    for (const GVariantType * e = g_variant_type_first (t);
        e != NULL; e = g_variant_type_next (e))
    {
      if (variant_type_may_contain_variant (e))
        return TRUE;
    }
  }
  return FALSE;
}

static gboolean
variant_type_is_dbus_wire_valid (const GVariantType * t)
{
  if (g_variant_type_is_maybe (t))
    return FALSE;
  if (g_variant_type_is_array (t))
    return variant_type_is_dbus_wire_valid (g_variant_type_element (t));
  if (g_variant_type_is_tuple (t))
  {
    const GVariantType * e = g_variant_type_first (t);
    if (e == NULL)
      return FALSE; /* D-Bus wire protocol forbids empty structs '()' */
    for (; e != NULL; e = g_variant_type_next (e))
    {
      if (!variant_type_is_dbus_wire_valid (e))
        return FALSE;
    }
    return TRUE;
  }
  if (g_variant_type_is_dict_entry (t))
  {
    return g_variant_type_is_basic (g_variant_type_key (t)) &&
        variant_type_is_dbus_wire_valid (g_variant_type_value (t));
  }
  return TRUE;
}

static gboolean
variant_is_dbus_compatible_depth (GVariant * value,
                                  gboolean is_dict_entry,
                                  guint depth)
{
  const GVariantType * t;

  if (depth > GUM_QUICK_VARIANT_MAX_DEPTH)
    return FALSE;

  t = g_variant_get_type (value);
  if ((!is_dict_entry &&
       !g_variant_is_signature (g_variant_get_type_string (value))) ||
      !variant_type_is_dbus_wire_valid (t))
    return FALSE;

  if (!variant_type_may_contain_variant (t))
    return TRUE;

  if (g_variant_classify (value) == G_VARIANT_CLASS_VARIANT)
  {
    GVariant * inner = g_variant_get_variant (value);
    gboolean ok = variant_is_dbus_compatible_depth (inner, FALSE, depth + 1);
    g_variant_unref (inner);
    return ok;
  }

  if (g_variant_is_container (value))
  {
    gboolean child_is_de = g_variant_type_is_array (t) &&
        g_variant_type_is_dict_entry (g_variant_type_element (t));
    GVariantIter iter;
    GVariant * child;

    g_variant_iter_init (&iter, value);
    while ((child = g_variant_iter_next_value (&iter)) != NULL)
    {
      gboolean ok = variant_is_dbus_compatible_depth (child, child_is_de,
          depth + 1);
      g_variant_unref (child);
      if (!ok)
        return FALSE;
    }
  }

  return TRUE;
}

gboolean
_gum_quick_variant_is_dbus_compatible (GVariant * value,
                                       gboolean allow_empty_top_tuple)
{
  if (value == NULL)
    return TRUE;
  if (allow_empty_top_tuple &&
      g_variant_type_is_tuple (g_variant_get_type (value)) &&
      g_variant_n_children (value) == 0)
    return TRUE;
  return variant_is_dbus_compatible_depth (value, FALSE, 0);
}
