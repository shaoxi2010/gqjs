/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define GUM_XML_DEFAULT_MAX_DEPTH  256U
#define GUM_XML_MAX_DEPTH_LIMIT    512U
#define GUM_XML_MAX_INDENT_LEN     32U
#define GUM_XML_MAX_CHILDREN       (1024U * 1024U)
#define GUM_XML_MAX_FILE_BYTES     (32U * 1024U * 1024U)
#define GUM_XML_SNAPSHOT_PREALLOC  64U
#define GUM_XML_DECLARATION        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"

typedef struct _GumXmlParseOptions GumXmlParseOptions;
typedef struct _GumXmlStringifyOptions GumXmlStringifyOptions;
typedef struct _GumXmlFrame GumXmlFrame;
typedef struct _GumXmlTreeState GumXmlTreeState;
typedef struct _GumXmlStreamState GumXmlStreamState;

struct _GumXmlParseOptions
{
  gboolean preserve_whitespace;
  gboolean treat_cdata_as_text;
  gboolean ignore_qualified;
  guint max_depth;
};

struct _GumXmlStringifyOptions
{
  gchar indent_unit[GUM_XML_MAX_INDENT_LEN + 1];
  gsize indent_len;
  gboolean declaration;
  gboolean self_closing;
  guint max_depth;
};

struct _GumXmlFrame
{
  JSValue element;
  JSValue children;
  guint32 child_count;
};

struct _GumXmlTreeState
{
  JSContext * ctx;
  GumXmlParseOptions opts;
  GArray * stack;
  GString * pending_text;
  JSValue root;
  gboolean has_js_error;
};

struct _GumXmlStreamState
{
  JSContext * ctx;
  GumXmlParseOptions opts;
  JSValue on_start;
  JSValue on_end;
  JSValue on_text;
  JSValue on_passthrough;
  GString * pending_text;
  guint depth;
  gboolean seen_root;
  gboolean has_js_exception;
  JSValue js_exception;
};

GUMJS_DECLARE_FUNCTION (gumjs_xml_parse)
GUMJS_DECLARE_FUNCTION (gumjs_xml_parse_file)
GUMJS_DECLARE_FUNCTION (gumjs_xml_parse_stream)
GUMJS_DECLARE_FUNCTION (gumjs_xml_stringify)
GUMJS_DECLARE_FUNCTION (gumjs_xml_escape)
GUMJS_DECLARE_FUNCTION (gumjs_xml_find)
GUMJS_DECLARE_FUNCTION (gumjs_xml_find_all)
GUMJS_DECLARE_FUNCTION (gumjs_xml_text_of)

static const JSCFunctionListEntry gumjs_xml_entries[] =
{
  JS_CFUNC_DEF ("parse", 1, gumjs_xml_parse),
  JS_CFUNC_DEF ("parseFile", 1, gumjs_xml_parse_file),
  JS_CFUNC_DEF ("parseStream", 2, gumjs_xml_parse_stream),
  JS_CFUNC_DEF ("stringify", 1, gumjs_xml_stringify),
  JS_CFUNC_DEF ("escape", 1, gumjs_xml_escape),
  JS_CFUNC_DEF ("find", 2, gumjs_xml_find),
  JS_CFUNC_DEF ("findAll", 1, gumjs_xml_find_all),
  JS_CFUNC_DEF ("textOf", 1, gumjs_xml_text_of),
};

void
_gum_quick_xml_init (GumQuickGlib * self,
                     JSValue ns,
                     GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj = _gum_quick_define_namespace (ctx, ns, "Xml",
      gumjs_xml_entries, G_N_ELEMENTS (gumjs_xml_entries));

  (void) self;
  JS_FreeValue (ctx, obj);
}

/* ── Shared Validation & Option Helpers ────────────────────────────────── */

static gboolean
gum_xml_is_plain_object (JSContext * ctx,
                         JSValueConst val)
{
  return JS_IsObject (val) && !JS_IsArray (val) && !JS_IsFunction (ctx, val);
}

static gboolean
gum_xml_is_all_whitespace (const gchar * text,
                           gsize len)
{
  for (gsize i = 0; i < len; i++)
  {
    gchar c = text[i];
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
      return FALSE;
  }
  return TRUE;
}

static gboolean
gum_xml_is_valid_indent_str (const gchar * s,
                             gsize len)
{
  for (gsize i = 0; i < len; i++)
  {
    if (s[i] != ' ' && s[i] != '\t')
      return FALSE;
  }
  return TRUE;
}

/* XML 1.0 (5th Ed) NameStartChar / NameChar ranges matching GMarkup rules. */
static gboolean
gum_xml_is_name_start_char (gunichar c)
{
  if (c < 0x80)
    return g_ascii_isalpha ((gchar) c) || c == '_' || c == ':';

  return (c >= 0xC0 && c <= 0xD6) ||
      (c >= 0xD8 && c <= 0xF6) ||
      (c >= 0xF8 && c <= 0x2FF) ||
      (c >= 0x370 && c <= 0x37D) ||
      (c >= 0x37F && c <= 0x1FFF) ||
      (c >= 0x200C && c <= 0x200D) ||
      (c >= 0x2070 && c <= 0x218F) ||
      (c >= 0x2C00 && c <= 0x2FEF) ||
      (c >= 0x3001 && c <= 0xD7FF) ||
      (c >= 0xF900 && c <= 0xFDCF) ||
      (c >= 0xFDF0 && c <= 0xFFFD) ||
      (c >= 0x10000 && c <= 0xEFFFF);
}

static gboolean
gum_xml_is_name_char (gunichar c)
{
  if (gum_xml_is_name_start_char (c))
    return TRUE;
  if (c < 0x80)
    return g_ascii_isdigit ((gchar) c) || c == '-' || c == '.';

  return c == 0xB7 ||
      (c >= 0x0300 && c <= 0x036F) ||
      (c >= 0x203F && c <= 0x2040);
}

static gboolean
gum_xml_is_valid_name (const gchar * name,
                       gsize len)
{
  const gchar * p;
  const gchar * end;

  if (len == 0 || !_gum_quick_utf8_validate ((const guint8 *) name, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
    return FALSE;

  p = name;
  end = name + len;
  while (p < end)
  {
    gunichar c = g_utf8_get_char (p);
    if (p == name ? !gum_xml_is_name_start_char (c) : !gum_xml_is_name_char (c))
      return FALSE;
    p = g_utf8_next_char (p);
  }
  return TRUE;
}

static GMarkupParseFlags
gum_xml_build_parse_flags (const GumXmlParseOptions * opts)
{
  GMarkupParseFlags flags = G_MARKUP_PREFIX_ERROR_POSITION;

  if (opts->treat_cdata_as_text)
    flags |= G_MARKUP_TREAT_CDATA_AS_TEXT;
  if (opts->ignore_qualified)
    flags |= G_MARKUP_IGNORE_QUALIFIED;
  return flags;
}

static gboolean
gum_xml_read_strict_integer (JSContext * ctx,
                             JSValueConst val,
                             gint64 min_val,
                             gint64 max_val,
                             gint64 * out_val)
{
  double d = 0.0;

  if (!JS_IsNumber (val) || JS_ToFloat64 (ctx, &d, val) < 0)
    return FALSE;
  if (!isfinite (d) || floor (d) != d ||
      d < (double) min_val || d > (double) max_val)
  {
    return FALSE;
  }

  *out_val = (gint64) d;
  return TRUE;
}

static gboolean
gum_xml_read_bool_opt (JSContext * ctx,
                       JSValueConst obj,
                       const gchar * key,
                       gboolean * out_val)
{
  JSValue v = JS_GetPropertyStr (ctx, obj, key);
  if (JS_IsException (v))
    return FALSE;

  if (!JS_IsUndefined (v))
  {
    if (!JS_IsBool (v))
    {
      JS_FreeValue (ctx, v);
      gum_quick_throw (ctx, "option '%s' must be a boolean", key);
      return FALSE;
    }
    *out_val = JS_ToBool (ctx, v) != 0;
  }

  JS_FreeValue (ctx, v);
  return TRUE;
}

static gboolean
gum_xml_read_max_depth_opt (JSContext * ctx,
                            JSValueConst obj,
                            guint * out_depth)
{
  JSValue v = JS_GetPropertyStr (ctx, obj, "maxDepth");
  if (JS_IsException (v))
    return FALSE;

  if (!JS_IsUndefined (v))
  {
    gint64 depth = 0;
    if (!gum_xml_read_strict_integer (ctx, v, 1, GUM_XML_MAX_DEPTH_LIMIT,
        &depth))
    {
      JS_FreeValue (ctx, v);
      gum_quick_throw (ctx,
          "option 'maxDepth' must be an integer between 1 and %u",
          GUM_XML_MAX_DEPTH_LIMIT);
      return FALSE;
    }
    *out_depth = (guint) depth;
  }

  JS_FreeValue (ctx, v);
  return TRUE;
}

static gboolean
gum_xml_parse_options (JSContext * ctx,
                       JSValueConst opt_val,
                       GumXmlParseOptions * opts)
{
  opts->preserve_whitespace = FALSE;
  opts->treat_cdata_as_text = TRUE;
  opts->ignore_qualified = FALSE;
  opts->max_depth = GUM_XML_DEFAULT_MAX_DEPTH;

  if (JS_IsUndefined (opt_val) || JS_IsNull (opt_val))
    return TRUE;

  if (!gum_xml_is_plain_object (ctx, opt_val))
  {
    _gum_quick_throw_literal (ctx, "options must be an object");
    return FALSE;
  }

  return gum_xml_read_bool_opt (ctx, opt_val, "preserveWhitespace",
      &opts->preserve_whitespace) &&
      gum_xml_read_bool_opt (ctx, opt_val, "treatCdataAsText",
      &opts->treat_cdata_as_text) &&
      gum_xml_read_bool_opt (ctx, opt_val, "ignoreQualified",
      &opts->ignore_qualified) &&
      gum_xml_read_max_depth_opt (ctx, opt_val, &opts->max_depth);
}

static gboolean
gum_xml_parse_stringify_options (JSContext * ctx,
                                 JSValueConst opt_val,
                                 GumXmlStringifyOptions * opts)
{
  JSValue indent_val = JS_UNDEFINED;

  memset (opts, 0, sizeof (*opts));
  opts->declaration = FALSE;
  opts->self_closing = TRUE;
  opts->max_depth = GUM_XML_DEFAULT_MAX_DEPTH;

  if (JS_IsUndefined (opt_val) || JS_IsNull (opt_val))
    return TRUE;

  if (!gum_xml_is_plain_object (ctx, opt_val))
  {
    _gum_quick_throw_literal (ctx, "options must be an object");
    return FALSE;
  }

  if (!gum_xml_read_bool_opt (ctx, opt_val, "declaration", &opts->declaration) ||
      !gum_xml_read_bool_opt (ctx, opt_val, "selfClosing", &opts->self_closing) ||
      !gum_xml_read_max_depth_opt (ctx, opt_val, &opts->max_depth))
  {
    return FALSE;
  }

  indent_val = JS_GetPropertyStr (ctx, opt_val, "indent");
  if (JS_IsException (indent_val))
    return FALSE;

  if (!JS_IsUndefined (indent_val) && !JS_IsNull (indent_val))
  {
    if (JS_IsNumber (indent_val))
    {
      gint64 spaces = 0;
      if (!gum_xml_read_strict_integer (ctx, indent_val, 0, G_MAXINT32,
          &spaces))
      {
        JS_FreeValue (ctx, indent_val);
        _gum_quick_throw_literal (ctx,
            "option 'indent' must be a non-negative integer or whitespace string");
        return FALSE;
      }
      if ((guint64) spaces > GUM_XML_MAX_INDENT_LEN)
        spaces = GUM_XML_MAX_INDENT_LEN;
      memset (opts->indent_unit, ' ', (gsize) spaces);
      opts->indent_len = (gsize) spaces;
    }
    else if (JS_IsString (indent_val))
    {
      size_t len = 0;
      const char * s = JS_ToCStringLen (ctx, &len, indent_val);
      if (s == NULL)
      {
        JS_FreeValue (ctx, indent_val);
        return FALSE;
      }
      if (len > GUM_XML_MAX_INDENT_LEN || !gum_xml_is_valid_indent_str (s, len))
      {
        JS_FreeCString (ctx, s);
        JS_FreeValue (ctx, indent_val);
        gum_quick_throw (ctx,
            "option 'indent' string must contain only spaces or tabs (<= %u bytes)",
            GUM_XML_MAX_INDENT_LEN);
        return FALSE;
      }
      memcpy (opts->indent_unit, s, len);
      opts->indent_len = len;
      JS_FreeCString (ctx, s);
    }
    else
    {
      JS_FreeValue (ctx, indent_val);
      _gum_quick_throw_literal (ctx,
          "option 'indent' must be a non-negative integer or whitespace string");
      return FALSE;
    }
  }

  JS_FreeValue (ctx, indent_val);
  return TRUE;
}

static JSValue
gum_xml_build_attrs_object (JSContext * ctx,
                            const gchar ** attribute_names,
                            const gchar ** attribute_values,
                            GError ** error)
{
  JSValue attrs = JS_NewObject (ctx);
  if (JS_IsException (attrs))
    return JS_EXCEPTION;

  for (gsize i = 0; attribute_names[i] != NULL; i++)
  {
    JSAtom atom = JS_NewAtom (ctx, attribute_names[i]);
    JSValue val;
    int exists;

    if (atom == JS_ATOM_NULL)
    {
      JS_FreeValue (ctx, attrs);
      return JS_EXCEPTION;
    }

    /* Own-property check catches duplicates in O(1) without touching Object.prototype. */
    exists = JS_GetOwnProperty (ctx, NULL, attrs, atom);
    if (exists < 0)
    {
      JS_FreeAtom (ctx, atom);
      JS_FreeValue (ctx, attrs);
      return JS_EXCEPTION;
    }
    if (exists > 0)
    {
      JS_FreeAtom (ctx, atom);
      JS_FreeValue (ctx, attrs);
      g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
          "duplicate attribute '%s'", attribute_names[i]);
      return JS_UNDEFINED;
    }

    val = JS_NewString (ctx, attribute_values[i]);
    if (JS_IsException (val))
    {
      JS_FreeAtom (ctx, atom);
      JS_FreeValue (ctx, attrs);
      return JS_EXCEPTION;
    }

    /* Use DefineProperty so an attribute named "__proto__" never mutates prototype. */
    if (JS_DefinePropertyValue (ctx, attrs, atom, val, JS_PROP_C_W_E) < 0)
    {
      JS_FreeAtom (ctx, atom);
      JS_FreeValue (ctx, attrs);
      return JS_EXCEPTION;
    }
    JS_FreeAtom (ctx, atom);
  }
  return attrs;
}

/* ── Tree Parser (Xml.parse / Xml.parseFile) ───────────────────────────── */

static void
gum_xml_tree_state_clear (GumXmlTreeState * st,
                          gboolean keep_root)
{
  if (st->stack != NULL)
  {
    for (guint i = 0; i < st->stack->len; i++)
    {
      GumXmlFrame * f = &g_array_index (st->stack, GumXmlFrame, i);
      JS_FreeValue (st->ctx, f->element);
      JS_FreeValue (st->ctx, f->children);
    }
    g_array_free (st->stack, TRUE);
    st->stack = NULL;
  }

  if (st->pending_text != NULL)
  {
    g_string_free (st->pending_text, TRUE);
    st->pending_text = NULL;
  }

  if (!keep_root && !JS_IsUndefined (st->root))
  {
    JS_FreeValue (st->ctx, st->root);
    st->root = JS_UNDEFINED;
  }
}

static gboolean
gum_xml_tree_flush_text (GumXmlTreeState * st,
                         GError ** error)
{
  if (st->pending_text->len == 0)
    return TRUE;

  if (st->stack->len > 0)
  {
    if (st->opts.preserve_whitespace ||
        !gum_xml_is_all_whitespace (st->pending_text->str,
            st->pending_text->len))
    {
      GumXmlFrame * top =
          &g_array_index (st->stack, GumXmlFrame, st->stack->len - 1);
      JSValue text_val = JS_NewStringLen (st->ctx,
          st->pending_text->str, st->pending_text->len);

      if (JS_IsException (text_val) ||
          JS_DefinePropertyValueUint32 (st->ctx, top->children,
              top->child_count++, text_val, JS_PROP_C_W_E) < 0)
      {
        st->has_js_error = TRUE;
        g_set_error_literal (error, G_MARKUP_ERROR,
            G_MARKUP_ERROR_INVALID_CONTENT, "JS allocation failed");
        return FALSE;
      }
    }
  }

  g_string_set_size (st->pending_text, 0);
  return TRUE;
}

static void
gum_xml_tree_start_element (GMarkupParseContext * pctx,
                            const gchar * element_name,
                            const gchar ** attribute_names,
                            const gchar ** attribute_values,
                            gpointer user_data,
                            GError ** error)
{
  GumXmlTreeState * st = user_data;
  JSContext * ctx = st->ctx;
  JSValue elem = JS_UNDEFINED;
  JSValue name_val = JS_UNDEFINED;
  JSValue attrs = JS_UNDEFINED;
  JSValue children = JS_UNDEFINED;
  GumXmlFrame frame;

  (void) pctx;

  if (!gum_xml_tree_flush_text (st, error))
    return;

  if (st->stack->len == 0 && !JS_IsUndefined (st->root))
  {
    g_set_error_literal (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
        "multiple root elements are not allowed");
    return;
  }

  if (st->stack->len >= st->opts.max_depth)
  {
    g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
        "maximum XML nesting depth (%u) exceeded", st->opts.max_depth);
    return;
  }

  attrs = gum_xml_build_attrs_object (ctx, attribute_names, attribute_values,
      error);
  if (JS_IsUndefined (attrs))
    return;
  if (JS_IsException (attrs))
    goto js_fail;

  elem = JS_NewObject (ctx);
  name_val = JS_NewString (ctx, element_name);
  children = JS_NewArray (ctx);
  if (JS_IsException (elem) || JS_IsException (name_val) ||
      JS_IsException (children))
  {
    goto js_fail;
  }

  if (JS_DefinePropertyValueStr (ctx, elem, "name", name_val,
      JS_PROP_C_W_E) < 0)
  {
    name_val = JS_UNDEFINED;
    goto js_fail;
  }
  name_val = JS_UNDEFINED;

  if (JS_DefinePropertyValueStr (ctx, elem, "attributes", attrs,
      JS_PROP_C_W_E) < 0)
  {
    attrs = JS_UNDEFINED;
    goto js_fail;
  }
  attrs = JS_UNDEFINED;

  if (JS_DefinePropertyValueStr (ctx, elem, "children",
      JS_DupValue (ctx, children), JS_PROP_C_W_E) < 0)
  {
    goto js_fail;
  }

  if (st->stack->len > 0)
  {
    GumXmlFrame * parent =
        &g_array_index (st->stack, GumXmlFrame, st->stack->len - 1);
    if (parent->child_count >= GUM_XML_MAX_CHILDREN)
    {
      g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
          "maximum XML children per element (%u) exceeded",
          GUM_XML_MAX_CHILDREN);
      JS_FreeValue (ctx, elem);
      JS_FreeValue (ctx, children);
      return;
    }
    if (JS_DefinePropertyValueUint32 (ctx, parent->children,
        parent->child_count++, JS_DupValue (ctx, elem), JS_PROP_C_W_E) < 0)
    {
      goto js_fail;
    }
  }
  else
  {
    st->root = JS_DupValue (ctx, elem);
  }

  frame.element = elem;
  frame.children = children;
  frame.child_count = 0;
  g_array_append_val (st->stack, frame);
  return;

js_fail:
  JS_FreeValue (ctx, elem);
  JS_FreeValue (ctx, name_val);
  JS_FreeValue (ctx, attrs);
  JS_FreeValue (ctx, children);
  st->has_js_error = TRUE;
  g_set_error_literal (error, G_MARKUP_ERROR,
      G_MARKUP_ERROR_INVALID_CONTENT, "JS allocation failed");
}

static void
gum_xml_tree_end_element (GMarkupParseContext * pctx,
                          const gchar * element_name,
                          gpointer user_data,
                          GError ** error)
{
  GumXmlTreeState * st = user_data;
  GumXmlFrame * top;

  (void) pctx;
  (void) element_name;

  if (!gum_xml_tree_flush_text (st, error))
    return;

  if (st->stack->len == 0)
    return;

  top = &g_array_index (st->stack, GumXmlFrame, st->stack->len - 1);
  JS_FreeValue (st->ctx, top->element);
  JS_FreeValue (st->ctx, top->children);
  g_array_set_size (st->stack, st->stack->len - 1);
}

static void
gum_xml_tree_text (GMarkupParseContext * pctx,
                   const gchar * text,
                   gsize text_len,
                   gpointer user_data,
                   GError ** error)
{
  GumXmlTreeState * st = user_data;

  (void) pctx;

  if (st->stack->len == 0)
  {
    if (!gum_xml_is_all_whitespace (text, text_len))
    {
      g_set_error_literal (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
          "character data outside root element");
    }
    return;
  }

  g_string_append_len (st->pending_text, text, text_len);
}

static void
gum_xml_tree_passthrough (GMarkupParseContext * pctx,
                          const gchar * passthrough_text,
                          gsize text_len,
                          gpointer user_data,
                          GError ** error)
{
  GumXmlTreeState * st = user_data;
  JSContext * ctx = st->ctx;

  (void) pctx;

  /* When treatCdataAsText is false, preserve CDATA sections instead of dropping them. */
  if (!st->opts.treat_cdata_as_text && st->stack->len > 0 &&
      text_len >= 12 &&
      memcmp (passthrough_text, "<![CDATA[", 9) == 0 &&
      memcmp (passthrough_text + text_len - 3, "]]>", 3) == 0)
  {
    GumXmlFrame * parent;
    JSValue node, val;

    if (!gum_xml_tree_flush_text (st, error))
      return;

    parent = &g_array_index (st->stack, GumXmlFrame, st->stack->len - 1);
    if (parent->child_count >= GUM_XML_MAX_CHILDREN)
    {
      g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
          "maximum XML children per element (%u) exceeded",
          GUM_XML_MAX_CHILDREN);
      return;
    }

    node = JS_NewObject (ctx);
    if (JS_IsException (node))
    {
      st->has_js_error = TRUE;
      g_set_error_literal (error, G_MARKUP_ERROR,
          G_MARKUP_ERROR_INVALID_CONTENT, "JS allocation failed");
      return;
    }

    val = JS_NewStringLen (ctx, passthrough_text + 9, text_len - 12);
    if (JS_IsException (val) ||
        JS_DefinePropertyValueStr (ctx, node, "cdata", val,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, node);
      st->has_js_error = TRUE;
      g_set_error_literal (error, G_MARKUP_ERROR,
          G_MARKUP_ERROR_INVALID_CONTENT, "JS allocation failed");
      return;
    }
    if (JS_DefinePropertyValueUint32 (ctx, parent->children,
        parent->child_count++, node, JS_PROP_C_W_E) < 0)
    {
      st->has_js_error = TRUE;
      g_set_error_literal (error, G_MARKUP_ERROR,
          G_MARKUP_ERROR_INVALID_CONTENT, "JS allocation failed");
    }
  }
}

static JSValue
gum_xml_parse_buffer (JSContext * ctx,
                      const gchar * data,
                      gsize len,
                      const GumXmlParseOptions * opts)
{
  static const GMarkupParser tree_parser =
  {
    .start_element = gum_xml_tree_start_element,
    .end_element = gum_xml_tree_end_element,
    .text = gum_xml_tree_text,
    .passthrough = gum_xml_tree_passthrough,
    .error = NULL,
  };
  GumXmlTreeState st = { 0 };
  GMarkupParseContext * pctx;
  GError * error = NULL;
  gboolean ok;
  JSValue result;

  if (len > (gsize) G_MAXSSIZE)
    return _gum_quick_throw_literal (ctx, "XML input exceeds maximum size");
  if (memchr (data, '\0', len) != NULL)
    return _gum_quick_throw_literal (ctx, "XML input must not contain NUL bytes");

  st.ctx = ctx;
  st.opts = *opts;
  st.stack = g_array_new (FALSE, FALSE, sizeof (GumXmlFrame));
  st.pending_text = g_string_new (NULL);
  st.root = JS_UNDEFINED;

  pctx = g_markup_parse_context_new (&tree_parser,
      gum_xml_build_parse_flags (opts), &st, NULL);
  ok = g_markup_parse_context_parse (pctx, data, (gssize) len, &error) &&
      g_markup_parse_context_end_parse (pctx, &error);
  g_markup_parse_context_free (pctx);

  if (!ok)
  {
    gum_xml_tree_state_clear (&st, FALSE);
    if (st.has_js_error)
    {
      g_clear_error (&error);
      return JS_EXCEPTION;
    }
    return gum_quick_throw_error (ctx, &error);
  }

  if (JS_IsUndefined (st.root))
  {
    gum_xml_tree_state_clear (&st, FALSE);
    return _gum_quick_throw_literal (ctx, "XML document has no root element");
  }

  result = st.root;
  gum_xml_tree_state_clear (&st, TRUE);
  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_parse)
{
  GumXmlParseOptions opts;
  size_t len = 0;
  const char * text;
  JSValue result;

  if (args->count < 1 || !JS_IsString (args->elements[0]))
    return _gum_quick_throw_literal (ctx, "expected an XML string");

  if (!gum_xml_parse_options (ctx,
      args->count >= 2 ? args->elements[1] : JS_UNDEFINED, &opts))
  {
    return JS_EXCEPTION;
  }

  text = JS_ToCStringLen (ctx, &len, args->elements[0]);
  if (text == NULL)
    return JS_EXCEPTION;

  result = gum_xml_parse_buffer (ctx, text, len, &opts);
  JS_FreeCString (ctx, text);
  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_parse_file)
{
  const gchar * path;
  JSValue opt_val = JS_UNDEFINED;
  GumXmlParseOptions opts;
  GStatBuf st_buf;
  gchar * contents = NULL;
  gsize len = 0;
  GError * error = NULL;
  JSValue result;

  if (!_gum_quick_args_parse (args, "s|v", &path, &opt_val))
    return JS_EXCEPTION;

  if (!gum_xml_parse_options (ctx, opt_val, &opts))
    return JS_EXCEPTION;

  if (g_stat (path, &st_buf) == 0 && S_ISREG (st_buf.st_mode) &&
      (guint64) st_buf.st_size > GUM_XML_MAX_FILE_BYTES)
  {
    return gum_quick_throw (ctx,
        "XML file exceeds maximum supported size (%u bytes)",
        GUM_XML_MAX_FILE_BYTES);
  }

  if (!g_file_get_contents (path, &contents, &len, &error))
    return gum_quick_throw_error (ctx, &error);

  if (len > GUM_XML_MAX_FILE_BYTES)
  {
    g_free (contents);
    return gum_quick_throw (ctx,
        "XML file exceeds maximum supported size (%u bytes)",
        GUM_XML_MAX_FILE_BYTES);
  }

  result = gum_xml_parse_buffer (ctx, contents, len, &opts);
  g_free (contents);
  return result;
}

/* ── Stream Parser (Xml.parseStream) ───────────────────────────────────── */

static void
gum_xml_stream_capture_exception (GumXmlStreamState * st,
                                  GError ** error)
{
  if (!st->has_js_exception)
  {
    st->has_js_exception = TRUE;
    st->js_exception = JS_GetException (st->ctx);
  }
  g_set_error_literal (error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
      "aborted by callback");
}

static gboolean
gum_xml_stream_call_str (GumXmlStreamState * st,
                         JSValueConst handler,
                         const gchar * data,
                         gsize len,
                         GError ** error)
{
  JSValue arg;
  JSValue ret;

  if (JS_IsUndefined (handler))
    return TRUE;

  arg = JS_NewStringLen (st->ctx, data, len);
  if (JS_IsException (arg))
  {
    gum_xml_stream_capture_exception (st, error);
    return FALSE;
  }

  ret = JS_Call (st->ctx, handler, JS_UNDEFINED, 1, &arg);
  JS_FreeValue (st->ctx, arg);
  if (JS_IsException (ret))
  {
    gum_xml_stream_capture_exception (st, error);
    return FALSE;
  }

  JS_FreeValue (st->ctx, ret);
  return TRUE;
}

static gboolean
gum_xml_stream_flush_text (GumXmlStreamState * st,
                           GError ** error)
{
  gboolean should_emit;
  gboolean ok = TRUE;

  if (st->pending_text->len == 0)
    return TRUE;

  should_emit = !JS_IsUndefined (st->on_text) &&
      (st->opts.preserve_whitespace ||
          !gum_xml_is_all_whitespace (st->pending_text->str,
              st->pending_text->len));

  if (should_emit)
  {
    ok = gum_xml_stream_call_str (st, st->on_text,
        st->pending_text->str, st->pending_text->len, error);
  }

  g_string_set_size (st->pending_text, 0);
  return ok;
}

static void
gum_xml_stream_start_element (GMarkupParseContext * pctx,
                              const gchar * element_name,
                              const gchar ** attribute_names,
                              const gchar ** attribute_values,
                              gpointer user_data,
                              GError ** error)
{
  GumXmlStreamState * st = user_data;

  (void) pctx;

  if (!gum_xml_stream_flush_text (st, error))
    return;

  if (st->depth == 0 && st->seen_root)
  {
    g_set_error_literal (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
        "multiple root elements are not allowed");
    return;
  }

  if (st->depth >= st->opts.max_depth)
  {
    g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
        "maximum XML nesting depth (%u) exceeded", st->opts.max_depth);
    return;
  }
  st->seen_root = TRUE;
  st->depth++;

  if (JS_IsUndefined (st->on_start))
  {
    gsize count = 0;
    while (attribute_names[count] != NULL)
      count++;

    if (count <= 16)
    {
      for (gsize i = 0; i < count; i++)
      {
        for (gsize j = 0; j < i; j++)
        {
          if (strcmp (attribute_names[i], attribute_names[j]) == 0)
          {
            g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
                "duplicate attribute '%s'", attribute_names[i]);
            return;
          }
        }
      }
    }
    else
    {
      GHashTable * seen = g_hash_table_new (g_str_hash, g_str_equal);
      for (gsize i = 0; i < count; i++)
      {
        if (!g_hash_table_add (seen, (gpointer) attribute_names[i]))
        {
          g_set_error (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
              "duplicate attribute '%s'", attribute_names[i]);
          g_hash_table_unref (seen);
          return;
        }
      }
      g_hash_table_unref (seen);
    }
    return;
  }

  {
    JSValue argv[2];
    JSValue ret;

    argv[1] = gum_xml_build_attrs_object (st->ctx,
        attribute_names, attribute_values, error);
    if (JS_IsUndefined (argv[1]))
      return;
    if (JS_IsException (argv[1]))
    {
      gum_xml_stream_capture_exception (st, error);
      return;
    }

    argv[0] = JS_NewString (st->ctx, element_name);
    if (JS_IsException (argv[0]))
    {
      JS_FreeValue (st->ctx, argv[1]);
      gum_xml_stream_capture_exception (st, error);
      return;
    }

    ret = JS_Call (st->ctx, st->on_start, JS_UNDEFINED, 2, argv);
    JS_FreeValue (st->ctx, argv[0]);
    JS_FreeValue (st->ctx, argv[1]);
    if (JS_IsException (ret))
    {
      gum_xml_stream_capture_exception (st, error);
      return;
    }
    JS_FreeValue (st->ctx, ret);
  }
}

static void
gum_xml_stream_end_element (GMarkupParseContext * pctx,
                            const gchar * element_name,
                            gpointer user_data,
                            GError ** error)
{
  GumXmlStreamState * st = user_data;

  (void) pctx;

  if (!gum_xml_stream_flush_text (st, error))
    return;

  if (st->depth > 0)
    st->depth--;

  gum_xml_stream_call_str (st, st->on_end, element_name,
      strlen (element_name), error);
}

static void
gum_xml_stream_text (GMarkupParseContext * pctx,
                     const gchar * text,
                     gsize text_len,
                     gpointer user_data,
                     GError ** error)
{
  GumXmlStreamState * st = user_data;

  (void) pctx;

  if (st->depth == 0)
  {
    if (!gum_xml_is_all_whitespace (text, text_len))
    {
      g_set_error_literal (error, G_MARKUP_ERROR, G_MARKUP_ERROR_PARSE,
          "character data outside root element");
    }
    return;
  }

  g_string_append_len (st->pending_text, text, text_len);
}

static void
gum_xml_stream_passthrough (GMarkupParseContext * pctx,
                            const gchar * passthrough_text,
                            gsize text_len,
                            gpointer user_data,
                            GError ** error)
{
  GumXmlStreamState * st = user_data;

  (void) pctx;

  /* Do not flush pending_text when no passthrough handler is installed so
   * comments do not fragment surrounding character data. */
  if (JS_IsUndefined (st->on_passthrough))
    return;

  if (!gum_xml_stream_flush_text (st, error))
    return;

  gum_xml_stream_call_str (st, st->on_passthrough, passthrough_text,
      text_len, error);
}

static gboolean
gum_xml_read_handler (JSContext * ctx,
                      JSValueConst handlers,
                      const gchar * name,
                      JSValue * out_fn)
{
  JSValue v = JS_GetPropertyStr (ctx, handlers, name);
  if (JS_IsException (v))
    return FALSE;

  if (JS_IsUndefined (v) || JS_IsNull (v))
  {
    JS_FreeValue (ctx, v);
    *out_fn = JS_UNDEFINED;
    return TRUE;
  }

  if (!JS_IsFunction (ctx, v))
  {
    JS_FreeValue (ctx, v);
    gum_quick_throw (ctx, "handler '%s' must be a function", name);
    return FALSE;
  }

  *out_fn = v;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_parse_stream)
{
  static const GMarkupParser stream_parser =
  {
    .start_element = gum_xml_stream_start_element,
    .end_element = gum_xml_stream_end_element,
    .text = gum_xml_stream_text,
    .passthrough = gum_xml_stream_passthrough,
    .error = NULL,
  };
  GumXmlStreamState st = { 0 };
  JSValue handlers;
  size_t len = 0;
  const char * text = NULL;
  GMarkupParseContext * pctx;
  GError * error = NULL;
  gboolean ok;

  st.ctx = ctx;
  st.on_start = JS_UNDEFINED;
  st.on_end = JS_UNDEFINED;
  st.on_text = JS_UNDEFINED;
  st.on_passthrough = JS_UNDEFINED;
  st.js_exception = JS_UNDEFINED;

  if (args->count < 2 || !JS_IsString (args->elements[0]))
    return _gum_quick_throw_literal (ctx, "expected (xmlString, handlers[, options])");

  handlers = args->elements[1];
  if (!gum_xml_is_plain_object (ctx, handlers))
    return _gum_quick_throw_literal (ctx, "handlers must be an object");

  if (!gum_xml_parse_options (ctx,
          args->count >= 3 ? args->elements[2] : JS_UNDEFINED, &st.opts) ||
      !gum_xml_read_handler (ctx, handlers, "startElement", &st.on_start) ||
      !gum_xml_read_handler (ctx, handlers, "endElement", &st.on_end) ||
      !gum_xml_read_handler (ctx, handlers, "text", &st.on_text) ||
      !gum_xml_read_handler (ctx, handlers, "passthrough", &st.on_passthrough))
  {
    goto cleanup_exception;
  }

  text = JS_ToCStringLen (ctx, &len, args->elements[0]);
  if (text == NULL)
    goto cleanup_exception;

  if (len > (gsize) G_MAXSSIZE)
  {
    _gum_quick_throw_literal (ctx, "XML input exceeds maximum size");
    goto cleanup_exception;
  }

  if (memchr (text, '\0', len) != NULL)
  {
    _gum_quick_throw_literal (ctx, "XML input must not contain NUL bytes");
    goto cleanup_exception;
  }

  st.pending_text = g_string_new (NULL);
  pctx = g_markup_parse_context_new (&stream_parser,
      gum_xml_build_parse_flags (&st.opts), &st, NULL);
  ok = g_markup_parse_context_parse (pctx, text, (gssize) len, &error) &&
      g_markup_parse_context_end_parse (pctx, &error);
  g_markup_parse_context_free (pctx);

  JS_FreeCString (ctx, text);
  g_string_free (st.pending_text, TRUE);
  JS_FreeValue (ctx, st.on_start);
  JS_FreeValue (ctx, st.on_end);
  JS_FreeValue (ctx, st.on_text);
  JS_FreeValue (ctx, st.on_passthrough);

  if (st.has_js_exception)
  {
    g_clear_error (&error);
    return JS_Throw (ctx, st.js_exception);
  }
  if (!ok)
    return gum_quick_throw_error (ctx, &error);
  if (!st.seen_root)
    return _gum_quick_throw_literal (ctx, "XML document has no root element");

  return JS_UNDEFINED;

cleanup_exception:
  if (text != NULL)
    JS_FreeCString (ctx, text);
  JS_FreeValue (ctx, st.on_start);
  JS_FreeValue (ctx, st.on_end);
  JS_FreeValue (ctx, st.on_text);
  JS_FreeValue (ctx, st.on_passthrough);
  return JS_EXCEPTION;
}

/* ── Serializer & Escaping (Xml.stringify / Xml.escape) ────────────────── */

static void
gum_xml_append_indent (GString * out,
                       const GumXmlStringifyOptions * opts,
                       guint depth)
{
  for (guint i = 0; i < depth; i++)
    g_string_append_len (out, opts->indent_unit, opts->indent_len);
}

static void
gum_xml_append_escaped_text (GString * out,
                             const gchar * s,
                             gsize len)
{
  gsize run = 0;

  for (gsize i = 0; i < len; i++)
  {
    const gchar * esc = NULL;
    switch (s[i])
    {
      case '&':  esc = "&amp;"; break;
      case '<':  esc = "&lt;";  break;
      case '>':  esc = "&gt;";  break;
      case '\r': esc = "&#xD;"; break;
      default:   break;
    }
    if (esc != NULL)
    {
      if (i > run)
        g_string_append_len (out, s + run, i - run);
      g_string_append (out, esc);
      run = i + 1;
    }
  }
  if (len > run)
    g_string_append_len (out, s + run, len - run);
}

static void
gum_xml_append_escaped_attr (GString * out,
                             const gchar * s,
                             gsize len)
{
  gsize run = 0;

  for (gsize i = 0; i < len; i++)
  {
    const gchar * esc = NULL;
    switch (s[i])
    {
      case '&':  esc = "&amp;";  break;
      case '<':  esc = "&lt;";   break;
      case '>':  esc = "&gt;";   break;
      case '"':  esc = "&quot;"; break;
      case '\'': esc = "&apos;"; break;
      case '\t': esc = "&#x9;";  break;
      case '\n': esc = "&#xA;";  break;
      case '\r': esc = "&#xD;";  break;
      default:   break;
    }
    if (esc != NULL)
    {
      if (i > run)
        g_string_append_len (out, s + run, i - run);
      g_string_append (out, esc);
      run = i + 1;
    }
  }
  if (len > run)
    g_string_append_len (out, s + run, len - run);
}

static gboolean
gum_xml_has_illegal_control_chars (const gchar * s,
                                   gsize len)
{
  for (gsize i = 0; i < len; i++)
  {
    guchar c = (guchar) s[i];
    if (c < 0x20 && c != '\t' && c != '\n' && c != '\r')
      return TRUE;
    /* XML 1.0 forbids U+FFFE (EF BF BE) and U+FFFF (EF BF BF). */
    if (c == 0xEF && i + 2 < len && (guchar) s[i + 1] == 0xBF &&
        ((guchar) s[i + 2] == 0xBE || (guchar) s[i + 2] == 0xBF))
      return TRUE;
  }
  return FALSE;
}

static gboolean
gum_xml_stringify_scalar (JSContext * ctx,
                          JSValueConst val,
                          gboolean is_attr,
                          GString * out)
{
  size_t len = 0;
  const char * s;

  if (!JS_IsString (val) && !JS_IsNumber (val) && !JS_IsBool (val))
  {
    _gum_quick_throw_literal (ctx, is_attr
        ? "attribute value must be a string, number, or boolean"
        : "XML child must be an element object, string, number, or boolean");
    return FALSE;
  }

  s = JS_ToCStringLen (ctx, &len, val);
  if (s == NULL)
    return FALSE;

  if (!_gum_quick_utf8_validate ((const guint8 *) s, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
  {
    JS_FreeCString (ctx, s);
    _gum_quick_throw_literal (ctx,
        "XML text must be valid UTF-8 without NUL bytes");
    return FALSE;
  }

  if (gum_xml_has_illegal_control_chars (s, len))
  {
    JS_FreeCString (ctx, s);
    _gum_quick_throw_literal (ctx,
        "XML 1.0 text must not contain illegal control characters");
    return FALSE;
  }

  if (is_attr)
    gum_xml_append_escaped_attr (out, s, len);
  else
    gum_xml_append_escaped_text (out, s, len);

  JS_FreeCString (ctx, s);
  return TRUE;
}

static gboolean
gum_xml_stringify_attributes (JSContext * ctx,
                              JSValueConst attrs_val,
                              GString * out)
{
  JSPropertyEnum * props = NULL;
  uint32_t prop_count = 0;

  if (JS_IsUndefined (attrs_val) || JS_IsNull (attrs_val))
    return TRUE;

  if (!gum_xml_is_plain_object (ctx, attrs_val))
  {
    _gum_quick_throw_literal (ctx, "element 'attributes' must be an object");
    return FALSE;
  }

  if (JS_GetOwnPropertyNames (ctx, &props, &prop_count, attrs_val,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
  {
    return FALSE;
  }

  for (uint32_t i = 0; i < prop_count; i++)
  {
    JSValue key_val = JS_AtomToString (ctx, props[i].atom);
    size_t key_len = 0;
    const char * key;
    JSValue val;

    if (JS_IsException (key_val))
      goto fail;

    key = JS_ToCStringLen (ctx, &key_len, key_val);
    JS_FreeValue (ctx, key_val);
    if (key == NULL)
      goto fail;

    if (!gum_xml_is_valid_name (key, key_len))
    {
      gum_quick_throw (ctx, "invalid XML attribute name '%s'", key);
      JS_FreeCString (ctx, key);
      goto fail;
    }

    val = JS_GetProperty (ctx, attrs_val, props[i].atom);
    if (JS_IsException (val))
    {
      JS_FreeCString (ctx, key);
      goto fail;
    }

    if (!JS_IsUndefined (val) && !JS_IsNull (val))
    {
      g_string_append_c (out, ' ');
      g_string_append_len (out, key, key_len);
      g_string_append (out, "=\"");
      if (!gum_xml_stringify_scalar (ctx, val, TRUE, out))
      {
        JS_FreeValue (ctx, val);
        JS_FreeCString (ctx, key);
        goto fail;
      }
      g_string_append_c (out, '"');
    }

    JS_FreeValue (ctx, val);
    JS_FreeCString (ctx, key);
  }

  JS_FreePropertyEnum (ctx, props, prop_count);
  return TRUE;

fail:
  JS_FreePropertyEnum (ctx, props, prop_count);
  return FALSE;
}

static gboolean
gum_xml_stringify_element (JSContext * ctx,
                           JSValueConst node,
                           GumQuickCore * core,
                           const GumXmlStringifyOptions * opts,
                           guint depth,
                           GString * out)
{
  JSValue name_val = JS_UNDEFINED;
  JSValue attrs_val = JS_UNDEFINED;
  JSValue children_val = JS_UNDEFINED;
  GArray * snapshot = NULL;
  const char * name = NULL;
  size_t name_len = 0;
  guint elem_count = 0;
  guint text_count = 0;
  gboolean pretty_children;
  gboolean ok = FALSE;

  if (depth >= opts->max_depth)
  {
    gum_quick_throw (ctx, "maximum XML nesting depth (%u) exceeded",
        opts->max_depth);
    return FALSE;
  }

  if (!gum_xml_is_plain_object (ctx, node))
  {
    _gum_quick_throw_literal (ctx, "XML element must be an object");
    return FALSE;
  }

  name_val = JS_GetPropertyStr (ctx, node, "name");
  if (JS_IsException (name_val))
    goto beach;
  if (!JS_IsString (name_val))
  {
    _gum_quick_throw_literal (ctx, "XML element 'name' must be a string");
    goto beach;
  }

  name = JS_ToCStringLen (ctx, &name_len, name_val);
  if (name == NULL)
    goto beach;
  if (!gum_xml_is_valid_name (name, name_len))
  {
    gum_quick_throw (ctx, "invalid XML element name '%s'", name);
    goto beach;
  }

  attrs_val = JS_GetPropertyStr (ctx, node, "attributes");
  if (JS_IsException (attrs_val))
    goto beach;

  children_val = JS_GetPropertyStr (ctx, node, "children");
  if (JS_IsException (children_val))
    goto beach;

  /* Snapshot children in one pass to avoid Proxy/getter TOCTOU inconsistencies. */
  if (!JS_IsUndefined (children_val) && !JS_IsNull (children_val))
  {
    int64_t child_len64 = 0;
    guint child_len = 0;

    if (!JS_IsArray (children_val))
    {
      _gum_quick_throw_literal (ctx, "element 'children' must be an array");
      goto beach;
    }
    if (JS_GetLength (ctx, children_val, &child_len64) < 0)
      goto beach;
    if (child_len64 > GUM_XML_MAX_CHILDREN)
    {
      gum_quick_throw (ctx, "element 'children' exceeds maximum length (%u)",
          GUM_XML_MAX_CHILDREN);
      goto beach;
    }
    child_len = (guint) child_len64;

    if (child_len > 0)
    {
      snapshot = g_array_sized_new (FALSE, FALSE, sizeof (JSValue),
          MIN (child_len, GUM_XML_SNAPSHOT_PREALLOC));
      for (guint i = 0; i < child_len; i++)
      {
        JSValue child = JS_GetPropertyUint32 (ctx, children_val, i);
        if (JS_IsException (child))
          goto beach;
        if (JS_IsUndefined (child) || JS_IsNull (child))
        {
          JS_FreeValue (ctx, child);
          continue;
        }
        if (gum_xml_is_plain_object (ctx, child))
          elem_count++;
        else
          text_count++;
        g_array_append_val (snapshot, child);
      }
    }
  }

  g_string_append_c (out, '<');
  g_string_append_len (out, name, name_len);
  if (!gum_xml_stringify_attributes (ctx, attrs_val, out))
    goto beach;

  if (snapshot == NULL || snapshot->len == 0)
  {
    if (opts->self_closing)
    {
      g_string_append (out, "/>");
    }
    else
    {
      g_string_append (out, "></");
      g_string_append_len (out, name, name_len);
      g_string_append_c (out, '>');
    }
    ok = TRUE;
    goto beach;
  }

  g_string_append_c (out, '>');

  /* Only indent pure element containers so leaf text and mixed content stay verbatim. */
  pretty_children = (opts->indent_len > 0 && elem_count > 0 && text_count == 0);
  if (pretty_children)
    g_string_append_c (out, '\n');

  for (guint i = 0; i < snapshot->len; i++)
  {
    JSValueConst child = g_array_index (snapshot, JSValue, i);

    if (gum_xml_is_plain_object (ctx, child))
    {
      if (pretty_children)
        gum_xml_append_indent (out, opts, depth + 1);
      if (!gum_xml_stringify_element (ctx, child, core, opts, depth + 1, out))
        goto beach;
      if (pretty_children)
        g_string_append_c (out, '\n');
    }
    else
    {
      if (!gum_xml_stringify_scalar (ctx, child, FALSE, out))
        goto beach;
    }
  }

  if (pretty_children)
    gum_xml_append_indent (out, opts, depth);

  g_string_append (out, "</");
  g_string_append_len (out, name, name_len);
  g_string_append_c (out, '>');
  ok = TRUE;

beach:
  if (snapshot != NULL)
  {
    for (guint i = 0; i < snapshot->len; i++)
      JS_FreeValue (ctx, g_array_index (snapshot, JSValue, i));
    g_array_free (snapshot, TRUE);
  }
  if (name != NULL)
    JS_FreeCString (ctx, name);
  JS_FreeValue (ctx, name_val);
  JS_FreeValue (ctx, attrs_val);
  JS_FreeValue (ctx, children_val);
  return ok;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_stringify)
{
  GumXmlStringifyOptions opts;
  GString * out;
  JSValue res;

  if (args->count < 1)
    return _gum_quick_throw_literal (ctx, "expected an XML element object");

  if (!gum_xml_parse_stringify_options (ctx,
      args->count >= 2 ? args->elements[1] : JS_UNDEFINED, &opts))
  {
    return JS_EXCEPTION;
  }

  out = g_string_sized_new (256);
  if (opts.declaration)
  {
    g_string_append (out, GUM_XML_DECLARATION);
    if (opts.indent_len > 0)
      g_string_append_c (out, '\n');
  }

  if (!gum_xml_stringify_element (ctx, args->elements[0], core, &opts, 0, out))
  {
    g_string_free (out, TRUE);
    return JS_EXCEPTION;
  }

  res = JS_NewStringLen (ctx, out->str, out->len);
  g_string_free (out, TRUE);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_escape)
{
  size_t len = 0;
  const char * text;
  gchar * escaped;
  JSValue res;

  if (args->count < 1 || !JS_IsString (args->elements[0]))
    return _gum_quick_throw_literal (ctx, "expected a string");

  text = JS_ToCStringLen (ctx, &len, args->elements[0]);
  if (text == NULL)
    return JS_EXCEPTION;

  if (len > (gsize) G_MAXSSIZE)
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_literal (ctx, "XML text exceeds maximum size");
  }

  if (!_gum_quick_utf8_validate ((const guint8 *) text, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_literal (ctx,
        "XML text must be valid UTF-8 without NUL bytes");
  }

  if (gum_xml_has_illegal_control_chars (text, len))
  {
    JS_FreeCString (ctx, text);
    return _gum_quick_throw_literal (ctx,
        "XML 1.0 text must not contain illegal control characters");
  }

  escaped = g_markup_escape_text (text, (gssize) len);
  JS_FreeCString (ctx, text);
  res = JS_NewString (ctx, escaped);
  g_free (escaped);
  return res;
}

/* ── Tree Query Helpers (Xml.find / Xml.findAll / Xml.textOf) ──────────── */

static gboolean
gum_xml_element_matches_name (JSContext * ctx,
                              JSValueConst child,
                              const gchar * wanted_name,
                              gsize wanted_len,
                              gboolean * out_matched)
{
  JSValue name_val;
  size_t name_len = 0;
  const char * name;

  *out_matched = FALSE;
  if (!gum_xml_is_plain_object (ctx, child))
    return TRUE;

  name_val = JS_GetPropertyStr (ctx, child, "name");
  if (JS_IsException (name_val))
    return FALSE;

  if (!JS_IsString (name_val))
  {
    JS_FreeValue (ctx, name_val);
    return TRUE;
  }

  if (wanted_name == NULL)
  {
    JS_FreeValue (ctx, name_val);
    *out_matched = TRUE;
    return TRUE;
  }

  name = JS_ToCStringLen (ctx, &name_len, name_val);
  JS_FreeValue (ctx, name_val);
  if (name == NULL)
    return FALSE;

  *out_matched = (name_len == wanted_len &&
      memcmp (name, wanted_name, name_len) == 0);
  JS_FreeCString (ctx, name);
  return TRUE;
}

static JSValue
gum_xml_find_children (JSContext * ctx,
                       GumQuickCore * core,
                       JSValueConst elem,
                       const char * wanted_name,
                       size_t wanted_len,
                       gboolean find_all)
{
  JSValue children_val = JS_UNDEFINED;
  JSValue result = JS_UNDEFINED;
  guint len = 0;
  guint32 out_idx = 0;

  if (find_all)
  {
    result = JS_NewArray (ctx);
    if (JS_IsException (result))
      return JS_EXCEPTION;
  }

  children_val = JS_GetPropertyStr (ctx, elem, "children");
  if (JS_IsException (children_val))
    goto fail;

  if (!JS_IsArray (children_val))
  {
    JS_FreeValue (ctx, children_val);
    return find_all ? result : JS_NULL;
  }

  {
    int64_t len64 = 0;
    if (JS_GetLength (ctx, children_val, &len64) < 0)
      goto fail;
    if (len64 > GUM_XML_MAX_CHILDREN)
    {
      gum_quick_throw (ctx, "element 'children' exceeds maximum length (%u)",
          GUM_XML_MAX_CHILDREN);
      goto fail;
    }
    len = (guint) len64;
  }

  for (guint i = 0; i < len; i++)
  {
    JSValue child = JS_GetPropertyUint32 (ctx, children_val, i);
    gboolean matched = FALSE;

    if (JS_IsException (child))
      goto fail;

    if (!gum_xml_element_matches_name (ctx, child, wanted_name, wanted_len,
        &matched))
    {
      JS_FreeValue (ctx, child);
      goto fail;
    }

    if (matched)
    {
      if (!find_all)
      {
        JS_FreeValue (ctx, children_val);
        return child;
      }
      if (JS_DefinePropertyValueUint32 (ctx, result, out_idx++, child,
          JS_PROP_C_W_E) < 0)
        goto fail;
    }
    else
    {
      JS_FreeValue (ctx, child);
    }
  }

  JS_FreeValue (ctx, children_val);
  return find_all ? result : JS_NULL;

fail:
  JS_FreeValue (ctx, children_val);
  JS_FreeValue (ctx, result);
  return JS_EXCEPTION;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_find)
{
  const char * wanted_name;
  size_t wanted_len = 0;
  JSValue res;

  if (args->count < 2 ||
      !gum_xml_is_plain_object (ctx, args->elements[0]) ||
      !JS_IsString (args->elements[1]))
  {
    return _gum_quick_throw_literal (ctx,
        "expected (elementObject, tagName)");
  }

  wanted_name = JS_ToCStringLen (ctx, &wanted_len, args->elements[1]);
  if (wanted_name == NULL)
    return JS_EXCEPTION;

  res = gum_xml_find_children (ctx, core, args->elements[0], wanted_name,
      wanted_len, FALSE);
  JS_FreeCString (ctx, wanted_name);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_find_all)
{
  const char * wanted_name = NULL;
  size_t wanted_len = 0;
  JSValue res;

  if (args->count < 1 || !gum_xml_is_plain_object (ctx, args->elements[0]))
    return _gum_quick_throw_literal (ctx, "expected (elementObject[, tagName])");

  if (args->count >= 2 &&
      !JS_IsUndefined (args->elements[1]) && !JS_IsNull (args->elements[1]))
  {
    if (!JS_IsString (args->elements[1]))
      return _gum_quick_throw_literal (ctx, "tagName must be a string");
    wanted_name = JS_ToCStringLen (ctx, &wanted_len, args->elements[1]);
    if (wanted_name == NULL)
      return JS_EXCEPTION;
  }

  res = gum_xml_find_children (ctx, core, args->elements[0], wanted_name,
      wanted_len, TRUE);
  if (wanted_name != NULL)
    JS_FreeCString (ctx, wanted_name);
  return res;
}

static gboolean
gum_xml_collect_text (JSContext * ctx,
                      JSValueConst node,
                      GumQuickCore * core,
                      guint depth,
                      guint max_depth,
                      GString * out)
{
  JSValue children_val;
  guint len = 0;

  if (depth >= max_depth)
  {
    gum_quick_throw (ctx, "maximum XML nesting depth (%u) exceeded",
        max_depth);
    return FALSE;
  }

  if (JS_IsString (node) || JS_IsNumber (node) || JS_IsBool (node))
  {
    size_t len_bytes = 0;
    const char * s = JS_ToCStringLen (ctx, &len_bytes, node);
    if (s == NULL)
      return FALSE;
    g_string_append_len (out, s, len_bytes);
    JS_FreeCString (ctx, s);
    return TRUE;
  }

  if (!gum_xml_is_plain_object (ctx, node))
    return TRUE;

  children_val = JS_GetPropertyStr (ctx, node, "children");
  if (JS_IsException (children_val))
    return FALSE;

  if (!JS_IsArray (children_val))
  {
    JS_FreeValue (ctx, children_val);
    return TRUE;
  }

  {
    int64_t len64 = 0;
    if (JS_GetLength (ctx, children_val, &len64) < 0)
    {
      JS_FreeValue (ctx, children_val);
      return FALSE;
    }
    if (len64 > GUM_XML_MAX_CHILDREN)
    {
      JS_FreeValue (ctx, children_val);
      gum_quick_throw (ctx, "element 'children' exceeds maximum length (%u)",
          GUM_XML_MAX_CHILDREN);
      return FALSE;
    }
    len = (guint) len64;
  }

  for (guint i = 0; i < len; i++)
  {
    JSValue child = JS_GetPropertyUint32 (ctx, children_val, i);
    if (JS_IsException (child))
    {
      JS_FreeValue (ctx, children_val);
      return FALSE;
    }

    if (!gum_xml_collect_text (ctx, child, core, depth + 1, max_depth, out))
    {
      JS_FreeValue (ctx, child);
      JS_FreeValue (ctx, children_val);
      return FALSE;
    }

    JS_FreeValue (ctx, child);
  }

  JS_FreeValue (ctx, children_val);
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_xml_text_of)
{
  guint max_depth = GUM_XML_DEFAULT_MAX_DEPTH;
  GString * out;
  JSValue res;

  if (args->count < 1 ||
      (!JS_IsString (args->elements[0]) &&
          !JS_IsNumber (args->elements[0]) &&
          !JS_IsBool (args->elements[0]) &&
          !gum_xml_is_plain_object (ctx, args->elements[0])))
  {
    return _gum_quick_throw_literal (ctx,
        "expected an XML element object or primitive value");
  }

  if (args->count >= 2 &&
      !JS_IsUndefined (args->elements[1]) && !JS_IsNull (args->elements[1]))
  {
    if (!gum_xml_is_plain_object (ctx, args->elements[1]))
      return _gum_quick_throw_literal (ctx, "options must be an object");
    if (!gum_xml_read_max_depth_opt (ctx, args->elements[1], &max_depth))
      return JS_EXCEPTION;
  }

  out = g_string_new (NULL);
  if (!gum_xml_collect_text (ctx, args->elements[0], core, 0, max_depth, out))
  {
    g_string_free (out, TRUE);
    return JS_EXCEPTION;
  }

  res = JS_NewStringLen (ctx, out->str, out->len);
  g_string_free (out, TRUE);
  return res;
}
