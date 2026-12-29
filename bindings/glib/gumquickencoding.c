/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Pure-C WHATWG TextEncoder & TextDecoder (UTF-8) with 64-bit SWAR fast path.
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <string.h>

#define GUM_UTF8_STACK_MERGE 256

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

  if (_gum_quick_utf8_validate (data, len, GUM_UTF8_VALIDATE_DEFAULT, NULL))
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

  if (JS_IsUndefined (new_target))
    return JS_ThrowTypeError (ctx, "TextEncoder constructor requires 'new'");

  return _gum_quick_create_instance (ctx, new_target,
      parent->text_encoder_class, core);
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
  guint8 * owned = NULL;
  const guint8 * utf8;
  JSValue u8;

  if (JS_GetClassID (this_val) != parent->text_encoder_class)
    return JS_ThrowTypeError (ctx, "expected a TextEncoder instance");

  if (args->count == 0 || JS_IsUndefined (args->elements[0]))
    return JS_NewUint8ArrayCopy (ctx, (const uint8_t *) "", 0);

  str = JS_ToCStringLen (ctx, &len, args->elements[0]);
  if (str == NULL)
    return JS_EXCEPTION;

  utf8 = _gum_quick_utf8_replace_surrogates ((const guint8 *) str, len, &owned);
  if (utf8 == NULL)
  {
    JS_FreeCString (ctx, str);
    return _gum_quick_throw_literal (ctx, "out of memory");
  }

  /* Copy into Uint8Array directly to avoid JS_NewUint8Array two-stage free_func ambiguity. */
  u8 = JS_NewUint8ArrayCopy (ctx, utf8, len);
  g_free (owned);
  JS_FreeCString (ctx, str);
  return u8;
}

GUMJS_DEFINE_FUNCTION (gumjs_text_encoder_encode_into)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  const char * src_str;
  size_t src_len = 0;
  GumQuickBufferSpan span = { NULL, 0, JS_UNDEFINED };
  const guint8 * src;
  uint8_t * dst;
  size_t dst_len;
  gsize si = 0, read = 0, written = 0;
  JSValue res;

  if (JS_GetClassID (this_val) != parent->text_encoder_class)
    return JS_ThrowTypeError (ctx, "expected a TextEncoder instance");

  if (args->count < 2)
    return JS_ThrowTypeError (ctx, "encodeInto requires 2 arguments");

  /* WebIDL left-to-right conversion: coerce arg0 (incl. undefined -> "undefined")
   * BEFORE validating & reading arg1 (guards against toString detach/resize). */
  src_str = JS_ToCStringLen (ctx, &src_len, args->elements[0]);
  if (src_str == NULL)
    return JS_EXCEPTION;

  if (JS_GetTypedArrayType (args->elements[1]) != JS_TYPED_ARRAY_UINT8)
  {
    JS_FreeCString (ctx, src_str);
    return JS_ThrowTypeError (ctx, "destination must be a Uint8Array");
  }

  /* P0-3: use safe _gum_quick_buffer_span_get (live RAB length) instead of
   * JS_GetUint8Array (stale ta->length on shrunk ResizableArrayBuffer). */
  if (!_gum_quick_buffer_span_get (ctx, args->elements[1], core, &span))
  {
    JS_FreeCString (ctx, src_str);
    if (!JS_HasException (ctx))
      JS_ThrowTypeError (ctx, "destination Uint8Array buffer is detached");
    return JS_EXCEPTION;
  }

  dst = span.data;
  dst_len = span.size;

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

  _gum_quick_buffer_span_release (ctx, &span);
  JS_FreeCString (ctx, src_str);

  res = JS_NewObject (ctx);
  if (JS_IsException (res))
    return JS_EXCEPTION;
  if (JS_DefinePropertyValueStr (ctx, res, "read",
          JS_NewInt64 (ctx, (int64_t) read), JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr (ctx, res, "written",
          JS_NewInt64 (ctx, (int64_t) written), JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, res);
    return JS_EXCEPTION;
  }
  return res;
}

/* ── TextDecoder ─────────────────────────────────────────────────────────── */

GUMJS_DEFINE_CONSTRUCTOR (gumjs_text_decoder_construct)
{
  GumQuickGlib * parent = gumjs_get_parent_module (core);
  gboolean fatal = FALSE;
  gboolean ignore_bom = FALSE;
  JSValue obj;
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

  obj = _gum_quick_create_instance (ctx, new_target,
      parent->text_decoder_class, core);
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
  GumQuickBufferSpan span = { NULL, 0, JS_UNDEFINED };
  const guint8 * in_ptr = NULL;
  gsize in_len = 0;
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
    if (!_gum_quick_buffer_span_get (ctx, args->elements[0], core, &span))
    {
      if (!JS_HasException (ctx))
        JS_ThrowTypeError (ctx, "expected an ArrayBuffer or ArrayBufferView");
      return JS_EXCEPTION;
    }
    in_ptr = span.data;
    in_len = span.size;
  }

  /* Fast-path split BOM across streaming chunks without copying a large payload. */
  if (dec->pending_len > 0 && !dec->ignore_bom && !dec->bom_seen &&
      dec->pending[0] == 0xEF &&
      (dec->pending_len == 1 || dec->pending[1] == 0xBB))
  {
    gsize need = 3 - dec->pending_len;
    if (in_len >= need &&
        (dec->pending_len == 2 ? in_ptr[0] == 0xBF
                               : (in_ptr[0] == 0xBB && in_ptr[1] == 0xBF)))
    {
      dec->pending_len = 0;
      dec->bom_seen = TRUE;
      in_ptr += need;
      in_len -= need;
    }
  }

  if (dec->pending_len == 0)
  {
    data = in_ptr;
    len = in_len;
  }
  else
  {
    gsize total = dec->pending_len + in_len;
    guint8 * merged;

    if (total <= sizeof (stack_buf))
    {
      merged = stack_buf;
    }
    else
    {
      heap_buf = g_try_malloc (total);
      if (heap_buf == NULL)
      {
        _gum_quick_buffer_span_release (ctx, &span);
        return _gum_quick_throw_literal (ctx, "out of memory");
      }
      merged = heap_buf;
    }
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
      _gum_quick_buffer_span_release (ctx, &span);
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
  if (stream)
  {
    if (!JS_IsException (res))
    {
      if (tail > 0)
      {
        memcpy (dec->pending, data + len, tail);
        dec->pending_len = tail;
      }
    }
    else
    {
      /* WHATWG: on fatal decode error, reset stream state including BOM flag. */
      dec->pending_len = 0;
      dec->bom_seen = FALSE;
    }
  }
  g_free (heap_buf);
  _gum_quick_buffer_span_release (ctx, &span);
  return res;
}

/* ── Base64 ──────────────────────────────────────────────────────────────── */

static gboolean
gum_base64_validate_strict (const gchar * text,
                            gsize * out_missing_pad)
{
  gsize chars = 0;
  gsize pad = 0;

  *out_missing_pad = 0;
  for (const guchar * p = (const guchar *) text; *p != '\0'; p++)
  {
    guchar c = *p;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f')
      continue;
    if (c == '=')
    {
      pad++;
      if (pad > 2)
        return FALSE;
      chars++;
      continue;
    }
    if (pad > 0)
      return FALSE;
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '+' || c == '/'))
      return FALSE;
    chars++;
  }

  if (pad > 0)
    return (chars % 4) == 0;
  if ((chars % 4) == 1)
    return FALSE;
  if ((chars % 4) != 0)
    *out_missing_pad = 4 - (chars % 4);
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_base64_encode)
{
  GBytes * bytes;
  gconstpointer data;
  gsize size, enc_len;
  gchar * encoded;
  JSValue res;

  if (!_gum_quick_args_parse (args, "B~", &bytes))
    return JS_EXCEPTION;

  data = g_bytes_get_data (bytes, &size);
  if (size == 0)
    return JS_NewStringLen (ctx, "", 0);

  encoded = g_base64_encode ((const guchar *) data, size);
  enc_len = ((size + 2) / 3) * 4;
  res = JS_NewStringLen (ctx, encoded, enc_len);
  g_free (encoded);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_base64_decode)
{
  const gchar * text;
  gsize missing_pad = 0;
  gsize out_len = 0;
  guchar * decoded;

  if (!_gum_quick_args_parse (args, "s", &text))
    return JS_EXCEPTION;

  if (!gum_base64_validate_strict (text, &missing_pad))
    return _gum_quick_throw_literal (ctx, "invalid Base64 input");

  /* g_base64_decode drops unpadded trailing 2/3-char groups; append '=' padding. */
  if (missing_pad > 0)
  {
    gchar * padded = g_strconcat (text, (missing_pad == 1) ? "=" : "==", NULL);
    decoded = g_base64_decode (padded, &out_len);
    g_free (padded);
  }
  else
  {
    decoded = g_base64_decode (text, &out_len);
  }

  return _gum_quick_array_buffer_new_external (ctx, core, decoded, out_len,
      _gum_quick_array_buffer_free, decoded, TRUE, TRUE);
}
