/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Pure-C WHATWG TextEncoder & TextDecoder (UTF-8) with 64-bit SWAR fast path.
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <string.h>

#define GUM_UTF8_HIGH_BIT_MASK 0x8080808080808080ULL
#define GUM_UTF8_STACK_MERGE   256

typedef struct _GumTextDecoder GumTextDecoder;

struct _GumTextDecoder
{
  gboolean fatal;
  gboolean ignore_bom;
  gboolean bom_seen;
  guint8 pending[3];
  guint8 pending_len;
};

GUMJS_DECLARE_CONSTRUCTOR (gumjs_text_encoder_construct)
GUMJS_DECLARE_GETTER (gumjs_text_encoder_get_encoding)
GUMJS_DECLARE_FUNCTION (gumjs_text_encoder_encode)
GUMJS_DECLARE_FUNCTION (gumjs_text_encoder_encode_into)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_text_decoder_construct)
GUMJS_DECLARE_FINALIZER (gumjs_text_decoder_finalize)
GUMJS_DECLARE_GETTER (gumjs_text_decoder_get_encoding)
GUMJS_DECLARE_GETTER (gumjs_text_decoder_get_fatal)
GUMJS_DECLARE_GETTER (gumjs_text_decoder_get_ignore_bom)
GUMJS_DECLARE_FUNCTION (gumjs_text_decoder_decode)

GUMJS_DECLARE_FUNCTION (gumjs_base64_encode)
GUMJS_DECLARE_FUNCTION (gumjs_base64_decode)

static const JSCFunctionListEntry gumjs_base64_entries[] =
{
  JS_CFUNC_DEF ("encode", 1, gumjs_base64_encode),
  JS_CFUNC_DEF ("decode", 1, gumjs_base64_decode),
};

static const JSClassDef gumjs_text_encoder_def =
{
  .class_name = "TextEncoder",
};

static const JSCFunctionListEntry gumjs_text_encoder_entries[] =
{
  JS_CGETSET_DEF ("encoding", gumjs_text_encoder_get_encoding, NULL),
  JS_CFUNC_DEF ("encode", 1, gumjs_text_encoder_encode),
  JS_CFUNC_DEF ("encodeInto", 2, gumjs_text_encoder_encode_into),
};

static const JSClassDef gumjs_text_decoder_def =
{
  .class_name = "TextDecoder",
  .finalizer = gumjs_text_decoder_finalize,
};

static const JSCFunctionListEntry gumjs_text_decoder_entries[] =
{
  JS_CGETSET_DEF ("encoding", gumjs_text_decoder_get_encoding, NULL),
  JS_CGETSET_DEF ("fatal", gumjs_text_decoder_get_fatal, NULL),
  JS_CGETSET_DEF ("ignoreBOM", gumjs_text_decoder_get_ignore_bom, NULL),
  JS_CFUNC_DEF ("decode", 2, gumjs_text_decoder_decode),
};

void
_gum_quick_encoding_init (GumQuickGlib * self,
                          JSValue ns,
                          GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  _gum_quick_create_class (ctx, &gumjs_text_encoder_def, core,
      &self->text_encoder_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_text_encoder_construct,
      gumjs_text_encoder_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_text_encoder_entries,
      G_N_ELEMENTS (gumjs_text_encoder_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_text_encoder_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_text_decoder_def, core,
      &self->text_decoder_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_text_decoder_construct,
      gumjs_text_decoder_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_text_decoder_entries,
      G_N_ELEMENTS (gumjs_text_decoder_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_text_decoder_def.class_name, ctor,
      JS_PROP_C_W_E);

  JSValue b64 = _gum_quick_define_namespace (ctx, ns, "Base64",
      gumjs_base64_entries, G_N_ELEMENTS (gumjs_base64_entries));
  JS_FreeValue (ctx, b64);
}

static GumQuickGlib *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "glib");
}

/* WHATWG UTF-8 validation with 64-bit SWAR ASCII fast path (allows NUL & nonchars). */
static gboolean
utf8_bytes_are_valid (const guint8 * data,
                      gsize len)
{
  gsize i = 0;

  while (i < len)
  {
    while (i + sizeof (guint64) <= len)
    {
      guint64 word;
      memcpy (&word, data + i, sizeof (word));
      if ((word & GUM_UTF8_HIGH_BIT_MASK) != 0)
        break;
      i += sizeof (guint64);
    }

    if (i >= len)
      break;

    guint8 b0 = data[i];
    if (b0 < 0x80)
    {
      i++;
    }
    else if (b0 >= 0xC2 && b0 <= 0xDF)
    {
      if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80)
        return FALSE;
      i += 2;
    }
    else if (b0 >= 0xE0 && b0 <= 0xEF)
    {
      guint8 lo = (b0 == 0xE0) ? 0xA0 : 0x80;
      guint8 hi = (b0 == 0xED) ? 0x9F : 0xBF;
      if (i + 2 >= len || data[i + 1] < lo || data[i + 1] > hi ||
          (data[i + 2] & 0xC0) != 0x80)
        return FALSE;
      i += 3;
    }
    else if (b0 >= 0xF0 && b0 <= 0xF4)
    {
      guint8 lo = (b0 == 0xF0) ? 0x90 : 0x80;
      guint8 hi = (b0 == 0xF4) ? 0x8F : 0xBF;
      if (i + 3 >= len || data[i + 1] < lo || data[i + 1] > hi ||
          (data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80)
        return FALSE;
      i += 4;
    }
    else
    {
      return FALSE;
    }
  }
  return TRUE;
}

/* Trailing incomplete UTF-8 prefix length (0..3 bytes) for streaming chunks. */
static guint8
utf8_trailing_incomplete_len (const guint8 * data,
                              gsize len)
{
  gsize max_back = (len < 3) ? len : 3;

  for (gsize back = 1; back <= max_back; back++)
  {
    guint8 b0 = data[len - back];

    if ((b0 & 0xC0) == 0x80)
      continue;

    if (b0 >= 0xC2 && b0 <= 0xDF)
      return (back < 2) ? (guint8) back : 0;

    if (b0 >= 0xE0 && b0 <= 0xEF)
    {
      if (back >= 3)
        return 0;
      if (back == 2)
      {
        guint8 b1 = data[len - 1];
        guint8 lo = (b0 == 0xE0) ? 0xA0 : 0x80;
        guint8 hi = (b0 == 0xED) ? 0x9F : 0xBF;
        return (b1 >= lo && b1 <= hi) ? 2 : 0;
      }
      return 1;
    }

    if (b0 >= 0xF0 && b0 <= 0xF4)
    {
      if (back >= 4)
        return 0;
      if (back >= 2)
      {
        guint8 b1 = data[len - back + 1];
        guint8 lo = (b0 == 0xF0) ? 0x90 : 0x80;
        guint8 hi = (b0 == 0xF4) ? 0x8F : 0xBF;
        if (b1 < lo || b1 > hi)
          return 0;
      }
      return (guint8) back;
    }

    return 0;
  }

  return 0;
}

static JSValue
utf8_decode_bytes (JSContext * ctx,
                   const guint8 * data,
                   gsize len,
                   gboolean fatal)
{
  GString * out;
  JSValue res;

  if (len == 0)
    return JS_NewStringLen (ctx, "", 0);

  if (utf8_bytes_are_valid (data, len))
    return JS_NewStringLen (ctx, (const char *) data, len);

  if (fatal)
  {
    return JS_ThrowTypeError (ctx,
        "The encoded data was not valid for encoding utf-8");
  }

  /* WHATWG maximal-subpart U+FFFD replacement */
  out = g_string_sized_new (len + 16);
  for (gsize i = 0; i < len; )
  {
    guint8 b0 = data[i];

    if (b0 < 0x80)
    {
      gsize start = i++;
      while (i < len && data[i] < 0x80)
        i++;
      g_string_append_len (out, (const gchar *) (data + start), i - start);
    }
    else if (b0 >= 0xC2 && b0 <= 0xDF)
    {
      if (i + 1 < len && (data[i + 1] & 0xC0) == 0x80)
      {
        g_string_append_len (out, (const gchar *) (data + i), 2);
        i += 2;
      }
      else
      {
        g_string_append_len (out, "\xEF\xBF\xBD", 3);
        i += 1;
      }
    }
    else if (b0 >= 0xE0 && b0 <= 0xEF)
    {
      guint8 lo = (b0 == 0xE0) ? 0xA0 : 0x80;
      guint8 hi = (b0 == 0xED) ? 0x9F : 0xBF;
      if (i + 1 < len && data[i + 1] >= lo && data[i + 1] <= hi)
      {
        if (i + 2 < len && (data[i + 2] & 0xC0) == 0x80)
        {
          g_string_append_len (out, (const gchar *) (data + i), 3);
          i += 3;
        }
        else
        {
          g_string_append_len (out, "\xEF\xBF\xBD", 3);
          i += 2;
        }
      }
      else
      {
        g_string_append_len (out, "\xEF\xBF\xBD", 3);
        i += 1;
      }
    }
    else if (b0 >= 0xF0 && b0 <= 0xF4)
    {
      guint8 lo = (b0 == 0xF0) ? 0x90 : 0x80;
      guint8 hi = (b0 == 0xF4) ? 0x8F : 0xBF;
      if (i + 1 < len && data[i + 1] >= lo && data[i + 1] <= hi)
      {
        if (i + 2 < len && (data[i + 2] & 0xC0) == 0x80)
        {
          if (i + 3 < len && (data[i + 3] & 0xC0) == 0x80)
          {
            g_string_append_len (out, (const gchar *) (data + i), 4);
            i += 4;
          }
          else
          {
            g_string_append_len (out, "\xEF\xBF\xBD", 3);
            i += 3;
          }
        }
        else
        {
          g_string_append_len (out, "\xEF\xBF\xBD", 3);
          i += 2;
        }
      }
      else
      {
        g_string_append_len (out, "\xEF\xBF\xBD", 3);
        i += 1;
      }
    }
    else
    {
      g_string_append_len (out, "\xEF\xBF\xBD", 3);
      i += 1;
    }
  }

  res = JS_NewStringLen (ctx, out->str, out->len);
  g_string_free (out, TRUE);
  return res;
}

static gboolean
get_buffer_source_span (JSContext * ctx,
                        JSValueConst val,
                        const guint8 ** out_ptr,
                        gsize * out_len,
                        JSValue * out_owner)
{
  *out_ptr = NULL;
  *out_len = 0;
  *out_owner = JS_UNDEFINED;

  if (JS_IsArrayBuffer (val))
  {
    size_t sz = 0;
    uint8_t * p = JS_GetArrayBuffer (ctx, &sz, val);
    if (p == NULL && JS_HasException (ctx))
      return FALSE;
    *out_ptr = p;
    *out_len = sz;
    return TRUE;
  }

  if (JS_GetTypedArrayType (val) >= 0)
  {
    size_t off = 0, len = 0, bpe = 0, ab_sz = 0;
    JSValue ab = JS_GetTypedArrayBuffer (ctx, val, &off, &len, &bpe);
    if (JS_IsException (ab))
      return FALSE;
    uint8_t * p = JS_GetArrayBuffer (ctx, &ab_sz, ab);
    if ((p == NULL && JS_HasException (ctx)) || off > ab_sz || len > ab_sz - off)
    {
      JS_FreeValue (ctx, ab);
      if (!JS_HasException (ctx))
        JS_ThrowTypeError (ctx, "detached or out-of-bounds TypedArray");
      return FALSE;
    }
    *out_ptr = (p != NULL) ? p + off : NULL;
    *out_len = len;
    *out_owner = ab;
    return TRUE;
  }

  if (JS_IsObject (val))
  {
    JSValue global = JS_GetGlobalObject (ctx);
    JSValue dv_ctor = JS_GetPropertyStr (ctx, global, "DataView");
    int is_dv = JS_IsFunction (ctx, dv_ctor)
        ? JS_IsInstanceOf (ctx, val, dv_ctor) : 0;
    JS_FreeValue (ctx, dv_ctor);
    JS_FreeValue (ctx, global);

    if (is_dv < 0)
      return FALSE;

    if (is_dv > 0)
    {
      JSValue ab = JS_UNDEFINED, off_v = JS_UNDEFINED, len_v = JS_UNDEFINED;
      int64_t off = 0, len = 0;
      size_t ab_sz = 0;
      gboolean ok = FALSE;

      ab = JS_GetPropertyStr (ctx, val, "buffer");
      if (!JS_IsException (ab))
        off_v = JS_GetPropertyStr (ctx, val, "byteOffset");
      if (!JS_IsException (ab) && !JS_IsException (off_v))
        len_v = JS_GetPropertyStr (ctx, val, "byteLength");

      if (!JS_IsException (ab) && !JS_IsException (off_v) &&
          !JS_IsException (len_v) && JS_IsArrayBuffer (ab) &&
          JS_ToInt64 (ctx, &off, off_v) == 0 &&
          JS_ToInt64 (ctx, &len, len_v) == 0 &&
          off >= 0 && len >= 0)
      {
        uint8_t * p = JS_GetArrayBuffer (ctx, &ab_sz, ab);
        if ((p != NULL || !JS_HasException (ctx)) &&
            (gsize) off <= ab_sz && (gsize) len <= ab_sz - (gsize) off)
        {
          *out_ptr = (p != NULL) ? p + (gsize) off : NULL;
          *out_len = (gsize) len;
          *out_owner = ab;
          ab = JS_UNDEFINED;
          ok = TRUE;
        }
      }

      JS_FreeValue (ctx, len_v);
      JS_FreeValue (ctx, off_v);
      JS_FreeValue (ctx, ab);
      if (ok)
        return TRUE;
      if (!JS_HasException (ctx))
        JS_ThrowTypeError (ctx, "detached or out-of-bounds DataView");
      return FALSE;
    }
  }

  JS_ThrowTypeError (ctx, "expected an ArrayBuffer or ArrayBufferView");
  return FALSE;
}

static gboolean
is_utf8_label (const gchar * label)
{
  static const gchar * const k_labels[] =
  {
    "utf-8",
    "utf8",
    "unicode-1-1-utf-8",
    "unicode11utf8",
    "unicode20utf8",
    "x-unicode20utf8",
  };
  const gchar * start = label;
  const gchar * end;
  gsize len;
  gchar buf[32];

  while (*start == ' ' || *start == '\t' || *start == '\n' ||
      *start == '\r' || *start == '\f')
    start++;

  end = start + strlen (start);
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' ||
      end[-1] == '\n' || end[-1] == '\r' || end[-1] == '\f'))
    end--;

  len = (gsize) (end - start);
  if (len == 0 || len >= sizeof (buf))
    return FALSE;

  for (gsize i = 0; i < len; i++)
    buf[i] = g_ascii_tolower (start[i]);
  buf[len] = '\0';

  for (guint i = 0; i < G_N_ELEMENTS (k_labels); i++)
  {
    if (strcmp (buf, k_labels[i]) == 0)
      return TRUE;
  }
  return FALSE;
}

/* ── TextEncoder ─────────────────────────────────────────────────────────── */

GUMJS_DEFINE_CONSTRUCTOR (gumjs_text_encoder_construct)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  JSValue proto, obj;

  if (JS_IsUndefined (new_target))
    return JS_ThrowTypeError (ctx, "TextEncoder constructor requires 'new'");

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  if (JS_IsException (proto))
    return JS_EXCEPTION;

  obj = JS_NewObjectProtoClass (ctx, proto, parent->text_encoder_class);
  JS_FreeValue (ctx, proto);
  return obj;
}

GUMJS_DEFINE_GETTER (gumjs_text_encoder_get_encoding)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  if (JS_GetClassID (this_val) != parent->text_encoder_class)
    return JS_ThrowTypeError (ctx, "expected a TextEncoder instance");
  return JS_NewString (ctx, "utf-8");
}

GUMJS_DEFINE_FUNCTION (gumjs_text_encoder_encode)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  const char * str;
  size_t len = 0;
  guint8 * buf;
  JSValue u8;

  if (JS_GetClassID (this_val) != parent->text_encoder_class)
    return JS_ThrowTypeError (ctx, "expected a TextEncoder instance");

  if (args->count == 0 || JS_IsUndefined (args->elements[0]))
    return JS_NewUint8ArrayCopy (ctx, (const uint8_t *) "", 0);

  str = JS_ToCStringLen (ctx, &len, args->elements[0]);
  if (str == NULL)
    return JS_EXCEPTION;

  if (utf8_bytes_are_valid ((const guint8 *) str, len))
  {
    u8 = JS_NewUint8ArrayCopy (ctx, (const uint8_t *) str, len);
    JS_FreeCString (ctx, str);
    return u8;
  }

  /* Slow path: replace CESU-8 lone surrogates (ED [A0..BF] [80..BF]) with U+FFFD. */
  buf = g_malloc (len > 0 ? len : 1);
  memcpy (buf, str, len);
  JS_FreeCString (ctx, str);

  for (gsize i = 0; i + 2 < len; i++)
  {
    if (buf[i] == 0xED && (buf[i + 1] & 0xE0) == 0xA0 &&
        (buf[i + 2] & 0xC0) == 0x80)
    {
      buf[i] = 0xEF;
      buf[i + 1] = 0xBF;
      buf[i + 2] = 0xBD;
      i += 2;
    }
  }

  /* Copy into Uint8Array directly to avoid JS_NewUint8Array two-stage free_func ambiguity. */
  u8 = JS_NewUint8ArrayCopy (ctx, buf, len);
  g_free (buf);
  return u8;
}

GUMJS_DEFINE_FUNCTION (gumjs_text_encoder_encode_into)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  const char * src_str;
  size_t src_len = 0, dst_len = 0;
  const guint8 * src;
  uint8_t * dst;
  gsize si = 0, read = 0, written = 0;
  JSValue res;

  if (JS_GetClassID (this_val) != parent->text_encoder_class)
    return JS_ThrowTypeError (ctx, "expected a TextEncoder instance");

  if (args->count < 2 ||
      JS_GetTypedArrayType (args->elements[1]) != JS_TYPED_ARRAY_UINT8)
    return JS_ThrowTypeError (ctx, "destination must be a Uint8Array");

  /* Convert source before touching destination pointer (guards against toString detach). */
  src_str = JS_ToCStringLen (ctx, &src_len, args->elements[0]);
  if (src_str == NULL)
    return JS_EXCEPTION;

  dst = JS_GetUint8Array (ctx, &dst_len, args->elements[1]);
  if (dst == NULL && JS_HasException (ctx))
  {
    JS_FreeCString (ctx, src_str);
    return JS_EXCEPTION;
  }

  src = (const guint8 *) src_str;
  while (si < src_len && written < dst_len)
  {
    /* 64-bit SWAR ASCII bulk copy */
    while (si + sizeof (guint64) <= src_len &&
        written + sizeof (guint64) <= dst_len)
    {
      guint64 word;
      memcpy (&word, src + si, sizeof (word));
      if ((word & GUM_UTF8_HIGH_BIT_MASK) != 0)
        break;
      memcpy (dst + written, &word, sizeof (word));
      si += sizeof (guint64);
      written += sizeof (guint64);
      read += sizeof (guint64);
    }

    if (si >= src_len || written >= dst_len)
      break;

    guint8 b0 = src[si];
    if (b0 < 0x80)
    {
      dst[written++] = b0;
      si++;
      read++;
    }
    else if (b0 < 0xE0)
    {
      if (written + 2 > dst_len || si + 2 > src_len)
        break;
      dst[written] = src[si];
      dst[written + 1] = src[si + 1];
      written += 2;
      si += 2;
      read += 1;
    }
    else if (b0 < 0xF0)
    {
      if (written + 3 > dst_len || si + 3 > src_len)
        break;
      if (b0 == 0xED && (src[si + 1] & 0xE0) == 0xA0)
      {
        dst[written] = 0xEF;
        dst[written + 1] = 0xBF;
        dst[written + 2] = 0xBD;
      }
      else
      {
        dst[written] = src[si];
        dst[written + 1] = src[si + 1];
        dst[written + 2] = src[si + 2];
      }
      written += 3;
      si += 3;
      read += 1;
    }
    else
    {
      if (written + 4 > dst_len || si + 4 > src_len)
        break;
      memcpy (dst + written, src + si, 4);
      written += 4;
      si += 4;
      read += 2;
    }
  }

  JS_FreeCString (ctx, src_str);

  res = JS_NewObject (ctx);
  if (JS_IsException (res))
    return JS_EXCEPTION;
  JS_DefinePropertyValueStr (ctx, res, "read", JS_NewInt64 (ctx, (int64_t) read),
      JS_PROP_C_W_E);
  JS_DefinePropertyValueStr (ctx, res, "written",
      JS_NewInt64 (ctx, (int64_t) written), JS_PROP_C_W_E);
  return res;
}

/* ── TextDecoder ─────────────────────────────────────────────────────────── */

GUMJS_DEFINE_CONSTRUCTOR (gumjs_text_decoder_construct)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  gboolean fatal = FALSE;
  gboolean ignore_bom = FALSE;
  JSValue proto, obj;
  GumTextDecoder * dec;

  if (JS_IsUndefined (new_target))
    return JS_ThrowTypeError (ctx, "TextDecoder constructor requires 'new'");

  if (args->count >= 1 && !JS_IsUndefined (args->elements[0]))
  {
    size_t label_len = 0;
    const char * label = JS_ToCStringLen (ctx, &label_len, args->elements[0]);
    gboolean valid;
    if (label == NULL)
      return JS_EXCEPTION;
    valid = (memchr (label, '\0', label_len) == NULL) && is_utf8_label (label);
    if (!valid)
    {
      JSValue err = JS_ThrowRangeError (ctx,
          "The encoding label provided ('%s') is invalid.", label);
      JS_FreeCString (ctx, label);
      return err;
    }
    JS_FreeCString (ctx, label);
  }

  if (args->count >= 2 && !JS_IsUndefined (args->elements[1]) &&
      !JS_IsNull (args->elements[1]))
  {
    JSValue opts = args->elements[1];
    JSValue v;

    if (!JS_IsObject (opts))
      return JS_ThrowTypeError (ctx, "options must be an object");

    v = JS_GetPropertyStr (ctx, opts, "fatal");
    if (JS_IsException (v))
      return JS_EXCEPTION;
    fatal = JS_ToBool (ctx, v) > 0;
    JS_FreeValue (ctx, v);

    v = JS_GetPropertyStr (ctx, opts, "ignoreBOM");
    if (JS_IsException (v))
      return JS_EXCEPTION;
    ignore_bom = JS_ToBool (ctx, v) > 0;
    JS_FreeValue (ctx, v);
  }

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  if (JS_IsException (proto))
    return JS_EXCEPTION;

  obj = JS_NewObjectProtoClass (ctx, proto, parent->text_decoder_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (obj))
    return JS_EXCEPTION;

  dec = g_slice_new0 (GumTextDecoder);
  dec->fatal = fatal;
  dec->ignore_bom = ignore_bom;
  JS_SetOpaque (obj, dec);
  return obj;
}

GUMJS_DEFINE_FINALIZER (gumjs_text_decoder_finalize)
{
  GumTextDecoder * dec = JS_GetOpaque (val, JS_GetClassID (val));
  if (dec != NULL)
    g_slice_free (GumTextDecoder, dec);
}

static gboolean
text_decoder_unwrap (JSContext * ctx,
                     JSValueConst val,
                     GumQuickCore * core,
                     GumTextDecoder ** out_dec)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->text_decoder_class, core,
      (gpointer *) out_dec);
}

GUMJS_DEFINE_GETTER (gumjs_text_decoder_get_encoding)
{
  GumTextDecoder * dec;
  if (!text_decoder_unwrap (ctx, this_val, core, &dec))
    return JS_EXCEPTION;
  return JS_NewString (ctx, "utf-8");
}

GUMJS_DEFINE_GETTER (gumjs_text_decoder_get_fatal)
{
  GumTextDecoder * dec;
  if (!text_decoder_unwrap (ctx, this_val, core, &dec))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, dec->fatal);
}

GUMJS_DEFINE_GETTER (gumjs_text_decoder_get_ignore_bom)
{
  GumTextDecoder * dec;
  if (!text_decoder_unwrap (ctx, this_val, core, &dec))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, dec->ignore_bom);
}

GUMJS_DEFINE_FUNCTION (gumjs_text_decoder_decode)
{
  GumTextDecoder * dec;
  gboolean stream = FALSE;
  const guint8 * in_ptr = NULL;
  gsize in_len = 0;
  JSValue owner = JS_UNDEFINED;
  guint8 stack_buf[GUM_UTF8_STACK_MERGE];
  guint8 * heap_buf = NULL;
  const guint8 * data;
  gsize len;
  JSValue res;

  if (!text_decoder_unwrap (ctx, this_val, core, &dec))
    return JS_EXCEPTION;

  /* Parse options BEFORE acquiring buffer pointer (guards against getter detach). */
  if (args->count >= 2 && !JS_IsUndefined (args->elements[1]) &&
      !JS_IsNull (args->elements[1]))
  {
    JSValue opts = args->elements[1];
    JSValue sv;
    if (!JS_IsObject (opts))
      return JS_ThrowTypeError (ctx, "options must be an object");
    sv = JS_GetPropertyStr (ctx, opts, "stream");
    if (JS_IsException (sv))
      return JS_EXCEPTION;
    stream = JS_ToBool (ctx, sv) > 0;
    JS_FreeValue (ctx, sv);
  }

  if (args->count >= 1 && !JS_IsUndefined (args->elements[0]))
  {
    if (!get_buffer_source_span (ctx, args->elements[0], &in_ptr, &in_len,
        &owner))
      return JS_EXCEPTION;
  }

  if (dec->pending_len == 0)
  {
    data = in_ptr;
    len = in_len;
  }
  else
  {
    gsize total = dec->pending_len + in_len;
    guint8 * merged = (total <= sizeof (stack_buf))
        ? stack_buf
        : (heap_buf = g_malloc (total));
    memcpy (merged, dec->pending, dec->pending_len);
    if (in_len > 0)
      memcpy (merged + dec->pending_len, in_ptr, in_len);
    dec->pending_len = 0;
    data = merged;
    len = total;
  }

  if (!dec->ignore_bom && !dec->bom_seen)
  {
    if (stream && len > 0 && len < 3 &&
        data[0] == 0xEF && (len == 1 || data[1] == 0xBB))
    {
      memcpy (dec->pending, data, len);
      dec->pending_len = (guint8) len;
      g_free (heap_buf);
      JS_FreeValue (ctx, owner);
      return JS_NewStringLen (ctx, "", 0);
    }

    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
    {
      data += 3;
      len -= 3;
      dec->bom_seen = TRUE;
    }
    else if (len > 0 || !stream)
    {
      dec->bom_seen = TRUE;
    }
  }

  guint8 tail = 0;
  if (stream)
  {
    tail = utf8_trailing_incomplete_len (data, len);
    len -= tail;
  }
  else
  {
    dec->pending_len = 0;
    dec->bom_seen = FALSE;
  }

  res = utf8_decode_bytes (ctx, data, len, dec->fatal);
  if (stream && tail > 0)
  {
    if (!JS_IsException (res))
    {
      memcpy (dec->pending, data + len, tail);
      dec->pending_len = tail;
    }
    else
    {
      dec->pending_len = 0;
    }
  }
  g_free (heap_buf);
  JS_FreeValue (ctx, owner);
  return res;
}

/* ── Base64 ──────────────────────────────────────────────────────────────── */

GUMJS_DEFINE_FUNCTION (gumjs_base64_encode)
{
  GBytes * bytes;
  gconstpointer data;
  gsize size;
  gchar * encoded;
  JSValue res;

  if (!_gum_quick_args_parse (args, "B~", &bytes))
    return JS_EXCEPTION;

  data = g_bytes_get_data (bytes, &size);
  encoded = g_base64_encode ((const guchar *) data, size);
  res = JS_NewString (ctx, encoded);
  g_free (encoded);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_base64_decode)
{
  const gchar * text;
  gsize out_len = 0;
  guchar * decoded;
  JSValue ab;

  if (!_gum_quick_args_parse (args, "s", &text))
    return JS_EXCEPTION;

  decoded = g_base64_decode (text, &out_len);
  ab = JS_NewArrayBuffer (ctx, decoded, out_len,
      _gum_quick_array_buffer_free, decoded, FALSE);
  if (JS_IsException (ab))
    g_free (decoded);
  return ab;
}
