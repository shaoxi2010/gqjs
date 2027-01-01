/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickvalue.h"
#include "gumquickmacros.h"
#include "gumquickvariant.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#define GUM_MAX_JS_BYTE_ARRAY_LENGTH (100 * 1024 * 1024)
#define GUM_MAX_JS_STRV_LENGTH       (1024 * 1024)
#define GUM_DOUBLE_MAX_SAFE_INT      9007199254740991.0
#define GUM_DOUBLE_TWO_POW_63        9223372036854775808.0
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

static void gum_quick_args_push_cleanup (GumQuickArgs * self,
    const GumQuickArgCleanup * item);
static void gum_quick_args_free_value_later (GumQuickArgs * self, JSValue v);
static void gum_quick_args_free_cstring_later (GumQuickArgs * self,
    const char * s);
static void gum_quick_args_free_bytes_later (GumQuickArgs * self, GBytes * b);
static void gum_quick_args_free_variant_later (GumQuickArgs * self,
    GVariant * v);

void
_gum_quick_value_init (GumQuickValueState * self,
                       JSContext * ctx,
                       JSValue global_obj)
{
  JSValue dv_ctor, sab_ctor;

  self->subclasses = g_hash_table_new (NULL, NULL);
  self->shared_array_buffer_class = 0;
  self->dv_buffer_getter = JS_UNDEFINED;
  self->dv_byte_offset_getter = JS_UNDEFINED;
  self->dv_byte_length_getter = JS_UNDEFINED;

  dv_ctor = JS_GetPropertyStr (ctx, global_obj, "DataView");
  if (JS_IsFunction (ctx, dv_ctor))
  {
    JSValue dv_proto = JS_GetPropertyStr (ctx, dv_ctor, "prototype");
    if (JS_IsObject (dv_proto))
    {
      JSPropertyDescriptor desc;
      JSAtom a_buf = JS_NewAtom (ctx, "buffer");
      JSAtom a_off = JS_NewAtom (ctx, "byteOffset");
      JSAtom a_len = JS_NewAtom (ctx, "byteLength");
      if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_buf) > 0)
      {
        self->dv_buffer_getter = desc.getter;
        JS_FreeValue (ctx, desc.setter);
        JS_FreeValue (ctx, desc.value);
      }
      if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_off) > 0)
      {
        self->dv_byte_offset_getter = desc.getter;
        JS_FreeValue (ctx, desc.setter);
        JS_FreeValue (ctx, desc.value);
      }
      if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_len) > 0)
      {
        self->dv_byte_length_getter = desc.getter;
        JS_FreeValue (ctx, desc.setter);
        JS_FreeValue (ctx, desc.value);
      }
      JS_FreeAtom (ctx, a_buf);
      JS_FreeAtom (ctx, a_off);
      JS_FreeAtom (ctx, a_len);
    }
    else if (JS_IsException (dv_proto))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeValue (ctx, dv_proto);
  }
  else if (JS_IsException (dv_ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }
  JS_FreeValue (ctx, dv_ctor);

  sab_ctor = JS_GetPropertyStr (ctx, global_obj, "SharedArrayBuffer");
  if (JS_IsFunction (ctx, sab_ctor))
  {
    JSValue zero = JS_NewInt32 (ctx, 0);
    JSValue sab = JS_CallConstructor (ctx, sab_ctor, 1, &zero);
    if (!JS_IsException (sab))
      self->shared_array_buffer_class = JS_GetClassID (sab);
    else
      JS_FreeValue (ctx, JS_GetException (ctx));
    JS_FreeValue (ctx, sab);
  }
  else if (JS_IsException (sab_ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }
  JS_FreeValue (ctx, sab_ctor);
}

void
_gum_quick_value_dispose (GumQuickValueState * self,
                          JSContext * ctx)
{
  JS_FreeValue (ctx, self->dv_buffer_getter);
  self->dv_buffer_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->dv_byte_offset_getter);
  self->dv_byte_offset_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->dv_byte_length_getter);
  self->dv_byte_length_getter = JS_UNDEFINED;
}

void
_gum_quick_value_finalize (GumQuickValueState * self)
{
  g_clear_pointer (&self->subclasses, g_hash_table_unref);
}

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

  args->n_inline_cleanups = 0;
  args->overflow_cleanups = NULL;

  args->aux_clear = NULL;
  args->has_aux = FALSE;
}

static void
gum_quick_arg_cleanup_run (JSContext * ctx,
                           const GumQuickArgCleanup * item)
{
  switch (item->kind)
  {
    case GUM_ARG_CLEANUP_JSVALUE:
      JS_FreeValue (ctx, item->u.js_val);
      break;
    case GUM_ARG_CLEANUP_CSTRING:
      JS_FreeCString (ctx, item->u.cstr);
      break;
    case GUM_ARG_CLEANUP_BYTES:
      g_bytes_unref (item->u.bytes);
      break;
    case GUM_ARG_CLEANUP_VARIANT:
      g_variant_unref (item->u.variant);
      break;
    case GUM_ARG_CLEANUP_NONE:
    default:
      break;
  }
}

void
_gum_quick_args_destroy (GumQuickArgs * args)
{
  JSContext * ctx = args->ctx;
  GArray * overflow;

  if (args->has_aux)
  {
    if (args->aux_clear != NULL)
      args->aux_clear (ctx, args->core, args->aux_inline);
    args->aux_clear = NULL;
    args->has_aux = FALSE;
  }

  overflow = g_steal_pointer (&args->overflow_cleanups);
  if (overflow != NULL)
  {
    for (gint i = (gint) overflow->len - 1; i >= 0; i--)
    {
      const GumQuickArgCleanup * item =
          &g_array_index (overflow, GumQuickArgCleanup, (guint) i);
      gum_quick_arg_cleanup_run (ctx, item);
    }
    g_array_free (overflow, TRUE);
  }

  for (gint i = (gint) args->n_inline_cleanups - 1; i >= 0; i--)
    gum_quick_arg_cleanup_run (ctx, &args->inline_cleanups[i]);
  args->n_inline_cleanups = 0;
}

typedef struct
{
  JSValueConst arg;
  GumQuickBytesView * out;
} GumQuickDeferredView;

static gboolean
gum_quick_is_buffer_like (JSValueConst val,
                          GumQuickCore * core)
{
  if (!JS_IsObject (val))
    return FALSE;
  if (JS_IsArrayBuffer (val) || JS_GetTypedArrayType (val) >= 0 ||
      JS_IsDataView (val))
    return TRUE;
  return core != NULL && core->value != NULL &&
      core->value->shared_array_buffer_class != 0 &&
      JS_GetClassID (val) == core->value->shared_array_buffer_class;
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
  GumQuickDeferredView deferred_views[8];
  guint n_deferred_views = 0;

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
      {
        gboolean nullable = (*t == 'v') ||
            ((*t == 's' || *t == 'y' || *t == 'V' || *t == 'O' || *t == 'A' ||
              *t == 'F' || *t == 'G') && t[1] == '?') ||
            (*t == 'B' && (t[1] == '?' || (t[1] == '~' && t[2] == '?')));
        if (arg_index >= self->count || !nullable)
          goto missing_argument;
      }
      else
      {
        /* Preserve caller default for this optional arg and continue parsing later args. */
        switch (*t)
        {
          case 'q':
          case 'Q':
            if (t[1] == '~')
              t++;
            (void) va_arg (ap, void *);
            break;
          case 's':
          case 'y':
          case 'V':
          case 'O':
          case 'A':
          case 'G':
            if (t[1] == '?')
              t++;
            (void) va_arg (ap, void *);
            break;
          case 'B':
            if (t[1] == '~')
              t++;
            if (t[1] == '?')
              t++;
            (void) va_arg (ap, void *);
            break;
          case 'F':
            if (t[1] == '{')
            {
              const gchar * end = strchr (t + 2, '}');
              const gchar * p = t + 2;
              g_assert (end != NULL);
              while (TRUE)
              {
                const gchar * comma = strchr (p, ',');
                (void) va_arg (ap, void *);
                if (comma == NULL || comma >= end)
                  break;
                p = comma + 1;
              }
              t = end;
            }
            else
            {
              if (t[1] == '?')
                t++;
              (void) va_arg (ap, void *);
            }
            break;
          default:
            (void) va_arg (ap, void *);
            break;
        }
        arg_index++;
        continue;
      }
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
          if (!_gum_quick_int64_parse (ctx, arg, &i))
            goto propagate_exception;
        }
        else
        {
          if (!_gum_quick_int64_get (ctx, arg, &i))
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
          if (!_gum_quick_uint64_parse (ctx, arg, &u))
            goto propagate_exception;
        }
        else
        {
          if (!_gum_quick_uint64_get (ctx, arg, &u))
            goto propagate_exception;
        }

        *va_arg (ap, guint64 *) = u;

        break;
      }
      case 'z':
      {
        gssize value;

        if (!_gum_quick_ssize_get (ctx, arg, &value))
          goto propagate_exception;

        *va_arg (ap, gssize *) = value;

        break;
      }
      case 'Z':
      {
        gsize value;

        if (!_gum_quick_size_get (ctx, arg, &value))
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
      case 's':
      {
        const gchar * str;
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (is_nullable && (JS_IsNull (arg) || JS_IsUndefined (arg)))
          str = NULL;
        else if (!_gum_quick_string_get (ctx, arg, &str))
          goto propagate_exception;

        gum_quick_args_free_cstring_later (self, str);

        *va_arg (ap, const char **) = str;

        break;
      }
      case 'y':
      {
        GumQuickBytesView * out_view = va_arg (ap, GumQuickBytesView *);
        gboolean is_nullable = (t[1] == '?');
        if (is_nullable)
          t++;

        if (is_nullable && (JS_IsNull (arg) || JS_IsUndefined (arg)))
        {
          out_view->data = NULL;
          out_view->size = 0;
        }
        else if (!gum_quick_is_buffer_like (arg, core))
        {
          gum_quick_throw_type (ctx,
              "expected an ArrayBuffer or ArrayBufferView");
          goto propagate_exception;
        }
        else
        {
          /* Defer raw pointer extraction until ALL JS-reentrant arguments finish
           * coercing so a later valueOf()/toString() cannot detach/resize @arg
           * and turn out_view->data into a dangling pointer. */
          if (n_deferred_views >= G_N_ELEMENTS (deferred_views))
          {
            gum_quick_throw_range (ctx,
                "too many byte-view arguments (max %u)",
                (guint) G_N_ELEMENTS (deferred_views));
            goto propagate_exception;
          }
          deferred_views[n_deferred_views].arg = arg;
          deferred_views[n_deferred_views].out = out_view;
          n_deferred_views++;
        }

        break;
      }
      case 'V':
      {
        gboolean is_nullable;

        is_nullable = t[1] == '?';
        if (is_nullable)
          t++;

        if (JS_IsNull (arg) || (is_nullable && JS_IsUndefined (arg)))
        {
          if (!is_nullable)
            goto expected_object_or_string;
          arg = JS_NULL;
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

        if (JS_IsNull (arg) || (is_nullable && JS_IsUndefined (arg)))
        {
          if (!is_nullable)
            goto expected_object;
          arg = JS_NULL;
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

        if (JS_IsNull (arg) || (is_nullable && JS_IsUndefined (arg)))
        {
          if (!is_nullable)
            goto expected_array;
          arg = JS_NULL;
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
            else if (is_optional && (JS_IsUndefined (val) || JS_IsNull (val)))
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
          else if (is_nullable && (JS_IsNull (arg) || JS_IsUndefined (arg)))
            func_js = JS_NULL;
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

        if (is_nullable && (JS_IsNull (arg) || JS_IsUndefined (arg)))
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

        if (JS_IsNull (arg) || JS_IsUndefined (arg))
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
          if (!_gum_quick_js_to_variant_for_js (ctx, arg, &variant, &err))
          {
            if (JS_HasException (ctx))
            {
              g_clear_error (&err);
              goto propagate_exception;
            }
            gum_quick_throw_error (ctx, &err);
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

  /* Post-coercion zero-copy extraction for all 'y'/'y?' BytesView arguments. */
  for (guint i = 0; i < n_deferred_views; i++)
  {
    GumQuickBufferSpan span;
    if (!_gum_quick_buffer_span_get (ctx, deferred_views[i].arg, core, &span))
    {
      if (!JS_HasException (ctx))
        gum_quick_throw_type (ctx, "expected an ArrayBuffer or ArrayBufferView");
      goto propagate_exception;
    }
    if (!JS_IsUndefined (span.backing))
      gum_quick_args_free_value_later (self, span.backing);
    deferred_views[i].out->data = (span.size > 0 && span.data != NULL)
        ? span.data
        : (const guint8 *) "";
    deferred_views[i].out->size = span.size;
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

static void
gum_quick_args_push_cleanup (GumQuickArgs * self,
                             const GumQuickArgCleanup * item)
{
  if (self->n_inline_cleanups < GUM_QUICK_ARGS_INLINE_CLEANUPS)
  {
    self->inline_cleanups[self->n_inline_cleanups++] = *item;
    return;
  }

  if (self->overflow_cleanups == NULL)
  {
    self->overflow_cleanups = g_array_sized_new (FALSE, FALSE,
        sizeof (GumQuickArgCleanup), 4);
  }
  g_array_append_val (self->overflow_cleanups, *item);
}

GBytes *
_gum_quick_args_steal_bytes (GumQuickArgs * self,
                             GBytes * bytes)
{
  if (bytes == NULL)
    return NULL;

  for (guint i = 0; i < self->n_inline_cleanups; i++)
  {
    if (self->inline_cleanups[i].kind == GUM_ARG_CLEANUP_BYTES &&
        self->inline_cleanups[i].u.bytes == bytes)
    {
      self->inline_cleanups[i].kind = GUM_ARG_CLEANUP_NONE;
      return bytes;
    }
  }
  if (self->overflow_cleanups != NULL)
  {
    for (guint i = 0; i < self->overflow_cleanups->len; i++)
    {
      GumQuickArgCleanup * item =
          &g_array_index (self->overflow_cleanups, GumQuickArgCleanup, i);
      if (item->kind == GUM_ARG_CLEANUP_BYTES && item->u.bytes == bytes)
      {
        item->kind = GUM_ARG_CLEANUP_NONE;
        return bytes;
      }
    }
  }
  return bytes;
}

GVariant *
_gum_quick_args_steal_variant (GumQuickArgs * self,
                               GVariant * variant)
{
  if (variant == NULL)
    return NULL;

  for (guint i = 0; i < self->n_inline_cleanups; i++)
  {
    if (self->inline_cleanups[i].kind == GUM_ARG_CLEANUP_VARIANT &&
        self->inline_cleanups[i].u.variant == variant)
    {
      self->inline_cleanups[i].kind = GUM_ARG_CLEANUP_NONE;
      return variant;
    }
  }
  if (self->overflow_cleanups != NULL)
  {
    for (guint i = 0; i < self->overflow_cleanups->len; i++)
    {
      GumQuickArgCleanup * item =
          &g_array_index (self->overflow_cleanups, GumQuickArgCleanup, i);
      if (item->kind == GUM_ARG_CLEANUP_VARIANT && item->u.variant == variant)
      {
        item->kind = GUM_ARG_CLEANUP_NONE;
        return variant;
      }
    }
  }
  return variant;
}

static void
gum_quick_args_free_value_later (GumQuickArgs * self,
                                 JSValue v)
{
  GumQuickArgCleanup item;

  if (!JS_VALUE_HAS_REF_COUNT (v))
    return;

  item.kind = GUM_ARG_CLEANUP_JSVALUE;
  item.u.js_val = v;
  gum_quick_args_push_cleanup (self, &item);
}

static void
gum_quick_args_free_cstring_later (GumQuickArgs * self,
                                   const char * s)
{
  GumQuickArgCleanup item;

  if (s == NULL)
    return;

  item.kind = GUM_ARG_CLEANUP_CSTRING;
  item.u.cstr = s;
  gum_quick_args_push_cleanup (self, &item);
}

static void
gum_quick_args_free_bytes_later (GumQuickArgs * self,
                                 GBytes * b)
{
  GumQuickArgCleanup item;

  if (b == NULL)
    return;

  item.kind = GUM_ARG_CLEANUP_BYTES;
  item.u.bytes = b;
  gum_quick_args_push_cleanup (self, &item);
}

static void
gum_quick_args_free_variant_later (GumQuickArgs * self,
                                   GVariant * v)
{
  GumQuickArgCleanup item;

  if (v == NULL)
    return;

  item.kind = GUM_ARG_CLEANUP_VARIANT;
  item.u.variant = v;
  gum_quick_args_push_cleanup (self, &item);
}

gboolean
_gum_quick_string_get (JSContext * ctx,
                       JSValueConst val,
                       const char ** str)
{
  size_t len = 0;
  const char * s;

  if (!JS_IsString (val))
    goto expected_string;

  s = JS_ToCStringLen (ctx, &len, val);
  if (s == NULL)
    return FALSE;

  if (memchr (s, '\0', len) != NULL)
  {
    JS_FreeCString (ctx, s);
    _gum_quick_throw_literal (ctx, "string must not contain embedded NUL bytes");
    return FALSE;
  }

  *str = s;
  return TRUE;

expected_string:
  {
    _gum_quick_throw_literal (ctx, "expected a string");
    return FALSE;
  }
}

static gboolean
gum_quick_is_any_array_buffer (JSValueConst val,
                               GumQuickCore * core)
{
  if (JS_IsArrayBuffer (val))
    return TRUE;
  return core != NULL && core->value != NULL &&
      core->value->shared_array_buffer_class != 0 &&
      JS_GetClassID (val) == core->value->shared_array_buffer_class;
}

static gboolean
gum_quick_extract_view_via_getters (JSContext * ctx,
                                    JSValueConst val,
                                    GumQuickCore * core,
                                    JSValueConst buf_getter,
                                    JSValueConst off_getter,
                                    JSValueConst len_getter,
                                    const gchar * err_msg,
                                    GumQuickBufferSpan * span)
{
  JSValue buf = JS_UNDEFINED, off_val = JS_UNDEFINED, len_val = JS_UNDEFINED;
  gboolean ok = FALSE;

  buf = JS_Call (ctx, buf_getter, val, 0, NULL);
  if (!JS_IsException (buf))
    off_val = JS_Call (ctx, off_getter, val, 0, NULL);
  if (!JS_IsException (buf) && !JS_IsException (off_val))
    len_val = JS_Call (ctx, len_getter, val, 0, NULL);

  if (!JS_IsException (buf) && !JS_IsException (off_val) &&
      !JS_IsException (len_val) && gum_quick_is_any_array_buffer (buf, core))
  {
    double off_d = 0.0, blen_d = 0.0;
    if (JS_ToFloat64 (ctx, &off_d, off_val) == 0 &&
        JS_ToFloat64 (ctx, &blen_d, len_val) == 0 &&
        isfinite (off_d) && isfinite (blen_d) &&
        trunc (off_d) == off_d && trunc (blen_d) == blen_d &&
        off_d >= 0.0 && blen_d >= 0.0)
    {
      size_t size = 0;
      uint8_t * raw = JS_GetArrayBuffer (ctx, &size, buf);
      if ((raw != NULL || !JS_HasException (ctx)) &&
          off_d <= (double) size &&
          blen_d <= (double) (size - (size_t) off_d))
      {
        size_t off = (size_t) off_d;
        size_t blen = (size_t) blen_d;
        span->data = (raw != NULL && blen > 0) ? (raw + off) : NULL;
        span->size = blen;
        span->backing = buf;
        buf = JS_UNDEFINED;
        ok = TRUE;
      }
    }
  }

  if (!ok && !JS_HasException (ctx))
    JS_ThrowTypeError (ctx, "%s", err_msg);
  JS_FreeValue (ctx, len_val);
  JS_FreeValue (ctx, off_val);
  JS_FreeValue (ctx, buf);
  return ok;
}

gboolean
_gum_quick_buffer_span_get (JSContext * ctx,
                            JSValueConst val,
                            GumQuickCore * core,
                            GumQuickBufferSpan * span)
{
  size_t size = 0;

  span->data = NULL;
  span->size = 0;
  span->backing = JS_UNDEFINED;

  if (!JS_IsObject (val))
    return FALSE;

  if (core == NULL)
    core = JS_GetContextOpaque (ctx);

  if (gum_quick_is_any_array_buffer (val, core))
  {
    uint8_t * data = JS_GetArrayBuffer (ctx, &size, val);
    if (data == NULL && JS_HasException (ctx))
      return FALSE;
    span->data = data;
    span->size = size;
    return TRUE;
  }

  if (JS_GetTypedArrayType (val) >= 0)
  {
    size_t byte_offset = 0, byte_length = 0;
    JSValue buf = JS_GetTypedArrayBuffer (ctx, val, &byte_offset,
        &byte_length, NULL);
    uint8_t * raw;

    if (JS_IsException (buf))
      return FALSE;

    raw = JS_GetArrayBuffer (ctx, &size, buf);
    if (raw == NULL && JS_HasException (ctx))
    {
      JS_FreeValue (ctx, buf);
      return FALSE;
    }

    if (byte_offset > size || byte_length > size - byte_offset)
    {
      JS_FreeValue (ctx, buf);
      JS_ThrowTypeError (ctx, "detached or out-of-bounds TypedArray");
      return FALSE;
    }

    span->data = (raw != NULL && byte_length > 0) ? (raw + byte_offset) : NULL;
    span->size = byte_length;
    span->backing = buf;
    return TRUE;
  }

  if (JS_IsDataView (val))
  {
    if (core != NULL && core->value != NULL &&
        JS_IsFunction (ctx, core->value->dv_buffer_getter) &&
        JS_IsFunction (ctx, core->value->dv_byte_offset_getter) &&
        JS_IsFunction (ctx, core->value->dv_byte_length_getter))
    {
      return gum_quick_extract_view_via_getters (ctx, val, core,
          core->value->dv_buffer_getter, core->value->dv_byte_offset_getter,
          core->value->dv_byte_length_getter,
          "detached or out-of-bounds DataView", span);
    }

    JS_ThrowTypeError (ctx, "detached or out-of-bounds DataView");
    return FALSE;
  }

  return FALSE;
}

void
_gum_quick_buffer_span_release (JSContext * ctx,
                                GumQuickBufferSpan * span)
{
  if (!JS_IsUndefined (span->backing))
  {
    JS_FreeValue (ctx, span->backing);
    span->backing = JS_UNDEFINED;
  }
  span->data = NULL;
  span->size = 0;
}

gboolean
_gum_quick_bytes_get (JSContext * ctx,
                      JSValueConst val,
                      GumQuickCore * core,
                      GBytes ** bytes)
{
  GumQuickBufferSpan span;
  JSValue element = JS_NULL;
  guint8 * tmp_array = NULL;

  if (_gum_quick_buffer_span_get (ctx, val, core, &span))
  {
    *bytes = (span.data != NULL && span.size > 0)
        ? g_bytes_new (span.data, span.size)
        : g_bytes_new (NULL, 0);
    _gum_quick_buffer_span_release (ctx, &span);
    return TRUE;
  }
  if (JS_HasException (ctx))
    return FALSE;

  if (JS_IsArray (val))
  {
    int64_t len64 = 0;
    guint n, i;

    if (JS_GetLength (ctx, val, &len64) < 0)
      return FALSE;

    if (len64 > GUM_MAX_JS_BYTE_ARRAY_LENGTH)
      goto array_too_large;

    n = (guint) len64;

    tmp_array = g_try_malloc (MAX (n, 1));
    if (tmp_array == NULL)
    {
      _gum_quick_throw_literal (ctx, "out of memory");
      return FALSE;
    }

    for (i = 0; i != n; i++)
    {
      guint u = 0;

      element = JS_GetPropertyUint32 (ctx, val, i);
      if (JS_IsException (element))
        goto propagate_exception;

      if (!_gum_quick_uint_get (ctx, element, &u) || u > 255)
      {
        if (!JS_HasException (ctx))
          _gum_quick_throw_literal (ctx, "byte array element must be an integer in [0, 255]");
        goto propagate_exception;
      }

      tmp_array[i] = (guint8) u;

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

static gboolean
gum_quick_extract_i64_range (JSContext * ctx,
                             JSValueConst val,
                             gint64 min_val,
                             gint64 max_val,
                             const gchar * err_msg,
                             gint64 * out)
{
  if (JS_IsNumber (val))
  {
    double v = 0.0;
    double dmin = MAX ((double) min_val, -GUM_DOUBLE_MAX_SAFE_INT);
    double dmax = MIN ((double) max_val, GUM_DOUBLE_MAX_SAFE_INT);

    if (JS_ToFloat64 (ctx, &v, val) != 0)
      return FALSE;

    if (isfinite (v) && trunc (v) == v && v >= dmin && v <= dmax)
    {
      *out = (gint64) v;
      return TRUE;
    }
  }
  else if (JS_IsBigInt (val))
  {
    gint64 v = 0;

    if (bigint_parse_i64 (ctx, val, &v) && v >= min_val && v <= max_val)
    {
      *out = v;
      return TRUE;
    }
  }

  if (!JS_HasException (ctx))
    _gum_quick_throw_literal (ctx, err_msg);
  return FALSE;
}

static gboolean
gum_quick_extract_u64_range (JSContext * ctx,
                             JSValueConst val,
                             guint64 max_val,
                             const gchar * err_msg,
                             guint64 * out)
{
  if (JS_IsNumber (val))
  {
    double v = 0.0;
    double dmax = MIN ((double) max_val, GUM_DOUBLE_MAX_SAFE_INT);

    if (JS_ToFloat64 (ctx, &v, val) != 0)
      return FALSE;

    if (isfinite (v) && trunc (v) == v && v >= 0.0 && v <= dmax)
    {
      *out = (guint64) v;
      return TRUE;
    }
  }
  else if (JS_IsBigInt (val))
  {
    guint64 v = 0;

    if (bigint_parse_u64 (ctx, val, &v) && v <= max_val)
    {
      *out = v;
      return TRUE;
    }
  }

  if (!JS_HasException (ctx))
    _gum_quick_throw_literal (ctx, err_msg);
  return FALSE;
}

gboolean
_gum_quick_int_get (JSContext * ctx,
                    JSValueConst val,
                    gint * i)
{
  gint64 v = 0;
  if (!gum_quick_extract_i64_range (ctx, val, G_MININT, G_MAXINT,
      "expected an integer", &v))
    return FALSE;
  *i = (gint) v;
  return TRUE;
}

gboolean
_gum_quick_uint_get (JSContext * ctx,
                     JSValueConst val,
                     guint * u)
{
  guint64 v = 0;
  if (!gum_quick_extract_u64_range (ctx, val, G_MAXUINT,
      "expected an unsigned integer", &v))
    return FALSE;
  *u = (guint) v;
  return TRUE;
}

gboolean
_gum_quick_int64_get (JSContext * ctx,
                      JSValueConst val,
                      gint64 * i)
{
  return gum_quick_extract_i64_range (ctx, val, G_MININT64, G_MAXINT64,
      JS_IsBigInt (val) ? "int64 BigInt out of range"
                             : "expected a safe integer or BigInt", i);
}

gboolean
_gum_quick_int64_parse (JSContext * ctx,
                        JSValueConst val,
                        gint64 * i)
{
  if (JS_IsString (val))
  {
    size_t len = 0;
    const gchar * s, * end = NULL;
    gint64 parsed = 0;
    gboolean valid = FALSE;

    s = JS_ToCStringLen (ctx, &len, val);
    if (s == NULL)
      return FALSE;

    if (len > 0 && memchr (s, '\0', len) == NULL && !g_ascii_isspace (s[0]))
    {
      errno = 0;
      if (g_str_has_prefix (s, "0x") || g_str_has_prefix (s, "0X"))
      {
        const gchar * hex = s + 2;
        if (g_ascii_isxdigit (hex[0]))
        {
          parsed = g_ascii_strtoll (hex, (gchar **) &end, 16);
          valid = errno != ERANGE && end != hex && *end == '\0';
        }
      }
      else
      {
        parsed = g_ascii_strtoll (s, (gchar **) &end, 10);
        valid = errno != ERANGE && end != s && *end == '\0';
      }
    }

    JS_FreeCString (ctx, s);

    if (valid)
      *i = parsed;
    else
      _gum_quick_throw_literal (ctx, "expected an integer");

    return valid;
  }

  return _gum_quick_int64_get (ctx, val, i);
}

gboolean
_gum_quick_uint64_get (JSContext * ctx,
                       JSValueConst val,
                       guint64 * u)
{
  return gum_quick_extract_u64_range (ctx, val, G_MAXUINT64,
      "expected an unsigned integer", u);
}

gboolean
_gum_quick_uint64_parse (JSContext * ctx,
                         JSValueConst val,
                         guint64 * u)
{
  if (JS_IsString (val))
  {
    size_t len = 0;
    const gchar * s, * end = NULL;
    guint64 parsed = 0;
    gboolean valid = FALSE;

    s = JS_ToCStringLen (ctx, &len, val);
    if (s == NULL)
      return FALSE;

    if (len > 0 && memchr (s, '\0', len) == NULL &&
        !g_ascii_isspace (s[0]) && s[0] != '-')
    {
      errno = 0;
      if (g_str_has_prefix (s, "0x") || g_str_has_prefix (s, "0X"))
      {
        const gchar * hex = s + 2;
        if (g_ascii_isxdigit (hex[0]))
        {
          parsed = g_ascii_strtoull (hex, (gchar **) &end, 16);
          valid = errno != ERANGE && end != hex && *end == '\0';
        }
      }
      else
      {
        parsed = g_ascii_strtoull (s, (gchar **) &end, 10);
        valid = errno != ERANGE && end != s && *end == '\0';
      }
    }

    JS_FreeCString (ctx, s);

    if (valid)
      *u = parsed;
    else
      _gum_quick_throw_literal (ctx, "expected an unsigned integer");

    return valid;
  }

  return _gum_quick_uint64_get (ctx, val, u);
}

gboolean
_gum_quick_size_get (JSContext * ctx,
                     JSValueConst val,
                     gsize * size)
{
  guint64 v = 0;
  if (!gum_quick_extract_u64_range (ctx, val, (guint64) G_MAXSIZE,
      "expected an unsigned integer", &v))
    return FALSE;
  *size = (gsize) v;
  return TRUE;
}

gboolean
_gum_quick_ssize_get (JSContext * ctx,
                      JSValueConst val,
                      gssize * size)
{
  gint64 v = 0;
  if (!gum_quick_extract_i64_range (ctx, val, (gint64) G_MINSSIZE,
      (gint64) G_MAXSSIZE, "expected an integer", &v))
    return FALSE;
  *size = (gssize) v;
  return TRUE;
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
  else if (JS_IsBigInt (val))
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

gboolean
_gum_quick_js_array_to_strv (JSContext * ctx,
                             JSValueConst array,
                             GumQuickCore * core,
                             gboolean allow_empty,
                             const gchar * empty_error,
                             gchar *** out_strv,
                             guint * out_len)
{
  int64_t len64 = 0;
  guint len, i;
  gchar ** strv;

  (void) core;

  if (JS_GetLength (ctx, array, &len64) < 0)
    return FALSE;

  if (!allow_empty && len64 == 0)
  {
    _gum_quick_throw_literal (ctx,
        empty_error != NULL ? empty_error : "expected non-empty array");
    return FALSE;
  }

  if (len64 > GUM_MAX_JS_STRV_LENGTH)
  {
    _gum_quick_throw_literal (ctx, "array too large");
    return FALSE;
  }

  len = (guint) len64;

  strv = g_new0 (gchar *, (gsize) len + 1);
  for (i = 0; i < len; i++)
  {
    JSValue item = JS_GetPropertyUint32 (ctx, array, i);
    size_t slen = 0;
    const char * s;

    if (JS_IsException (item))
    {
      g_strfreev (strv);
      return FALSE;
    }

    s = JS_ToCStringLen (ctx, &slen, item);
    JS_FreeValue (ctx, item);
    if (s == NULL)
    {
      g_strfreev (strv);
      return FALSE;
    }
    if (memchr (s, '\0', slen) != NULL)
    {
      JS_FreeCString (ctx, s);
      g_strfreev (strv);
      _gum_quick_throw_literal (ctx,
          "string element must not contain embedded NUL bytes");
      return FALSE;
    }

    strv[i] = g_strndup (s, slen);
    JS_FreeCString (ctx, s);
  }

  *out_strv = strv;
  if (out_len != NULL)
    *out_len = len;
  return TRUE;
}

JSValue
_gum_quick_create_instance (JSContext * ctx,
                            JSValueConst new_target,
                            JSClassID class_id,
                            GumQuickCore * core)
{
  JSValue proto, obj;

  (void) core;
  proto = JS_GetPropertyStr (ctx, new_target, "prototype");
  if (JS_IsException (proto))
    return JS_EXCEPTION;

  if (!JS_IsObject (proto))
  {
    JS_FreeValue (ctx, proto);
    return JS_NewObjectClass (ctx, class_id);
  }

  obj = JS_NewObjectProtoClass (ctx, proto, class_id);
  JS_FreeValue (ctx, proto);
  return obj;
}

static inline JSValue
gum_quick_throw_value (JSContext * ctx,
                       JSValue err)
{
  return JS_IsException (err) ? JS_EXCEPTION : JS_Throw (ctx, err);
}

static JSValue
gum_quick_error_new_with_ctor (JSContext * ctx,
                               JSValueConst ctor,
                               const gchar * message)
{
  JSValue msg, err;
  gboolean had_exc;
  JSValue saved_exc = JS_UNDEFINED;

  had_exc = JS_HasException (ctx);
  if (had_exc)
    saved_exc = JS_GetException (ctx);

  if (!JS_IsFunction (ctx, ctor))
  {
    err = JS_NewPlainError (ctx, "%s", message != NULL ? message : "error");
    if (had_exc)
    {
      if (JS_IsException (err))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_Throw (ctx, saved_exc);
    }
    return err;
  }

  /* Avoid JS_MakeError's 256-byte vsnprintf stack buffer (which truncates
   * long messages or splits UTF-8 sequences) and ignore user globalThis.Error overrides. */
  msg = JS_NewString (ctx, message != NULL ? message : "");
  if (JS_IsException (msg))
  {
    if (had_exc)
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
      JS_Throw (ctx, saved_exc);
    }
    return JS_EXCEPTION;
  }

  err = JS_CallConstructor (ctx, ctor, 1, &msg);
  JS_FreeValue (ctx, msg);

  if (had_exc)
  {
    if (JS_IsException (err))
      JS_FreeValue (ctx, JS_GetException (ctx));
    JS_Throw (ctx, saved_exc);
  }

  return err;
}

JSValue
_gum_quick_error_new (JSContext * ctx,
                      const gchar * message)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  JSValueConst ctor = (core != NULL) ? core->error_ctor : JS_UNDEFINED;
  return gum_quick_error_new_with_ctor (ctx, ctor, message);
}

static const gchar *
gum_quick_errno_to_code (int errnum)
{
  switch (errnum)
  {
    case ENOENT:       return "ENOENT";
    case EACCES:       return "EACCES";
    case EEXIST:       return "EEXIST";
    case EISDIR:       return "EISDIR";
    case ENOTDIR:      return "ENOTDIR";
#ifdef ENOTEMPTY
    case ENOTEMPTY:    return "ENOTEMPTY";
#endif
    case EXDEV:        return "EXDEV";
    case EBUSY:        return "EBUSY";
    case EPERM:        return "EPERM";
    case EROFS:        return "EROFS";
    case ENOSPC:       return "ENOSPC";
    case EINVAL:       return "EINVAL";
    case ENOMEM:       return "ENOMEM";
    case EMFILE:       return "EMFILE";
    case ENFILE:       return "ENFILE";
    case EBADF:        return "EBADF";
    case EPIPE:        return "EPIPE";
    case EAGAIN:       return "EAGAIN";
#if defined (EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
    case EWOULDBLOCK:  return "EAGAIN";
#endif
    case EINTR:        return "EINTR";
    case EIO:          return "EIO";
    case ELOOP:        return "ELOOP";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    case ENOSYS:       return "ENOSYS";
    case ENXIO:        return "ENXIO";
    case ENODEV:       return "ENODEV";
#ifdef ETXTBSY
    case ETXTBSY:      return "ETXTBSY";
#endif
    case EFAULT:       return "EFAULT";
#ifdef ETIMEDOUT
    case ETIMEDOUT:    return "ETIMEDOUT";
#endif
#ifdef ECANCELED
    case ECANCELED:    return "ECANCELED";
#endif
#ifdef ECONNREFUSED
    case ECONNREFUSED: return "ECONNREFUSED";
#endif
#ifdef EADDRINUSE
    case EADDRINUSE:   return "EADDRINUSE";
#endif
#ifdef ECONNRESET
    case ECONNRESET:   return "ECONNRESET";
#endif
#ifdef EHOSTUNREACH
    case EHOSTUNREACH: return "EHOSTUNREACH";
#endif
#ifdef ENETUNREACH
    case ENETUNREACH:  return "ENETUNREACH";
#endif
    default:           return NULL;
  }
}

static const gchar *
gum_quick_gerror_to_code (const GError * e)
{
  if (e->domain == G_FILE_ERROR)
  {
    switch ((GFileError) e->code)
    {
      case G_FILE_ERROR_EXIST:       return "EEXIST";
      case G_FILE_ERROR_ISDIR:       return "EISDIR";
      case G_FILE_ERROR_ACCES:       return "EACCES";
      case G_FILE_ERROR_NAMETOOLONG: return "ENAMETOOLONG";
      case G_FILE_ERROR_NOENT:       return "ENOENT";
      case G_FILE_ERROR_NOTDIR:      return "ENOTDIR";
      case G_FILE_ERROR_NXIO:        return "ENXIO";
      case G_FILE_ERROR_NODEV:       return "ENODEV";
      case G_FILE_ERROR_ROFS:        return "EROFS";
      case G_FILE_ERROR_TXTBSY:      return "ETXTBSY";
      case G_FILE_ERROR_FAULT:       return "EFAULT";
      case G_FILE_ERROR_LOOP:        return "ELOOP";
      case G_FILE_ERROR_NOSPC:       return "ENOSPC";
      case G_FILE_ERROR_NOMEM:       return "ENOMEM";
      case G_FILE_ERROR_MFILE:       return "EMFILE";
      case G_FILE_ERROR_NFILE:       return "ENFILE";
      case G_FILE_ERROR_BADF:        return "EBADF";
      case G_FILE_ERROR_INVAL:       return "EINVAL";
      case G_FILE_ERROR_PIPE:        return "EPIPE";
      case G_FILE_ERROR_AGAIN:       return "EAGAIN";
      case G_FILE_ERROR_INTR:        return "EINTR";
      case G_FILE_ERROR_IO:          return "EIO";
      case G_FILE_ERROR_PERM:        return "EPERM";
      case G_FILE_ERROR_NOSYS:       return "ENOSYS";
      default:                       return NULL;
    }
  }

  if (e->domain == G_IO_ERROR)
  {
    switch ((GIOErrorEnum) e->code)
    {
      case G_IO_ERROR_NOT_FOUND:            return "ENOENT";
      case G_IO_ERROR_EXISTS:               return "EEXIST";
      case G_IO_ERROR_IS_DIRECTORY:         return "EISDIR";
      case G_IO_ERROR_NOT_DIRECTORY:        return "ENOTDIR";
      case G_IO_ERROR_NOT_EMPTY:            return "ENOTEMPTY";
      case G_IO_ERROR_NOT_REGULAR_FILE:     return "EINVAL";
      case G_IO_ERROR_NOT_SYMBOLIC_LINK:    return "EINVAL";
      case G_IO_ERROR_FILENAME_TOO_LONG:    return "ENAMETOOLONG";
      case G_IO_ERROR_INVALID_ARGUMENT:     return "EINVAL";
      case G_IO_ERROR_INVALID_FILENAME:     return "EINVAL";
      case G_IO_ERROR_INVALID_DATA:         return "EINVAL";
      case G_IO_ERROR_TOO_MANY_LINKS:       return "ELOOP";
      case G_IO_ERROR_NO_SPACE:             return "ENOSPC";
      case G_IO_ERROR_PERMISSION_DENIED:    return "EACCES";
      case G_IO_ERROR_NOT_SUPPORTED:        return "ENOTSUP";
      case G_IO_ERROR_CANCELLED:            return "ECANCELED";
      case G_IO_ERROR_TIMED_OUT:            return "ETIMEDOUT";
      case G_IO_ERROR_WOULD_BLOCK:          return "EAGAIN";
      case G_IO_ERROR_BUSY:                 return "EBUSY";
      case G_IO_ERROR_READ_ONLY:            return "EROFS";
      case G_IO_ERROR_TOO_MANY_OPEN_FILES:  return "EMFILE";
      case G_IO_ERROR_CONNECTION_REFUSED:   return "ECONNREFUSED";
      case G_IO_ERROR_BROKEN_PIPE:          return "EPIPE";
      case G_IO_ERROR_ADDRESS_IN_USE:       return "EADDRINUSE";
      case G_IO_ERROR_HOST_UNREACHABLE:     return "EHOSTUNREACH";
      case G_IO_ERROR_NETWORK_UNREACHABLE:  return "ENETUNREACH";
      case G_IO_ERROR_HOST_NOT_FOUND:       return "ENOTFOUND";
      case G_IO_ERROR_WOULD_MERGE:          return "EEXIST";
      case G_IO_ERROR_WOULD_RECURSE:        return "EXDEV";
      case G_IO_ERROR_CLOSED:               return "EBADF";
      default:                              return NULL;
    }
  }

  if (e->domain == G_KEY_FILE_ERROR)
  {
    switch ((GKeyFileError) e->code)
    {
      case G_KEY_FILE_ERROR_UNKNOWN_ENCODING: return "UNKNOWN_ENCODING";
      case G_KEY_FILE_ERROR_PARSE:            return "PARSE";
      case G_KEY_FILE_ERROR_NOT_FOUND:        return "ENOENT";
      case G_KEY_FILE_ERROR_KEY_NOT_FOUND:    return "KEY_NOT_FOUND";
      case G_KEY_FILE_ERROR_GROUP_NOT_FOUND:  return "GROUP_NOT_FOUND";
      case G_KEY_FILE_ERROR_INVALID_VALUE:    return "INVALID_VALUE";
      default:                                return NULL;
    }
  }

  if (e->domain == G_MARKUP_ERROR)
  {
    switch ((GMarkupError) e->code)
    {
      case G_MARKUP_ERROR_BAD_UTF8:          return "BAD_UTF8";
      case G_MARKUP_ERROR_EMPTY:             return "EMPTY";
      case G_MARKUP_ERROR_PARSE:             return "PARSE";
      case G_MARKUP_ERROR_UNKNOWN_ELEMENT:   return "UNKNOWN_ELEMENT";
      case G_MARKUP_ERROR_UNKNOWN_ATTRIBUTE: return "UNKNOWN_ATTRIBUTE";
      case G_MARKUP_ERROR_INVALID_CONTENT:   return "INVALID_CONTENT";
      case G_MARKUP_ERROR_MISSING_ATTRIBUTE: return "MISSING_ATTRIBUTE";
      default:                               return NULL;
    }
  }

  if (e->domain == G_VARIANT_PARSE_ERROR)
    return "PARSE";

  if (e->domain == G_RESOLVER_ERROR)
  {
    switch ((GResolverError) e->code)
    {
      case G_RESOLVER_ERROR_NOT_FOUND:         return "ENOTFOUND";
      case G_RESOLVER_ERROR_TEMPORARY_FAILURE: return "EAI_AGAIN";
      case G_RESOLVER_ERROR_INTERNAL:          return "EAI_FAIL";
      default:                                 return NULL;
    }
  }

  if (e->domain == G_TLS_ERROR)
  {
    switch ((GTlsError) e->code)
    {
      case G_TLS_ERROR_UNAVAILABLE:          return "TLS_UNAVAILABLE";
      case G_TLS_ERROR_MISC:                 return "TLS_MISC";
      case G_TLS_ERROR_BAD_CERTIFICATE:      return "TLS_BAD_CERTIFICATE";
      case G_TLS_ERROR_NOT_TLS:              return "TLS_NOT_TLS";
      case G_TLS_ERROR_HANDSHAKE:            return "TLS_HANDSHAKE";
      case G_TLS_ERROR_CERTIFICATE_REQUIRED: return "TLS_CERTIFICATE_REQUIRED";
      case G_TLS_ERROR_EOF:                  return "TLS_EOF";
      default:                               return NULL;
    }
  }

  if (e->domain == G_DBUS_ERROR)
  {
    switch ((GDBusError) e->code)
    {
      case G_DBUS_ERROR_TIMEOUT:
      case G_DBUS_ERROR_TIMED_OUT:        return "ETIMEDOUT";
      case G_DBUS_ERROR_DISCONNECTED:     return "ECONNRESET";
      case G_DBUS_ERROR_ACCESS_DENIED:
      case G_DBUS_ERROR_AUTH_FAILED:      return "EACCES";
      case G_DBUS_ERROR_SERVICE_UNKNOWN:
      case G_DBUS_ERROR_NAME_HAS_NO_OWNER:return "ENOENT";
      case G_DBUS_ERROR_INVALID_ARGS:     return "EINVAL";
      case G_DBUS_ERROR_NOT_SUPPORTED:    return "ENOTSUP";
      case G_DBUS_ERROR_ADDRESS_IN_USE:   return "EADDRINUSE";
      case G_DBUS_ERROR_NO_MEMORY:        return "ENOMEM";
      default:                            return NULL;
    }
  }

  if (e->domain == GUM_ERROR)
  {
    switch ((GumError) e->code)
    {
      case GUM_ERROR_NOT_FOUND:         return "ENOENT";
      case GUM_ERROR_EXISTS:            return "EEXIST";
      case GUM_ERROR_PERMISSION_DENIED: return "EACCES";
      case GUM_ERROR_INVALID_ARGUMENT:
      case GUM_ERROR_INVALID_DATA:      return "EINVAL";
      case GUM_ERROR_NOT_SUPPORTED:     return "ENOTSUP";
      default:                          return NULL;
    }
  }

  return NULL;
}

static void
gum_quick_error_define_str_prop (JSContext * ctx,
                                 JSValue err_obj,
                                 const gchar * key,
                                 const gchar * val)
{
  JSValue s;

  if (val == NULL || !JS_IsObject (err_obj))
    return;

  s = JS_NewString (ctx, val);
  if (JS_IsException (s))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return;
  }
  if (JS_DefinePropertyValueStr (ctx, err_obj, key, s, JS_PROP_C_W_E) < 0 &&
      JS_HasException (ctx))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }
}

JSValue
_gum_quick_error_new_take_error (JSContext * ctx,
                                 GError ** error)
{
  JSValue result;
  GError * e;

  e = g_steal_pointer (error);
  if (e != NULL)
  {
    gchar * remote_dbus_name = NULL;
    const gchar * domain_name = g_quark_to_string (e->domain);
    const gchar * code_name = gum_quick_gerror_to_code (e);
    const gchar * raw;
    gsize raw_len;
    gchar * owned_valid = NULL;
    const gchar * m;
    GString * message;
    gboolean probably_starts_with_acronym;

    if (g_dbus_error_is_remote_error (e))
    {
      remote_dbus_name = g_dbus_error_get_remote_error (e);
      g_dbus_error_strip_remote_error (e);
    }

    raw = (e->message != NULL) ? e->message : "";
    raw_len = strlen (raw);
    m = raw;

    if (!_gum_quick_utf8_validate ((const guint8 *) raw, raw_len,
        GUM_UTF8_VALIDATE_NO_NUL, NULL))
    {
      owned_valid = g_utf8_make_valid (raw, (gssize) raw_len);
      m = owned_valid;
    }

    message = g_string_sized_new (strlen (m));

    if (m[0] == '\0' || remote_dbus_name != NULL)
    {
      g_string_append (message, m);
    }
    else
    {
      if (g_unichar_isupper (g_utf8_get_char (m)) && g_utf8_strlen (m, -1) >= 2)
      {
        gunichar c2 = g_utf8_get_char (g_utf8_offset_to_pointer (m, 1));
        probably_starts_with_acronym = g_unichar_isupper (c2) ||
            c2 == '-' || c2 == '/' || c2 == '_';
      }
      else
      {
        probably_starts_with_acronym = FALSE;
      }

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

    result = _gum_quick_error_new (ctx, message->str);
    if (!JS_IsException (result))
    {
      gum_quick_error_define_str_prop (ctx, result, "code", code_name);
      gum_quick_error_define_str_prop (ctx, result, "domain", domain_name);
      gum_quick_error_define_str_prop (ctx, result, "dbusName",
          remote_dbus_name);
    }

    g_free (remote_dbus_name);
    g_string_free (message, TRUE);
    g_free (owned_valid);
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
    JSClassID cur = concrete_class;
    while (cur != klass)
    {
      if (core->value == NULL || core->value->subclasses == NULL)
        return FALSE;
      cur = GPOINTER_TO_SIZE (g_hash_table_lookup (
          core->value->subclasses, GSIZE_TO_POINTER (cur)));
      if (cur == 0)
        return FALSE;
    }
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

  if (core->value->subclasses == NULL)
    core->value->subclasses = g_hash_table_new (NULL, NULL);
  g_hash_table_insert (core->value->subclasses, GSIZE_TO_POINTER (id),
      GSIZE_TO_POINTER (parent_class));

  *klass = id;
  *prototype = proto;
}

JSValue
gum_quick_throw (JSContext * ctx,
                 const gchar * format,
                 ...)
{
  JSValue result;
  va_list args;
  gchar * message;

  g_return_val_if_fail (ctx != NULL && format != NULL, JS_EXCEPTION);

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  result = _gum_quick_throw_literal (ctx, message);
  g_free (message);
  va_end (args);

  return result;
}

JSValue
gum_quick_throw_type (JSContext * ctx,
                      const gchar * format,
                      ...)
{
  GumQuickCore * core;
  JSValueConst ctor;
  va_list args;
  gchar * message;
  JSValue err;

  g_return_val_if_fail (ctx != NULL && format != NULL, JS_EXCEPTION);

  core = JS_GetContextOpaque (ctx);
  ctor = (core != NULL) ? core->type_error_ctor : JS_UNDEFINED;

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  va_end (args);

  err = gum_quick_error_new_with_ctor (ctx, ctor, message);
  g_free (message);
  return gum_quick_throw_value (ctx, err);
}

JSValue
gum_quick_throw_range (JSContext * ctx,
                       const gchar * format,
                       ...)
{
  GumQuickCore * core;
  JSValueConst ctor;
  va_list args;
  gchar * message;
  JSValue err;

  g_return_val_if_fail (ctx != NULL && format != NULL, JS_EXCEPTION);

  core = JS_GetContextOpaque (ctx);
  ctor = (core != NULL) ? core->range_error_ctor : JS_UNDEFINED;

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  va_end (args);

  err = gum_quick_error_new_with_ctor (ctx, ctor, message);
  g_free (message);
  return gum_quick_throw_value (ctx, err);
}

JSValue
_gum_quick_throw_literal (JSContext * ctx,
                          const gchar * message)
{
  return gum_quick_throw_value (ctx, _gum_quick_error_new (ctx, message));
}

JSValue
gum_quick_throw_error (JSContext * ctx,
                       GError ** error)
{
  JSValue err_val;

  g_return_val_if_fail (ctx != NULL, JS_EXCEPTION);

  err_val = _gum_quick_error_new_take_error (ctx, error);
  if (JS_IsNull (err_val) || JS_IsUndefined (err_val))
    err_val = _gum_quick_error_new (ctx, "operation failed");
  return gum_quick_throw_value (ctx, err_val);
}

JSValue
_gum_quick_throw_errno (JSContext * ctx,
                        int errnum,
                        const gchar * format,
                        ...)
{
  va_list args;
  gchar * message;
  JSValue err_obj;

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  va_end (args);

  err_obj = _gum_quick_error_new (ctx, message);
  g_free (message);

  if (!JS_IsException (err_obj))
  {
    gum_quick_error_define_str_prop (ctx, err_obj, "code",
        gum_quick_errno_to_code (errnum));
    gum_quick_error_define_str_prop (ctx, err_obj, "domain",
        g_quark_to_string (G_FILE_ERROR));
  }

  return gum_quick_throw_value (ctx, err_obj);
}

/* ── Public Addon Helpers: BytesView, Options & GStrv ────────────────────── */

gboolean
gum_quick_bytes_view_get (JSContext * ctx,
                          JSValueConst val,
                          GumQuickBytesView * out_view)
{
  GumQuickBufferSpan span;

  g_return_val_if_fail (ctx != NULL && out_view != NULL, FALSE);

  out_view->data = (const guint8 *) "";
  out_view->size = 0;

  if (!_gum_quick_buffer_span_get (ctx, val, JS_GetContextOpaque (ctx), &span))
  {
    if (!JS_HasException (ctx))
      gum_quick_throw_type (ctx, "expected an ArrayBuffer or ArrayBufferView");
    return FALSE;
  }

  out_view->data = (span.size > 0 && span.data != NULL)
      ? span.data
      : (const guint8 *) "";
  out_view->size = span.size;
  /* @val already holds a live ref to its backing ArrayBuffer for this C frame. */
  _gum_quick_buffer_span_release (ctx, &span);
  return TRUE;
}

static gboolean
gum_quick_opt_lookup_prop (JSContext * ctx,
                           JSValueConst obj,
                           const gchar * key,
                           JSValue * out_val)
{
  JSValue v;

  *out_val = JS_UNDEFINED;
  if (JS_IsNull (obj) || JS_IsUndefined (obj))
    return TRUE;
  if (!JS_IsObject (obj))
  {
    gum_quick_throw_type (ctx, "options must be an object");
    return FALSE;
  }

  v = JS_GetPropertyStr (ctx, obj, key);
  if (JS_IsException (v))
    return FALSE;
  *out_val = v;
  return TRUE;
}

gboolean
_gum_quick_args_opt_bool (GumQuickArgs * self,
                          JSValueConst obj,
                          const gchar * key,
                          gboolean * out)
{
  JSValue v;
  gboolean b;

  g_return_val_if_fail (self != NULL && self->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (!gum_quick_opt_lookup_prop (self->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    if (!_gum_quick_boolean_get (self->ctx, v, &b))
    {
      JS_FreeValue (self->ctx, v);
      return FALSE;
    }
    *out = b;
  }
  JS_FreeValue (self->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_bool (GumQuickCall * call,
                         JSValueConst obj,
                         const gchar * key,
                         gboolean * out)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  return _gum_quick_args_opt_bool (qargs, obj, key, out);
}

gboolean
gum_quick_call_opt_int (GumQuickCall * call,
                        JSValueConst obj,
                        const gchar * key,
                        gint * out,
                        gboolean * out_present)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;
  gint n;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (out_present != NULL)
    *out_present = FALSE;
  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    if (!_gum_quick_int_get (qargs->ctx, v, &n))
    {
      JS_FreeValue (qargs->ctx, v);
      return FALSE;
    }
    *out = n;
    if (out_present != NULL)
      *out_present = TRUE;
  }
  JS_FreeValue (qargs->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_uint (GumQuickCall * call,
                         JSValueConst obj,
                         const gchar * key,
                         guint * out,
                         gboolean * out_present)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;
  guint n;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (out_present != NULL)
    *out_present = FALSE;
  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    if (!_gum_quick_uint_get (qargs->ctx, v, &n))
    {
      JS_FreeValue (qargs->ctx, v);
      return FALSE;
    }
    *out = n;
    if (out_present != NULL)
      *out_present = TRUE;
  }
  JS_FreeValue (qargs->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_int64 (GumQuickCall * call,
                          JSValueConst obj,
                          const gchar * key,
                          gint64 * out,
                          gboolean * out_present)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;
  gint64 n;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (out_present != NULL)
    *out_present = FALSE;
  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    if (!_gum_quick_int64_get (qargs->ctx, v, &n))
    {
      JS_FreeValue (qargs->ctx, v);
      return FALSE;
    }
    *out = n;
    if (out_present != NULL)
      *out_present = TRUE;
  }
  JS_FreeValue (qargs->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_string (GumQuickCall * call,
                           JSValueConst obj,
                           const gchar * key,
                           const gchar ** out)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    const char * s;
    if (!_gum_quick_string_get (qargs->ctx, v, &s))
    {
      JS_FreeValue (qargs->ctx, v);
      return FALSE;
    }
    gum_quick_args_free_cstring_later (qargs, s);
    *out = s;
  }
  JS_FreeValue (qargs->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_bytes (GumQuickCall * call,
                          JSValueConst obj,
                          const gchar * key,
                          GBytes ** out)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (!JS_IsUndefined (v) && !JS_IsNull (v))
  {
    GBytes * bytes = NULL;
    if (!_gum_quick_bytes_get (qargs->ctx, v, qargs->core, &bytes))
    {
      JS_FreeValue (qargs->ctx, v);
      return FALSE;
    }
    gum_quick_args_free_bytes_later (qargs, bytes);
    *out = bytes;
  }
  JS_FreeValue (qargs->ctx, v);
  return TRUE;
}

gboolean
gum_quick_call_opt_func (GumQuickCall * call,
                         JSValueConst obj,
                         const gchar * key,
                         JSValueConst * out)
{
  GumQuickArgs * qargs = _gum_quick_call_get_args (call);
  JSValue v;

  g_return_val_if_fail (qargs != NULL && qargs->ctx != NULL && key != NULL &&
      out != NULL, FALSE);

  if (!gum_quick_opt_lookup_prop (qargs->ctx, obj, key, &v))
    return FALSE;
  if (JS_IsUndefined (v) || JS_IsNull (v))
  {
    JS_FreeValue (qargs->ctx, v);
    return TRUE;
  }
  if (!JS_IsFunction (qargs->ctx, v))
  {
    JS_FreeValue (qargs->ctx, v);
    gum_quick_throw_type (qargs->ctx, "options.%s must be a function", key);
    return FALSE;
  }
  gum_quick_args_free_value_later (qargs, v);
  *out = v;
  return TRUE;
}

gboolean
gum_quick_js_to_strv (JSContext * ctx,
                      JSValueConst array,
                      gboolean allow_empty,
                      gchar *** out_strv,
                      guint * out_len)
{
  g_return_val_if_fail (ctx != NULL && out_strv != NULL, FALSE);
  if (!JS_IsArray (array))
  {
    gum_quick_throw_type (ctx, "expected an array of strings");
    return FALSE;
  }
  return _gum_quick_js_array_to_strv (ctx, array, JS_GetContextOpaque (ctx),
      allow_empty, NULL, out_strv, out_len);
}

JSValue
gum_quick_strv_to_js (JSContext * ctx,
                      const gchar * const * strv,
                      gssize len)
{
  gsize count = 0;
  JSValue arr;

  g_return_val_if_fail (ctx != NULL, JS_EXCEPTION);

  if (strv != NULL)
  {
    if (len < 0)
      count = g_strv_length ((gchar **) strv);
    else
      count = (gsize) len;
  }

  arr = JS_NewArray (ctx);
  if (JS_IsException (arr))
    return JS_EXCEPTION;

  for (gsize i = 0; i < count; i++)
  {
    JSValue s = (strv[i] != NULL) ? JS_NewString (ctx, strv[i]) : JS_NULL;
    if (JS_IsException (s) ||
        JS_DefinePropertyValueUint32 (ctx, arr, (uint32_t) i, s,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, arr);
      return JS_EXCEPTION;
    }
  }
  return arr;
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

const guint8 *
_gum_quick_utf8_replace_surrogates (const guint8 * src,
                                    gsize src_len,
                                    guint8 ** out_owned)
{
  gsize i = 0;
  gboolean has_surrogate = FALSE;
  guint8 * copy;

  *out_owned = NULL;

  while (i + 2 < src_len)
  {
    if (src[i] == 0xED && (src[i + 1] & 0xE0) == 0xA0 &&
        (src[i + 2] & 0xC0) == 0x80)
    {
      has_surrogate = TRUE;
      break;
    }
    i++;
  }

  if (!has_surrogate)
    return src;

  copy = g_malloc (src_len);
  memcpy (copy, src, src_len);

  while (i + 2 < src_len)
  {
    if (copy[i] == 0xED && (copy[i + 1] & 0xE0) == 0xA0 &&
        (copy[i + 2] & 0xC0) == 0x80)
    {
      copy[i] = 0xEF;
      copy[i + 1] = 0xBF;
      copy[i + 2] = 0xBD;
      i += 3;
    }
    else
    {
      i++;
    }
  }

  *out_owned = copy;
  return copy;
}
