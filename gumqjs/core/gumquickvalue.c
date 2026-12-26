/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickvalue.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#define GUM_MAX_JS_BYTE_ARRAY_LENGTH (100 * 1024 * 1024)
#define GUM_MAX_JS_STRV_LENGTH       (1024 * 1024)
#define GUM_DOUBLE_TWO_POW_64        18446744073709551616.0

static gboolean
bigint_parse_i64 (JSContext * ctx,
                  JSValueConst val,
                  gint64 * out)
{
  const gchar * str = JS_ToCString (ctx, val);
  gchar * end = NULL;
  gint64 parsed;
  gboolean ok;

  if (str == NULL)
    return FALSE;

  errno = 0;
  parsed = g_ascii_strtoll (str, &end, 10);
  ok = errno != ERANGE && end != str && *end == '\0';
  JS_FreeCString (ctx, str);

  if (ok)
    *out = parsed;
  return ok;
}

static gboolean
bigint_parse_u64 (JSContext * ctx,
                  JSValueConst val,
                  guint64 * out)
{
  const gchar * str = JS_ToCString (ctx, val);
  gchar * end = NULL;
  guint64 parsed = 0;
  gboolean ok = FALSE;

  if (str == NULL)
    return FALSE;

  if (str[0] != '-')
  {
    errno = 0;
    parsed = g_ascii_strtoull (str, &end, 10);
    ok = errno != ERANGE && end != str && *end == '\0';
  }
  JS_FreeCString (ctx, str);

  if (ok)
    *out = parsed;
  return ok;
}

static void gum_quick_args_free_value_later (GumQuickArgs * self, JSValue v);
static void gum_quick_args_free_cstring_later (GumQuickArgs * self,
    const char * s);
static void gum_quick_args_free_bytes_later (GumQuickArgs * self, GBytes * b);
static void gum_quick_args_free_variant_later (GumQuickArgs * self,
    GVariant * v);

void
_gum_quick_args_init (GumQuickArgs * args,
                      JSContext * ctx,
                      int count,
                      JSValueConst * elements,
                      GumQuickCore * core)
{
  args->ctx = ctx;
  args->count = count;
  args->elements = elements;

  args->core = core;

  args->values = NULL;
  args->cstrings = NULL;
  args->bytes = NULL;
  args->variants = NULL;
}

void
_gum_quick_args_destroy (GumQuickArgs * args)
{
  JSContext * ctx = args->ctx;
  GSList * cur, * next;
  GArray * values;

  g_slist_free_full (g_steal_pointer (&args->variants),
      (GDestroyNotify) g_variant_unref);

  g_slist_free_full (g_steal_pointer (&args->bytes),
      (GDestroyNotify) g_bytes_unref);

  for (cur = g_steal_pointer (&args->cstrings); cur != NULL; cur = next)
  {
    char * str = cur->data;
    next = cur->next;

    JS_FreeCString (ctx, str);

    g_slist_free_1 (cur);
  }

  values = g_steal_pointer (&args->values);
  if (values != NULL)
  {
    guint i;

    for (i = 0; i != values->len; i++)
    {
      JSValue val = g_array_index (values, JSValue, i);
      JS_FreeValue (ctx, val);
    }

    g_array_free (values, TRUE);
  }
}

gboolean
_gum_quick_args_parse (GumQuickArgs * self,
                       const gchar * format,
                       ...)
{
  va_list ap;
  gboolean ok;

  va_start (ap, format);
  ok = _gum_quick_args_parse_va (self, format, ap);
  va_end (ap);

  return ok;
}

gboolean
_gum_quick_args_parse_va (GumQuickArgs * self,
                          const gchar * format,
                          va_list ap)
{
  JSContext * ctx = self->ctx;
  GumQuickCore * core = self->core;
  int arg_index;
  const gchar * t;
  gboolean is_required;
  const gchar * error_message = NULL;

  arg_index = 0;
  is_required = TRUE;
  for (t = format; *t != '\0'; t++)
  {
    JSValue arg;

    if (*t == '|')
    {
      is_required = FALSE;
      continue;
    }

    arg = (arg_index < self->count) ? self->elements[arg_index] : JS_UNDEFINED;

    if (JS_IsUndefined (arg))
    {
      if (is_required)
        goto missing_argument;
      else
        break;
    }

    switch (*t)
    {
      case 'i':
      {
        gint i;

        if (!_gum_quick_int_get (ctx, arg, &i))
          goto propagate_exception;

        *va_arg (ap, gint *) = i;

        break;
      }
      case 'u':
      {
        guint u;

        if (!_gum_quick_uint_get (ctx, arg, &u))
          goto propagate_exception;

        *va_arg (ap, guint *) = (guint) u;

        break;
      }
      case 'q':
      {
        gint64 i;
        gboolean is_fuzzy;

        is_fuzzy = t[1] == '~';
        if (is_fuzzy)
          t++;

        if (is_fuzzy)
        {
          if (!_gum_quick_int64_parse (ctx, arg, core, &i))
            goto propagate_exception;
        }
        else
        {
          if (!_gum_quick_int64_get (ctx, arg, core, &i))
            goto propagate_exception;
        }

        *va_arg (ap, gint64 *) = i;

        break;
      }
      case 'Q':
      {
        guint64 u;
        gboolean is_fuzzy;

        is_fuzzy = t[1] == '~';
        if (is_fuzzy)
          t++;

        if (is_fuzzy)
        {
          if (!_gum_quick_uint64_parse (ctx, arg, core, &u))
            goto propagate_exception;
        }
        else
        {
          if (!_gum_quick_uint64_get (ctx, arg, core, &u))
            goto propagate_exception;
        }

        *va_arg (ap, guint64 *) = u;

        break;
      }
      case 'z':
      {
        gssize value;

        if (!_gum_quick_ssize_get (ctx, arg, core, &value))
          goto propagate_exception;

        *va_arg (ap, gssize *) = value;

        break;
      }
      case 'Z':
      {
        gsize value;

        if (!_gum_quick_size_get (ctx, arg, core, &value))
          goto propagate_exception;

        *va_arg (ap, gsize *) = value;

        break;
      }
      case 'n':
      {
        gdouble d;

        if (!_gum_quick_float64_get (ctx, arg, &d))
          goto propagate_exception;

        *va_arg (ap, gdouble *) = d;

        break;
      }
      case 't':
      {
        gboolean b;

        if (!_gum_quick_boolean_get (ctx, arg, &b))
          goto propagate_exception;

        *va_arg (ap, gboolean *) = b;

        break;
      }
      case 'p':
      {
        gpointer ptr;
        gboolean is_fuzzy;

        is_fuzzy = t[1] == '~';
        if (is_fuzzy)
          t++;

        if (is_fuzzy)
        {
          if (!_gum_quick_native_pointer_parse (ctx, arg, core, &ptr))
            goto propagate_exception;
        }
        else
        {
          if (!_gum_quick_native_pointer_get (ctx, arg, core, &ptr))
            goto propagate_exception;
        }

        *va_arg (ap, gpointer *) = ptr;

        break;
      }
      case 's':
      {
        const gchar * str;
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (is_nullable && JS_IsNull (arg))
          str = NULL;
        else if (!_gum_quick_string_get (ctx, arg, &str))
          goto propagate_exception;

        gum_quick_args_free_cstring_later (self, str);

        *va_arg (ap, const char **) = str;

        break;
      }
      case 'V':
      {
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (JS_IsNull (arg))
        {
          if (!is_nullable)
            goto expected_object_or_string;
        }
        else if (!JS_IsObject (arg) && !JS_IsString (arg))
        {
          goto expected_object_or_string;
        }

        *va_arg (ap, JSValue *) = arg;

        break;
      }
      case 'v':
      {
        *va_arg (ap, JSValue *) = arg;

        break;
      }
      case 'O':
      {
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (JS_IsNull (arg))
        {
          if (!is_nullable)
            goto expected_object;
        }
        else if (!JS_IsObject (arg))
        {
          goto expected_object;
        }

        *va_arg (ap, JSValue *) = arg;

        break;
      }
      case 'A':
      {
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (JS_IsNull (arg))
        {
          if (!is_nullable)
            goto expected_array;
        }
        else if (!JS_IsArray (arg))
        {
          goto expected_array;
        }

        *va_arg (ap, JSValue *) = arg;

        break;
      }
      case 'F':
      {
        JSValue func_js;
        gboolean is_expecting_object;

        is_expecting_object = t[1] == '{';
        if (is_expecting_object)
          t += 2;

        if (is_expecting_object)
        {
          const gchar * next, * end, * t_end;

          if (!JS_IsObject (arg))
            goto expected_callback_object;

          end = strchr (t, '}');
          g_assert (end != NULL);

          do
          {
            gchar name[64];
            gsize length;
            gboolean is_optional;
            JSValue val;

            next = strchr (t, ',');
            t_end = (next != NULL && next < end) ? next : end;
            length = (gsize) (t_end - t);
            g_assert (length > 0 && length < sizeof (name));
            memcpy (name, t, length);

            is_optional = name[length - 1] == '?';
            if (is_optional)
              name[length - 1] = '\0';
            else
              name[length] = '\0';

            val = JS_GetPropertyStr (ctx, arg, name);
            if (JS_IsException (val))
              goto propagate_exception;
            gum_quick_args_free_value_later (self, val);

            if (JS_IsFunction (ctx, val))
              func_js = val;
            else if (is_optional && JS_IsUndefined (val))
              func_js = JS_NULL;
            else
              goto expected_callback_value;

            *va_arg (ap, JSValue *) = func_js;

            t = t_end + 1;
          }
          while (t_end != end);

          t--;
        }
        else
        {
          gboolean is_nullable;

          is_nullable = t[1] == '?';
          if (is_nullable)
            t++;

          if (JS_IsFunction (ctx, arg))
            func_js = arg;
          else if (is_nullable && JS_IsNull (arg))
            func_js = arg;
          else
            goto expected_function;

          *va_arg (ap, JSValue *) = func_js;
        }

        break;
      }
      case 'B':
      {
        GBytes * bytes;
        gboolean is_fuzzy, is_nullable;

        is_fuzzy = t[1] == '~';
        if (is_fuzzy)
          t++;
        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (is_nullable && JS_IsNull (arg))
        {
          bytes = NULL;
        }
        else
        {
          gboolean success;

          if (is_fuzzy)
            success = _gum_quick_bytes_parse (ctx, arg, core, &bytes);
          else
            success = _gum_quick_bytes_get (ctx, arg, core, &bytes);

          if (!success)
            goto propagate_exception;
        }

        gum_quick_args_free_bytes_later (self, bytes);

        *va_arg (ap, GBytes **) = bytes;

        break;
      }
      case 'G':
      {
        gboolean is_nullable = (t[1] == '?');
        GError * err = NULL;
        GVariant * variant;

        if (is_nullable)
          t++;

        if (JS_IsNull (arg))
        {
          if (!is_nullable)
          {
            error_message = "expected a non-null value";
            goto propagate_exception;
          }
          variant = NULL;
        }
        else
        {
          variant = gum_qjs_js_to_variant (ctx, arg, &err);
          if (err != NULL)
          {
            _gum_quick_throw_error (ctx, &err);
            goto propagate_exception;
          }
          if (variant != NULL)
            gum_quick_args_free_variant_later (self, variant);
        }

        *va_arg (ap, GVariant **) = variant;

        break;
      }
      default:
        g_assert_not_reached ();
    }

    arg_index++;
  }

  return TRUE;

missing_argument:
  {
    error_message = "missing argument";
    goto propagate_exception;
  }
expected_object_or_string:
  {
    error_message = "expected an object or string";
    goto propagate_exception;
  }
expected_object:
  {
    error_message = "expected an object";
    goto propagate_exception;
  }
expected_array:
  {
    error_message = "expected an array";
    goto propagate_exception;
  }
expected_callback_object:
  {
    error_message = "expected an object containing callbacks";
    goto propagate_exception;
  }
expected_callback_value:
  {
    error_message = "expected a callback value";
    goto propagate_exception;
  }
expected_function:
  {
    error_message = "expected a function";
    goto propagate_exception;
  }
propagate_exception:
  {
    if (error_message != NULL)
      _gum_quick_throw_literal (ctx, error_message);

    return FALSE;
  }
}

GBytes *
_gum_quick_args_steal_bytes (GumQuickArgs * self,
                             GBytes * bytes)
{
  self->bytes = g_slist_remove (self->bytes, bytes);
  return bytes;
}

GVariant *
_gum_quick_args_steal_variant (GumQuickArgs * self,
                               GVariant * variant)
{
  self->variants = g_slist_remove (self->variants, variant);
  return variant;
}

static void
gum_quick_args_free_value_later (GumQuickArgs * self,
                                 JSValue v)
{
  if (!JS_VALUE_HAS_REF_COUNT (v))
    return;

  if (self->values == NULL)
    self->values = g_array_sized_new (FALSE, FALSE, sizeof (JSValue), 4);

  g_array_append_val (self->values, v);
}

static void
gum_quick_args_free_cstring_later (GumQuickArgs * self,
                                   const char * s)
{
  if (s == NULL)
    return;

  self->cstrings = g_slist_prepend (self->cstrings, (gpointer) s);
}

static void
gum_quick_args_free_bytes_later (GumQuickArgs * self,
                                 GBytes * b)
{
  if (b == NULL)
    return;

  self->bytes = g_slist_prepend (self->bytes, b);
}

static void
gum_quick_args_free_variant_later (GumQuickArgs * self,
                                   GVariant * v)
{
  if (v == NULL)
    return;

  self->variants = g_slist_prepend (self->variants, v);
}

gboolean
_gum_quick_string_get (JSContext * ctx,
                       JSValueConst val,
                       const char ** str)
{
  if (!JS_IsString (val))
    goto expected_string;

  *str = JS_ToCString (ctx, val);
  return *str != NULL;

expected_string:
  {
    _gum_quick_throw_literal (ctx, "expected a string");
    return FALSE;
  }
}

gboolean
_gum_quick_buffer_view_get (JSContext * ctx,
                            JSValueConst val,
                            GBytes ** bytes)
{
  size_t size = 0;

  if (!JS_IsObject (val))
    return FALSE;

  if (JS_IsArrayBuffer (val))
  {
    uint8_t * data = JS_GetArrayBuffer (ctx, &size, val);
    if (data == NULL && JS_HasException (ctx))
      return FALSE;
    *bytes = g_bytes_new (data, size);
    return TRUE;
  }

  if (JS_GetTypedArrayType (val) >= 0)
  {
    size_t byte_offset = 0, byte_length = 0;
    JSValue buf = JS_GetTypedArrayBuffer (ctx, val, &byte_offset,
        &byte_length, NULL);
    if (JS_IsException (buf))
      return FALSE;

    uint8_t * raw = JS_GetArrayBuffer (ctx, &size, buf);
    if ((raw == NULL && JS_HasException (ctx)) ||
        byte_offset > size || byte_length > size - byte_offset)
    {
      JS_FreeValue (ctx, buf);
      if (!JS_HasException (ctx))
        JS_ThrowTypeError (ctx, "detached or out-of-bounds TypedArray");
      return FALSE;
    }
    *bytes = (raw != NULL && byte_length > 0)
        ? g_bytes_new (raw + byte_offset, byte_length)
        : g_bytes_new (NULL, 0);
    JS_FreeValue (ctx, buf);
    return TRUE;
  }

  /* QuickJS-NG excludes DataView from JS_GetTypedArrayBuffer; handle explicitly. */
  {
    JSValue global_obj = JS_GetGlobalObject (ctx);
    JSValue dv_ctor = JS_GetPropertyStr (ctx, global_obj, "DataView");
    int is_dv = 0;

    if (JS_IsException (dv_ctor))
    {
      JS_FreeValue (ctx, global_obj);
      return FALSE;
    }
    if (JS_IsFunction (ctx, dv_ctor))
      is_dv = JS_IsInstanceOf (ctx, val, dv_ctor);
    JS_FreeValue (ctx, dv_ctor);
    JS_FreeValue (ctx, global_obj);

    if (is_dv < 0)
      return FALSE;

    if (is_dv > 0)
    {
      JSValue buf = JS_UNDEFINED, off_val = JS_UNDEFINED, len_val = JS_UNDEFINED;
      gboolean ok = FALSE;

      buf = JS_GetPropertyStr (ctx, val, "buffer");
      if (!JS_IsException (buf))
        off_val = JS_GetPropertyStr (ctx, val, "byteOffset");
      if (!JS_IsException (buf) && !JS_IsException (off_val))
        len_val = JS_GetPropertyStr (ctx, val, "byteLength");

      if (!JS_IsException (buf) && !JS_IsException (off_val) &&
          !JS_IsException (len_val) && JS_IsArrayBuffer (buf))
      {
        int64_t off = 0, blen = 0;
        if (JS_ToInt64 (ctx, &off, off_val) == 0 &&
            JS_ToInt64 (ctx, &blen, len_val) == 0 &&
            off >= 0 && blen >= 0)
        {
          uint8_t * raw = JS_GetArrayBuffer (ctx, &size, buf);
          if ((raw != NULL || !JS_HasException (ctx)) &&
              (size_t) off <= size && (size_t) blen <= size - (size_t) off)
          {
            *bytes = (raw != NULL && blen > 0)
                ? g_bytes_new (raw + (size_t) off, (size_t) blen)
                : g_bytes_new (NULL, 0);
            ok = TRUE;
          }
        }
      }

      if (!ok && !JS_HasException (ctx))
        JS_ThrowTypeError (ctx, "detached or out-of-bounds DataView");
      JS_FreeValue (ctx, len_val);
      JS_FreeValue (ctx, off_val);
      JS_FreeValue (ctx, buf);
      return ok;
    }
  }

  return FALSE;
}

gboolean
_gum_quick_bytes_get (JSContext * ctx,
                      JSValueConst val,
                      GumQuickCore * core,
                      GBytes ** bytes)
{
  JSValue element = JS_NULL;
  guint8 * tmp_array = NULL;

  if (_gum_quick_buffer_view_get (ctx, val, bytes))
    return TRUE;
  if (JS_HasException (ctx))
    return FALSE;

  if (JS_IsArray (val))
  {
    guint n, i;

    if (!_gum_quick_array_get_length (ctx, val, core, &n))
      return FALSE;

    if (n >= GUM_MAX_JS_BYTE_ARRAY_LENGTH)
      goto array_too_large;

    tmp_array = g_malloc (n);

    for (i = 0; i != n; i++)
    {
      uint32_t u;

      element = JS_GetPropertyUint32 (ctx, val, i);
      if (JS_IsException (element))
        goto propagate_exception;

      if (JS_ToUint32 (ctx, &u, element) != 0)
        goto propagate_exception;

      tmp_array[i] = u;

      JS_FreeValue (ctx, element);
      element = JS_NULL;
    }

    *bytes = g_bytes_new_take (tmp_array, n);
  }
  else
  {
    goto expected_bytes;
  }

  return TRUE;

expected_bytes:
  {
    _gum_quick_throw_literal (ctx, "expected a buffer-like object");
    goto propagate_exception;
  }
array_too_large:
  {
    _gum_quick_throw_literal (ctx, "array too large, use ArrayBuffer instead");
    goto propagate_exception;
  }
propagate_exception:
  {
    JS_FreeValue (ctx, element);
    g_free (tmp_array);

    return FALSE;
  }
}

gboolean
_gum_quick_bytes_parse (JSContext * ctx,
                        JSValueConst val,
                        GumQuickCore * core,
                        GBytes ** bytes)
{
  if (JS_IsString (val))
  {
    size_t len = 0;
    const char * str = JS_ToCStringLen (ctx, &len, val);

    if (str == NULL)
      return FALSE;

    *bytes = g_bytes_new (str, len);

    JS_FreeCString (ctx, str);

    return TRUE;
  }

  return _gum_quick_bytes_get (ctx, val, core, bytes);
}

gboolean
_gum_quick_boolean_get (JSContext * ctx,
                        JSValueConst val,
                        gboolean * b)
{
  if (!JS_IsBool (val))
    goto expected_boolean;

  *b = JS_VALUE_GET_BOOL (val);
  return TRUE;

expected_boolean:
  {
    _gum_quick_throw_literal (ctx, "expected a boolean");
    return FALSE;
  }
}

gboolean
_gum_quick_int_get (JSContext * ctx,
                    JSValueConst val,
                    gint * i)
{
  if (JS_IsNumber (val))
  {
    int32_t v;

    if (JS_ToInt32 (ctx, &v, val) == 0)
    {
      *i = v;
      return TRUE;
    }
  }
  else if (JS_IsBigInt (ctx, val))
  {
    gint64 v;

    if (bigint_parse_i64 (ctx, val, &v) &&
        v >= G_MININT &&
        v <= G_MAXINT)
    {
      *i = (gint) v;
      return TRUE;
    }
  }

  if (!JS_HasException (ctx))
    _gum_quick_throw_literal (ctx, "expected an integer");
  return FALSE;
}

gboolean
_gum_quick_uint_get (JSContext * ctx,
                     JSValueConst val,
                     guint * u)
{
  if (JS_IsNumber (val))
  {
    uint32_t v;

    if (JS_ToUint32 (ctx, &v, val) == 0)
    {
      *u = v;
      return TRUE;
    }
  }
  else if (JS_IsBigInt (ctx, val))
  {
    guint64 v;

    if (bigint_parse_u64 (ctx, val, &v) &&
        v <= G_MAXUINT)
    {
      *u = (guint) v;
      return TRUE;
    }
  }

  if (!JS_HasException (ctx))
    _gum_quick_throw_literal (ctx, "expected an unsigned integer");
  return FALSE;
}

JSValue
_gum_quick_int64_new (JSContext * ctx,
                      gint64 i,
                      GumQuickCore * core)
{
  JSValue wrapper;
  GumQuickInt64 * i64;

  wrapper = JS_NewObjectClass (ctx, core->int64_class);

  i64 = g_slice_new (GumQuickInt64);
  i64->value = i;

  JS_SetOpaque (wrapper, i64);

  return wrapper;
}

gboolean
_gum_quick_int64_unwrap (JSContext * ctx,
                         JSValueConst val,
                         GumQuickCore * core,
                         GumQuickInt64 ** instance)
{
  return _gum_quick_unwrap (ctx, val, core->int64_class, core,
      (gpointer *) instance);
}

gboolean
_gum_quick_int64_get (JSContext * ctx,
                      JSValueConst val,
                      GumQuickCore * core,
                      gint64 * i)
{
  if (JS_IsNumber (val))
  {
    int64_t v;

    if (JS_ToInt64 (ctx, &v, val) != 0)
      return FALSE;

    *i = v;
  }
  else if (JS_IsBigInt (ctx, val))
  {
    const gchar * str = JS_ToCString (ctx, val);
    gchar * end = NULL;
    gint64 parsed;
    gboolean ok;

    if (str == NULL)
      return FALSE;

    errno = 0;
    parsed = g_ascii_strtoll (str, &end, 10);
    ok = errno != ERANGE && end != str && *end == '\0';
    JS_FreeCString (ctx, str);

    if (!ok)
    {
      _gum_quick_throw_literal (ctx, "int64 BigInt out of range");
      return FALSE;
    }

    *i = parsed;
  }
  else
  {
    GumQuickInt64 * i64;

    if (!_gum_quick_int64_unwrap (ctx, val, core, &i64))
      return FALSE;

    *i = i64->value;
  }

  return TRUE;
}

gboolean
_gum_quick_int64_parse (JSContext * ctx,
                        JSValueConst val,
                        GumQuickCore * core,
                        gint64 * i)
{
  if (JS_IsString (val))
  {
    const gchar * value_as_string, * end;
    gboolean valid;

    value_as_string = JS_ToCString (ctx, val);
    if (value_as_string == NULL)
      return FALSE;

    errno = 0;
    if (g_str_has_prefix (value_as_string, "0x"))
    {
      *i = g_ascii_strtoll (value_as_string + 2, (gchar **) &end, 16);
      valid = errno != ERANGE && end != value_as_string + 2 && *end == '\0';
    }
    else
    {
      *i = g_ascii_strtoll (value_as_string, (gchar **) &end, 10);
      valid = errno != ERANGE && end != value_as_string && *end == '\0';
    }

    JS_FreeCString (ctx, value_as_string);

    if (!valid)
      _gum_quick_throw_literal (ctx, "expected an integer");

    return valid;
  }

  return _gum_quick_int64_get (ctx, val, core, i);
}

JSValue
_gum_quick_uint64_new (JSContext * ctx,
                       guint64 u,
                       GumQuickCore * core)
{
  JSValue wrapper;
  GumQuickUInt64 * u64;

  wrapper = JS_NewObjectClass (ctx, core->uint64_class);

  u64 = g_slice_new (GumQuickUInt64);
  u64->value = u;

  JS_SetOpaque (wrapper, u64);

  return wrapper;
}

gboolean
_gum_quick_uint64_unwrap (JSContext * ctx,
                          JSValueConst val,
                          GumQuickCore * core,
                          GumQuickUInt64 ** instance)
{
  return _gum_quick_unwrap (ctx, val, core->uint64_class, core,
      (gpointer *) instance);
}

gboolean
_gum_quick_uint64_get (JSContext * ctx,
                       JSValueConst val,
                       GumQuickCore * core,
                       guint64 * u)
{
  if (JS_IsNumber (val))
  {
    double v;

    if (JS_ToFloat64 (ctx, &v, val) != 0)
      return FALSE;

    if (!isfinite (v) || v < 0 || v >= GUM_DOUBLE_TWO_POW_64)
      goto expected_uint;

    *u = (guint64) v;
  }
  else if (JS_IsBigInt (ctx, val))
  {
    const gchar * str = JS_ToCString (ctx, val);
    gchar * end = NULL;
    gboolean ok = FALSE;

    if (str == NULL)
      return FALSE;

    if (str[0] != '-')
    {
      errno = 0;
      *u = g_ascii_strtoull (str, &end, 10);
      ok = errno != ERANGE && end != str && *end == '\0';
    }

    JS_FreeCString (ctx, str);

    if (!ok)
      goto expected_uint;
  }
  else
  {
    GumQuickUInt64 * u64;

    if (!_gum_quick_uint64_unwrap (ctx, val, core, &u64))
      return FALSE;

    *u = u64->value;
  }

  return TRUE;

expected_uint:
  {
    _gum_quick_throw_literal (ctx, "expected an unsigned integer");
    return FALSE;
  }
}

gboolean
_gum_quick_uint64_parse (JSContext * ctx,
                         JSValueConst val,
                         GumQuickCore * core,
                         guint64 * u)
{
  if (JS_IsString (val))
  {
    const gchar * value_as_string, * end;
    gboolean valid;

    value_as_string = JS_ToCString (ctx, val);
    if (value_as_string == NULL)
      return FALSE;

    errno = 0;
    if (g_str_has_prefix (value_as_string, "0x"))
    {
      *u = g_ascii_strtoull (value_as_string + 2, (gchar **) &end, 16);
      valid = errno != ERANGE && end != value_as_string + 2 && *end == '\0';
    }
    else
    {
      *u = g_ascii_strtoull (value_as_string, (gchar **) &end, 10);
      valid = errno != ERANGE && end != value_as_string && *end == '\0' &&
          value_as_string[0] != '-';
    }

    JS_FreeCString (ctx, value_as_string);

    if (!valid)
      _gum_quick_throw_literal (ctx, "expected an unsigned integer");

    return valid;
  }

  return _gum_quick_uint64_get (ctx, val, core, u);
}

gboolean
_gum_quick_size_get (JSContext * ctx,
                     JSValueConst val,
                     GumQuickCore * core,
                     gsize * size)
{
  GumQuickUInt64 * u64;
  GumQuickInt64 * i64;

  if (JS_IsNumber (val))
  {
    double v;

    if (JS_ToFloat64 (ctx, &v, val) != 0)
      return FALSE;

    if (!isfinite (v) || v < 0 || v >= GUM_DOUBLE_TWO_POW_64 ||
        (sizeof (gsize) == 4 && v > (double) G_MAXSIZE))
      goto expected_uint;

    *size = (gsize) v;
  }
  else if (JS_IsBigInt (ctx, val))
  {
    guint64 u;

    if (!bigint_parse_u64 (ctx, val, &u) || u > G_MAXSIZE)
      goto expected_uint;

    *size = (gsize) u;
  }
  else if (_gum_quick_try_unwrap (val, core->uint64_class, core,
      (gpointer *) &u64))
  {
    if (u64->value > G_MAXSIZE)
      goto expected_uint;

    *size = (gsize) u64->value;
  }
  else if (_gum_quick_try_unwrap (val, core->int64_class, core,
      (gpointer *) &i64))
  {
    if (i64->value < 0 || (guint64) i64->value > G_MAXSIZE)
      goto expected_uint;

    *size = (gsize) i64->value;
  }
  else
  {
    goto expected_uint;
  }

  return TRUE;

expected_uint:
  {
    if (!JS_HasException (ctx))
      _gum_quick_throw_literal (ctx, "expected an unsigned integer");
    return FALSE;
  }
}

gboolean
_gum_quick_ssize_get (JSContext * ctx,
                      JSValueConst val,
                      GumQuickCore * core,
                      gssize * size)
{
  GumQuickInt64 * i64;
  GumQuickUInt64 * u64;

  if (JS_IsNumber (val))
  {
    int64_t v;

    if (JS_ToInt64 (ctx, &v, val) != 0 || v < G_MINSSIZE || v > G_MAXSSIZE)
      goto expected_int;

    *size = (gssize) v;
  }
  else if (JS_IsBigInt (ctx, val))
  {
    gint64 v;

    if (!bigint_parse_i64 (ctx, val, &v) || v < G_MINSSIZE || v > G_MAXSSIZE)
      goto expected_int;

    *size = (gssize) v;
  }
  else if (_gum_quick_try_unwrap (val, core->int64_class, core,
      (gpointer *) &i64))
  {
    if (i64->value < G_MINSSIZE || i64->value > G_MAXSSIZE)
      goto expected_int;

    *size = (gssize) i64->value;
  }
  else if (_gum_quick_try_unwrap (val, core->uint64_class, core,
      (gpointer *) &u64))
  {
    if (u64->value > (guint64) G_MAXSSIZE)
      goto expected_int;

    *size = (gssize) u64->value;
  }
  else
  {
    goto expected_int;
  }

  return TRUE;

expected_int:
  {
    if (!JS_HasException (ctx))
      _gum_quick_throw_literal (ctx, "expected an integer");
    return FALSE;
  }
}

gboolean
_gum_quick_float64_get (JSContext * ctx,
                        JSValueConst val,
                        gdouble * d)
{
  if (JS_IsNumber (val))
  {
    double v;

    if (JS_ToFloat64 (ctx, &v, val) != 0)
      goto expected_number;

    *d = v;
  }
  else if (JS_IsBigInt (ctx, val))
  {
    const gchar * str = JS_ToCString (ctx, val);
    gchar * end = NULL;

    if (str == NULL)
      return FALSE;

    *d = g_ascii_strtod (str, &end);
    JS_FreeCString (ctx, str);
  }
  else
  {
    goto expected_number;
  }

  return TRUE;

expected_number:
  {
    if (!JS_HasException (ctx))
      _gum_quick_throw_literal (ctx, "expected a number");
    return FALSE;
  }
}

JSValue
_gum_quick_enum_new (JSContext * ctx,
                     gint value,
                     GType type)
{
  JSValue result;
  GEnumClass * enum_class;
  GEnumValue * enum_value;

  enum_class = g_type_class_ref (type);

  enum_value = g_enum_get_value (enum_class, value);
  g_assert (enum_value != NULL);

  result = JS_NewString (ctx, enum_value->value_nick);

  g_type_class_unref (enum_class);

  return result;
}

gboolean
_gum_quick_enum_get (JSContext * ctx,
                     JSValueConst val,
                     GType type,
                     gint * value)
{
  gboolean success = FALSE;
  const char * str;
  GEnumClass * enum_class;
  GEnumValue * enum_value;

  str = JS_ToCString (ctx, val);
  if (str == NULL)
    return FALSE;

  enum_class = g_type_class_ref (type);

  enum_value = g_enum_get_value_by_nick (enum_class, str);
  if (enum_value != NULL)
  {
    *value = enum_value->value;
    success = TRUE;
  }
  else
  {
    GString * options;
    guint i;

    options = g_string_new ("");
    for (i = 0; i != enum_class->n_values; i++)
    {
      if (i != 0)
        g_string_append (options, ", ");
      g_string_append (options, enum_class->values[i].value_nick);
    }

    _gum_quick_throw (ctx, "invalid value: %s (expected one of: %s)", str,
        options->str);

    g_string_free (options, TRUE);
  }

  g_type_class_unref (enum_class);
  JS_FreeCString (ctx, str);

  return success;
}

JSValue
_gum_quick_native_pointer_new (JSContext * ctx,
                               gpointer ptr,
                               GumQuickCore * core)
{
  JSValue wrapper;
  GumQuickNativePointer * np;

  wrapper = JS_NewObjectClass (ctx, core->native_pointer_class);

  np = g_slice_new (GumQuickNativePointer);
  np->value = ptr;

  JS_SetOpaque (wrapper, np);

  return wrapper;
}

gboolean
_gum_quick_native_pointer_unwrap (JSContext * ctx,
                                  JSValueConst val,
                                  GumQuickCore * core,
                                  GumQuickNativePointer ** instance)
{
  return _gum_quick_unwrap (ctx, val, core->native_pointer_class, core,
      (gpointer *) instance);
}

gboolean
_gum_quick_native_pointer_get (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               gpointer * ptr)
{
  if (!_gum_quick_native_pointer_try_get (ctx, val, core, ptr))
  {
    _gum_quick_throw_literal (ctx, "expected a pointer");
    return FALSE;
  }

  return TRUE;
}

gboolean
_gum_quick_native_pointer_try_get (JSContext * ctx,
                                   JSValueConst val,
                                   GumQuickCore * core,
                                   gpointer * ptr)
{
  gboolean success = FALSE;
  GumQuickNativePointer * p;

  if (_gum_quick_try_unwrap (val, core->native_pointer_class, core,
      (gpointer *) &p))
  {
    *ptr = p->value;
    success = TRUE;
  }
  else if (JS_IsObject (val))
  {
    JSValue handle;

    handle = JS_GetProperty (ctx, val, GUM_QUICK_CORE_ATOM (core, handle));
    if (!JS_IsException (handle))
    {
      if (_gum_quick_try_unwrap (handle, core->native_pointer_class, core,
          (gpointer *) &p))
      {
        *ptr = p->value;
        success = TRUE;
      }

      JS_FreeValue (ctx, handle);
    }
    else
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }

  return success;
}

gboolean
_gum_quick_native_pointer_parse (JSContext * ctx,
                                 JSValueConst val,
                                 GumQuickCore * core,
                                 gpointer * ptr)
{
  GumQuickUInt64 * u64;
  GumQuickInt64 * i64;

  if (_gum_quick_native_pointer_try_get (ctx, val, core, ptr))
    return TRUE;

  if (JS_IsString (val))
  {
    const gchar * ptr_as_string, * end;
    gboolean valid;

    ptr_as_string = JS_ToCString (ctx, val);
    if (ptr_as_string == NULL)
      return FALSE;

    if (g_str_has_prefix (ptr_as_string, "0x"))
    {
      *ptr = GSIZE_TO_POINTER (
          g_ascii_strtoull (ptr_as_string + 2, (gchar **) &end, 16));
      valid = end != ptr_as_string + 2 && *end == '\0';
    }
    else
    {
      *ptr = GSIZE_TO_POINTER (
          g_ascii_strtoull (ptr_as_string, (gchar **) &end, 10));
      valid = end != ptr_as_string && *end == '\0';
    }

    JS_FreeCString (ctx, ptr_as_string);

    if (!valid)
      goto expected_pointer;
  }
  else if (JS_IsNumber (val))
  {
#if G_BYTE_ORDER == G_LITTLE_ENDIAN || GLIB_SIZEOF_VOID_P == 8
    union
    {
      gpointer p;
      int64_t i;
    } v;
#else
    union
    {
      struct
      {
        gpointer _pad;
        gpointer p;
      };
      int64_t i;
    } v;
#endif

    JS_ToInt64 (ctx, &v.i, val);

    *ptr = v.p;
  }
  else if (_gum_quick_try_unwrap (val, core->uint64_class, core,
      (gpointer *) &u64))
  {
    *ptr = GSIZE_TO_POINTER (u64->value);
  }
  else if (_gum_quick_try_unwrap (val, core->int64_class, core,
      (gpointer *) &i64))
  {
    *ptr = GSIZE_TO_POINTER (i64->value);
  }
  else
  {
    goto expected_pointer;
  }

  return TRUE;

expected_pointer:
  {
    _gum_quick_throw_literal (ctx, "expected a pointer");
    return FALSE;
  }
}

JSValue
_gum_quick_native_resource_new (JSContext * ctx,
                                gpointer data,
                                GDestroyNotify notify,
                                GumQuickCore * core)
{
  JSValue wrapper;
  GumQuickNativeResource * res;
  GumQuickNativePointer * ptr;

  wrapper = JS_NewObjectClass (ctx, core->native_resource_class);

  res = g_slice_new (GumQuickNativeResource);
  ptr = &res->native_pointer;
  ptr->value = data;
  res->ref_count = 1;
  res->notify = notify;

  JS_SetOpaque (wrapper, res);

  return wrapper;
}

void
_gum_quick_native_resource_unref (GumQuickNativeResource * resource)
{
  if (!g_atomic_int_dec_and_test (&resource->ref_count))
    return;

  if (resource->notify != NULL)
    resource->notify (resource->native_pointer.value);

  g_slice_free (GumQuickNativeResource, resource);
}

gboolean
_gum_quick_array_get_length (JSContext * ctx,
                             JSValueConst array,
                             GumQuickCore * core,
                             guint * length)
{
  JSValue val;
  int res;
  uint32_t v;

  val = JS_GetProperty (ctx, array, GUM_QUICK_CORE_ATOM (core, length));
  if (JS_IsException (val))
    return FALSE;

  res = JS_ToUint32 (ctx, &v, val);

  JS_FreeValue (ctx, val);

  if (res != 0)
    return FALSE;

  *length = v;
  return TRUE;
}

gboolean
_gum_quick_js_array_to_strv (JSContext * ctx,
                             JSValueConst array,
                             GumQuickCore * core,
                             gboolean allow_empty,
                             const gchar * empty_error,
                             gchar *** out_strv,
                             guint * out_len)
{
  guint len, i;
  gchar ** strv;

  if (!_gum_quick_array_get_length (ctx, array, core, &len))
    return FALSE;

  if (!allow_empty && len == 0)
  {
    _gum_quick_throw_literal (ctx,
        empty_error != NULL ? empty_error : "expected non-empty array");
    return FALSE;
  }

  if (len > GUM_MAX_JS_STRV_LENGTH)
  {
    _gum_quick_throw_literal (ctx, "array too large");
    return FALSE;
  }

  strv = g_new0 (gchar *, (gsize) len + 1);
  for (i = 0; i < len; i++)
  {
    JSValue item = JS_GetPropertyUint32 (ctx, array, i);
    const char * s;

    if (JS_IsException (item))
    {
      g_strfreev (strv);
      return FALSE;
    }

    s = JS_ToCString (ctx, item);
    JS_FreeValue (ctx, item);
    if (s == NULL)
    {
      g_strfreev (strv);
      return FALSE;
    }

    strv[i] = g_strdup (s);
    JS_FreeCString (ctx, s);
  }

  *out_strv = strv;
  if (out_len != NULL)
    *out_len = len;
  return TRUE;
}

void
_gum_quick_array_buffer_free (JSRuntime * rt,
                              void * opaque,
                              void * ptr)
{
  (void) rt;
  /* Guard against quickjs-ng calling free_func twice after JS_DetachArrayBuffer */
  if (ptr == NULL)
    return;
  g_free (opaque);
}

JSValue
_gum_quick_error_new (JSContext * ctx,
                      const gchar * message,
                      GumQuickCore * core)
{
  (void) core;

  /* JS_NewError runs build_backtrace before message is set; ThrowPlainError sets message first */
  JS_ThrowPlainError (ctx, "%s", message);
  return JS_GetException (ctx);
}

JSValue
_gum_quick_error_new_take_error (JSContext * ctx,
                                 GError ** error,
                                 GumQuickCore * core)
{
  JSValue result;
  GError * e;

  e = g_steal_pointer (error);
  if (e != NULL)
  {
    const gchar * m = e->message;
    GString * message;
    gboolean probably_starts_with_acronym;

    message = g_string_sized_new (strlen (m));

    if (m[0] == '\0')
    {
      g_string_append (message, m);
    }
    else
    {
      probably_starts_with_acronym =
          g_unichar_isupper (g_utf8_get_char (m)) &&
          g_utf8_strlen (m, -1) >= 2 &&
          g_unichar_isupper (g_utf8_get_char (g_utf8_offset_to_pointer (m, 1)));

      if (probably_starts_with_acronym)
      {
        g_string_append (message, m);
      }
      else
      {
        g_string_append_unichar (message,
            g_unichar_tolower (g_utf8_get_char (m)));
        g_string_append (message, g_utf8_offset_to_pointer (m, 1));
      }
    }

    result = _gum_quick_error_new (ctx, message->str, core);

    g_string_free (message, TRUE);
    g_error_free (e);
  }
  else
  {
    result = JS_NULL;
  }

  return result;
}

gboolean
_gum_quick_unwrap (JSContext * ctx,
                   JSValue val,
                   JSClassID klass,
                   GumQuickCore * core,
                   gpointer * instance)
{
  if (!_gum_quick_try_unwrap (val, klass, core, instance))
  {
    JS_ThrowTypeError (ctx, "invalid object class");
    return FALSE;
  }

  return TRUE;
}

gboolean
_gum_quick_try_unwrap (JSValue val,
                       JSClassID klass,
                       GumQuickCore * core,
                       gpointer * instance)
{
  gpointer result;
  JSClassID concrete_class;

  concrete_class = JS_GetClassID (val);
  if (concrete_class == 0)
    return FALSE;

  result = JS_GetOpaque (val, concrete_class);
  if (result == NULL)
    return FALSE;

  if (concrete_class != klass)
  {
    JSClassID base_class = GPOINTER_TO_SIZE (g_hash_table_lookup (
        core->subclasses, GSIZE_TO_POINTER (concrete_class)));
    if (base_class != klass)
      return FALSE;
  }

  *instance = result;
  return TRUE;
}

void
_gum_quick_create_class (JSContext * ctx,
                         const JSClassDef * def,
                         GumQuickCore * core,
                         JSClassID * klass,
                         JSValue * prototype)
{
  JSClassID id = 0;
  JSValue proto;

  /* quickjs-ng allocates JSClassID per JSRuntime; never cache across runtimes */
  JS_NewClassID (core->rt, &id);
  JS_NewClass (core->rt, id, def);

  proto = JS_NewObject (ctx);
  JS_SetClassProto (ctx, id, proto);

  *klass = id;
  *prototype = proto;
}

void
_gum_quick_create_subclass (JSContext * ctx,
                            const JSClassDef * def,
                            JSClassID parent_class,
                            JSValue parent_prototype,
                            GumQuickCore * core,
                            JSClassID * klass,
                            JSValue * prototype)
{
  JSClassID id = 0;
  JSValue proto;

  JS_NewClassID (core->rt, &id);
  JS_NewClass (core->rt, id, def);

  proto = JS_NewObjectProto (ctx, parent_prototype);
  JS_SetClassProto (ctx, id, proto);

  g_hash_table_insert (core->subclasses, GSIZE_TO_POINTER (id),
      GSIZE_TO_POINTER (parent_class));

  *klass = id;
  *prototype = proto;
}

JSValue
_gum_quick_throw (JSContext * ctx,
                  const gchar * format,
                  ...)
{
  JSValue result;
  va_list args;
  gchar * message;

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  result = _gum_quick_throw_literal (ctx, message);
  g_free (message);
  va_end (args);

  return result;
}

JSValue
_gum_quick_throw_literal (JSContext * ctx,
                          const gchar * message)
{
  return JS_Throw (ctx,
      _gum_quick_error_new (ctx, message, JS_GetContextOpaque (ctx)));
}

JSValue
_gum_quick_throw_error (JSContext * ctx,
                        GError ** error)
{
  return JS_Throw (ctx,
      _gum_quick_error_new_take_error (ctx, error, JS_GetContextOpaque (ctx)));
}

/* RFC 3629 / WHATWG UTF-8 validation with 64-bit SWAR ASCII fast path. */
gboolean
_gum_quick_utf8_validate (const guint8 * data,
                          gsize len,
                          GumUtf8ValidateFlags flags,
                          const guint8 ** out_end)
{
  gboolean no_nul = (flags & GUM_UTF8_VALIDATE_NO_NUL) != 0;
  gsize i = 0;

  while (i < len)
  {
    if (data[i] < 0x80)
    {
      while (i + sizeof (guint64) <= len)
      {
        guint64 word;
        memcpy (&word, data + i, sizeof (word));
        if ((word & GUM_UTF8_HIGH_BIT_MASK) != 0 ||
            (no_nul && ((word - GUM_UTF8_LOW_BIT_MASK) & GUM_UTF8_HIGH_BIT_MASK) != 0))
          break;
        i += sizeof (guint64);
      }

      while (i < len && data[i] < 0x80)
      {
        if (no_nul && data[i] == 0x00)
          goto invalid;
        i++;
      }

      if (i >= len)
        break;
    }

    guint8 b0 = data[i];
    if (b0 >= 0xC2 && b0 <= 0xDF)
    {
      if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80)
        goto invalid;
      i += 2;
    }
    else if (b0 >= 0xE0 && b0 <= 0xEF)
    {
      guint8 lo = (b0 == 0xE0) ? 0xA0 : 0x80;
      guint8 hi = (b0 == 0xED) ? 0x9F : 0xBF;
      if (i + 2 >= len || data[i + 1] < lo || data[i + 1] > hi ||
          (data[i + 2] & 0xC0) != 0x80)
        goto invalid;
      i += 3;
    }
    else if (b0 >= 0xF0 && b0 <= 0xF4)
    {
      guint8 lo = (b0 == 0xF0) ? 0x90 : 0x80;
      guint8 hi = (b0 == 0xF4) ? 0x8F : 0xBF;
      if (i + 3 >= len || data[i + 1] < lo || data[i + 1] > hi ||
          (data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80)
        goto invalid;
      i += 4;
    }
    else
    {
      goto invalid;
    }
  }

  if (out_end != NULL)
    *out_end = (len > 0) ? (data + len) : data;
  return TRUE;

invalid:
  if (out_end != NULL)
    *out_end = data + i;
  return FALSE;
}
