/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <string.h>

#define GUM_KEY_FILE_MAX_INT_LIST (1024U * 1024U)
#define GUM_KEY_FILE_MAX_SAFE_INT ((gint64) 9007199254740991LL)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_key_file_construct)
GUMJS_DECLARE_FINALIZER (gumjs_key_file_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_load_from_file)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_load_from_data)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_to_data)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_start_group)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_groups)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_keys)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_has_group)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_has_key)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_remove_group)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_remove_key)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_remove_comment)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_list_separator)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_value)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_string)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_locale_string)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_integer)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_double)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_boolean)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_string_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_integer_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_double_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_boolean_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_get_comment)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_value)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_string)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_locale_string)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_integer)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_double)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_boolean)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_string_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_integer_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_double_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_boolean_list)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_set_comment)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_save_sync)
GUMJS_DECLARE_FUNCTION (gumjs_key_file_save)

static JSValue gum_quick_key_file_save_finish (GumQuickPromise * promise,
    JSContext * ctx, GObject * source, GAsyncResult * result, gpointer op_data);

static const JSClassDef gumjs_key_file_def =
{
  .class_name = "KeyFile",
  .finalizer = gumjs_key_file_finalize,
};

static const JSCFunctionListEntry gumjs_key_file_entries[] =
{
  JS_CFUNC_DEF ("loadFromFile", 1, gumjs_key_file_load_from_file),
  JS_CFUNC_DEF ("loadFromData", 1, gumjs_key_file_load_from_data),
  JS_CFUNC_DEF ("toData", 0, gumjs_key_file_to_data),
  JS_CFUNC_DEF ("getStartGroup", 0, gumjs_key_file_get_start_group),
  JS_CFUNC_DEF ("getGroups", 0, gumjs_key_file_get_groups),
  JS_CFUNC_DEF ("getKeys", 1, gumjs_key_file_get_keys),
  JS_CFUNC_DEF ("hasGroup", 1, gumjs_key_file_has_group),
  JS_CFUNC_DEF ("hasKey", 2, gumjs_key_file_has_key),
  JS_CFUNC_DEF ("removeGroup", 1, gumjs_key_file_remove_group),
  JS_CFUNC_DEF ("removeKey", 2, gumjs_key_file_remove_key),
  JS_CFUNC_DEF ("removeComment", 0, gumjs_key_file_remove_comment),
  JS_CFUNC_DEF ("setListSeparator", 1, gumjs_key_file_set_list_separator),
  JS_CFUNC_DEF ("getValue", 2, gumjs_key_file_get_value),
  JS_CFUNC_DEF ("getString", 2, gumjs_key_file_get_string),
  JS_CFUNC_DEF ("getLocaleString", 2, gumjs_key_file_get_locale_string),
  JS_CFUNC_DEF ("getInteger", 2, gumjs_key_file_get_integer),
  JS_CFUNC_DEF ("getDouble", 2, gumjs_key_file_get_double),
  JS_CFUNC_DEF ("getBoolean", 2, gumjs_key_file_get_boolean),
  JS_CFUNC_DEF ("getStringList", 2, gumjs_key_file_get_string_list),
  JS_CFUNC_DEF ("getIntegerList", 2, gumjs_key_file_get_integer_list),
  JS_CFUNC_DEF ("getDoubleList", 2, gumjs_key_file_get_double_list),
  JS_CFUNC_DEF ("getBooleanList", 2, gumjs_key_file_get_boolean_list),
  JS_CFUNC_DEF ("getComment", 0, gumjs_key_file_get_comment),
  JS_CFUNC_DEF ("setValue", 3, gumjs_key_file_set_value),
  JS_CFUNC_DEF ("setString", 3, gumjs_key_file_set_string),
  JS_CFUNC_DEF ("setLocaleString", 4, gumjs_key_file_set_locale_string),
  JS_CFUNC_DEF ("setInteger", 3, gumjs_key_file_set_integer),
  JS_CFUNC_DEF ("setDouble", 3, gumjs_key_file_set_double),
  JS_CFUNC_DEF ("setBoolean", 3, gumjs_key_file_set_boolean),
  JS_CFUNC_DEF ("setStringList", 3, gumjs_key_file_set_string_list),
  JS_CFUNC_DEF ("setIntegerList", 3, gumjs_key_file_set_integer_list),
  JS_CFUNC_DEF ("setDoubleList", 3, gumjs_key_file_set_double_list),
  JS_CFUNC_DEF ("setBooleanList", 3, gumjs_key_file_set_boolean_list),
  JS_CFUNC_DEF ("setComment", 3, gumjs_key_file_set_comment),
  JS_CFUNC_DEF ("saveSync", 1, gumjs_key_file_save_sync),
  JS_CFUNC_DEF ("save", 1, gumjs_key_file_save),
};

void
_gum_quick_key_file_init (GumQuickGlib * self,
                          JSValue ns,
                          GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  _gum_quick_create_class (ctx, &gumjs_key_file_def, core,
      &self->key_file_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_key_file_construct,
      gumjs_key_file_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_key_file_entries,
      G_N_ELEMENTS (gumjs_key_file_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_key_file_def.class_name, ctor,
      JS_PROP_C_W_E);
}

static GumQuickGlib *
gumjs_get_glib_module (GumQuickCore * core)
{
  return _gum_quick_core_get_module_data (core, "glib");
}

static gboolean
gum_key_file_get (JSContext * ctx,
                  JSValueConst val,
                  GumQuickCore * core,
                  GKeyFile ** kf)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_glib_module (core)->key_file_class, core, (gpointer *) kf);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_key_file_construct)
{
  JSValue wrapper = _gum_quick_create_instance (ctx, new_target,
      gumjs_get_glib_module (core)->key_file_class, core);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  JS_SetOpaque (wrapper, g_key_file_new ());
  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_key_file_finalize)
{
  GKeyFile * kf = JS_GetOpaque (val, JS_GetClassID (val));
  if (kf != NULL)
    g_key_file_unref (kf);
}

static gboolean
gum_key_file_parse_load_flags (GumQuickCall * call,
                               JSValueConst opts_val,
                               GKeyFileFlags * out_flags)
{
  gboolean keep_comments = TRUE;
  gboolean keep_translations = TRUE;
  GKeyFileFlags flags = G_KEY_FILE_NONE;

  if (!gum_quick_call_opt_bool (call, opts_val, "keepComments",
          &keep_comments) ||
      !gum_quick_call_opt_bool (call, opts_val, "keepTranslations",
          &keep_translations))
    return FALSE;

  if (keep_comments)
    flags |= G_KEY_FILE_KEEP_COMMENTS;
  if (keep_translations)
    flags |= G_KEY_FILE_KEEP_TRANSLATIONS;

  *out_flags = flags;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_load_from_file)
{
  GKeyFile * self;
  const gchar * path;
  JSValue opts_val = JS_NULL;
  GKeyFileFlags flags = G_KEY_FILE_NONE;
  GError * error = NULL;

  GUMJS_MAKE_CALL (call);

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|O?", &path, &opts_val))
    return JS_EXCEPTION;
  if (!gum_key_file_parse_load_flags (call, opts_val, &flags))
    return JS_EXCEPTION;
  if (!g_key_file_load_from_file (self, path, flags, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_load_from_data)
{
  GKeyFile * self;
  const gchar * data;
  JSValue opts_val = JS_NULL;
  GKeyFileFlags flags = G_KEY_FILE_NONE;
  GError * error = NULL;

  GUMJS_MAKE_CALL (call);

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|O?", &data, &opts_val))
    return JS_EXCEPTION;
  if (!gum_key_file_parse_load_flags (call, opts_val, &flags))
    return JS_EXCEPTION;
  if (!g_key_file_load_from_data (self, data, (gsize) -1, flags, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_to_data)
{
  GKeyFile * self;
  gsize len = 0;
  GError * error = NULL;
  gchar * raw;
  JSValue res;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  raw = g_key_file_to_data (self, &len, &error);
  if (raw == NULL)
    return gum_quick_throw_error (ctx, &error);
  res = JS_NewStringLen (ctx, raw, len);
  g_free (raw);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_start_group)
{
  GKeyFile * self;
  gchar * group;
  JSValue res;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  group = g_key_file_get_start_group (self);
  if (group == NULL)
    return JS_NULL;
  res = JS_NewString (ctx, group);
  g_free (group);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_groups)
{
  GKeyFile * self;
  gsize len = 0;
  gchar ** groups;
  JSValue res;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  groups = g_key_file_get_groups (self, &len);
  res = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) groups, (gssize) len);
  g_strfreev (groups);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_keys)
{
  GKeyFile * self;
  const gchar * group;
  gsize len = 0;
  GError * error = NULL;
  gchar ** keys;
  JSValue res;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &group))
    return JS_EXCEPTION;
  keys = g_key_file_get_keys (self, group, &len, &error);
  if (keys == NULL)
    return gum_quick_throw_error (ctx, &error);
  res = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) keys, (gssize) len);
  g_strfreev (keys);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_has_group)
{
  GKeyFile * self;
  const gchar * group;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &group))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_key_file_has_group (self, group));
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_has_key)
{
  GKeyFile * self;
  const gchar * group, * key;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss", &group, &key))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_key_file_has_key (self, group, key, NULL));
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_remove_group)
{
  GKeyFile * self;
  const gchar * group;
  GError * error = NULL;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &group))
    return JS_EXCEPTION;
  if (!g_key_file_remove_group (self, group, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_remove_key)
{
  GKeyFile * self;
  const gchar * group, * key;
  GError * error = NULL;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss", &group, &key))
    return JS_EXCEPTION;
  if (!g_key_file_remove_key (self, group, key, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

/* Match GLib g_key_file_is_group_name / g_key_file_is_key_name to avoid g_return_if_fail. */
static gboolean
gum_key_file_validate_group (JSContext * ctx,
                             const gchar * group)
{
  gsize len = strlen (group);

  if (len == 0 || !_gum_quick_utf8_validate ((const guint8 *) group, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
    goto invalid;

  for (gsize i = 0; i < len; i++)
  {
    guchar c = (guchar) group[i];
    if (c < 0x20 || c == 0x7F || c == '[' || c == ']')
      goto invalid;
  }
  return TRUE;

invalid:
  gum_quick_throw (ctx, "invalid KeyFile group name '%s'", group);
  return FALSE;
}

static gboolean
gum_key_file_validate_key (JSContext * ctx,
                           const gchar * key)
{
  gsize len = strlen (key);
  const gchar * p = key;

  if (len == 0 || key[0] == ' ' || key[0] == '\t' || key[0] == '#' ||
      key[len - 1] == ' ' || key[len - 1] == '\t' ||
      !_gum_quick_utf8_validate ((const guint8 *) key, len,
          GUM_UTF8_VALIDATE_NO_NUL, NULL))
    goto invalid;

  while (*p != '\0' && *p != '[')
  {
    guchar c = (guchar) *p;
    if (c < 0x20 || c == 0x7F || c == '=' || c == ']')
      goto invalid;
    p++;
  }
  if (p == key)
    goto invalid;
  if (*p == '[')
  {
    /* GLib rejects trailing whitespace right before '[locale]'. */
    if (p[-1] == ' ' || p[-1] == '\t')
      goto invalid;
    p++;
    if (*p == '\0' || *p == ']')
      goto invalid;
    while (*p != '\0' && *p != ']')
    {
      guchar c = (guchar) *p;
      if (c < 0x20 || c == 0x7F || c == '[' || c == '=')
        goto invalid;
      p++;
    }
    if (*p != ']' || p[1] != '\0')
      goto invalid;
  }
  return TRUE;

invalid:
  gum_quick_throw (ctx, "invalid KeyFile key name '%s'", key);
  return FALSE;
}

static gboolean
gum_key_file_validate_locale (JSContext * ctx,
                              const gchar * locale)
{
  gsize len = strlen (locale);

  if (len == 0 || !_gum_quick_utf8_validate ((const guint8 *) locale, len,
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
    goto invalid;

  for (gsize i = 0; i < len; i++)
  {
    guchar c = (guchar) locale[i];
    if (c < 0x20 || c == 0x7F || c == '[' || c == ']' || c == '=')
      goto invalid;
  }
  return TRUE;

invalid:
  gum_quick_throw (ctx, "invalid KeyFile locale '%s'", locale);
  return FALSE;
}

static JSValue
gum_key_file_handle_error (JSContext * ctx,
                           GError ** error,
                           JSValueConst def_val)
{
  if (!JS_IsUninitialized (def_val) && *error != NULL &&
      (g_error_matches (*error, G_KEY_FILE_ERROR,
          G_KEY_FILE_ERROR_GROUP_NOT_FOUND) ||
       g_error_matches (*error, G_KEY_FILE_ERROR,
          G_KEY_FILE_ERROR_KEY_NOT_FOUND)))
  {
    g_clear_error (error);
    return JS_DupValue (ctx, def_val);
  }
  return gum_quick_throw_error (ctx, error);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_string)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gchar * val;
  JSValue res;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_string (self, group, key, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  res = JS_NewString (ctx, val != NULL ? val : "");
  g_free (val);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_integer)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gint64 val;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_int64 (self, group, key, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  if (val < -GUM_KEY_FILE_MAX_SAFE_INT || val > GUM_KEY_FILE_MAX_SAFE_INT)
    return JS_NewBigInt64 (ctx, val);
  return JS_NewInt64 (ctx, val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_double)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gdouble val;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_double (self, group, key, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  return JS_NewFloat64 (ctx, val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_boolean)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gboolean val;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_boolean (self, group, key, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  return JS_NewBool (ctx, val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_string_list)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  gsize len = 0;
  GError * error = NULL;
  gchar ** list;
  JSValue res;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  list = g_key_file_get_string_list (self, group, key, &len, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  res = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) list, (gssize) len);
  g_strfreev (list);
  return res;
}

typedef enum
{
  GUM_KF_LIST_INT,
  GUM_KF_LIST_DOUBLE,
  GUM_KF_LIST_BOOL,
} GumKeyFileListKind;

static JSValue
gum_key_file_get_typed_list (JSContext * ctx,
                             JSValueConst this_val,
                             GumQuickArgs * args,
                             GumQuickCore * core,
                             GumKeyFileListKind kind)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  gsize len = 0;
  GError * error = NULL;
  gpointer raw = NULL;
  JSValue arr;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  switch (kind)
  {
    case GUM_KF_LIST_INT:
      raw = g_key_file_get_integer_list (self, group, key, &len, &error);
      break;
    case GUM_KF_LIST_DOUBLE:
      raw = g_key_file_get_double_list (self, group, key, &len, &error);
      break;
    case GUM_KF_LIST_BOOL:
      raw = g_key_file_get_boolean_list (self, group, key, &len, &error);
      break;
  }

  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);

  arr = JS_NewArray (ctx);
  if (JS_IsException (arr))
  {
    g_free (raw);
    return JS_EXCEPTION;
  }

  for (gsize i = 0; i < len; i++)
  {
    JSValue elem;
    switch (kind)
    {
      case GUM_KF_LIST_INT:
        elem = JS_NewInt32 (ctx, ((gint *) raw)[i]);
        break;
      case GUM_KF_LIST_DOUBLE:
        elem = JS_NewFloat64 (ctx, ((gdouble *) raw)[i]);
        break;
      case GUM_KF_LIST_BOOL:
      default:
        elem = JS_NewBool (ctx, ((gboolean *) raw)[i]);
        break;
    }
    if (JS_DefinePropertyValueUint32 (ctx, arr, (uint32_t) i, elem,
        JS_PROP_C_W_E) < 0)
    {
      g_free (raw);
      JS_FreeValue (ctx, arr);
      return JS_EXCEPTION;
    }
  }

  g_free (raw);
  return arr;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_integer_list)
{
  return gum_key_file_get_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_INT);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_value)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gchar * val;
  JSValue res;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|v", &group, &key, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_value (self, group, key, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  res = JS_NewString (ctx, val != NULL ? val : "");
  g_free (val);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_locale_string)
{
  GKeyFile * self;
  const gchar * group, * key;
  const gchar * locale = NULL;
  JSValue def_val = JS_UNINITIALIZED;
  GError * error = NULL;
  gchar * val;
  JSValue res;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ss|s?v", &group, &key, &locale, &def_val))
    return JS_EXCEPTION;

  val = g_key_file_get_locale_string (self, group, key, locale, &error);
  if (error != NULL)
    return gum_key_file_handle_error (ctx, &error, def_val);
  res = JS_NewString (ctx, val != NULL ? val : "");
  g_free (val);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_double_list)
{
  return gum_key_file_get_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_DOUBLE);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_boolean_list)
{
  return gum_key_file_get_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_BOOL);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_remove_comment)
{
  GKeyFile * self;
  const gchar * group = NULL, * key = NULL;
  GError * error = NULL;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|s?s?", &group, &key))
    return JS_EXCEPTION;
  if (group == NULL && key != NULL)
    return _gum_quick_throw_literal (ctx, "key requires a group name");

  if (!g_key_file_remove_comment (self, group, key, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_list_separator)
{
  GKeyFile * self;
  const gchar * sep;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &sep))
    return JS_EXCEPTION;
  if (strlen (sep) != 1 || (guchar) sep[0] < 0x20 || (guchar) sep[0] >= 0x7F ||
      sep[0] == '=')
    return _gum_quick_throw_literal (ctx,
        "list separator must be a single printable ASCII character (excluding '=')");
  g_key_file_set_list_separator (self, sep[0]);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_get_comment)
{
  GKeyFile * self;
  const gchar * group = NULL, * key = NULL;
  GError * error = NULL;
  gchar * comment;
  JSValue res;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|s?s?", &group, &key))
    return JS_EXCEPTION;
  if (group == NULL && key != NULL)
    return _gum_quick_throw_literal (ctx, "key requires a group name");

  comment = g_key_file_get_comment (self, group, key, &error);
  if (error != NULL)
    return gum_quick_throw_error (ctx, &error);
  if (comment == NULL)
    return JS_NULL;

  res = JS_NewString (ctx, comment);
  g_free (comment);
  return res;
}

static gboolean
gum_key_file_validate_utf8_text (JSContext * ctx,
                                 const gchar * text,
                                 const gchar * what)
{
  if (!_gum_quick_utf8_validate ((const guint8 *) text, strlen (text),
      GUM_UTF8_VALIDATE_NO_NUL, NULL))
  {
    gum_quick_throw (ctx, "invalid UTF-8 in KeyFile %s", what);
    return FALSE;
  }
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_string)
{
  GKeyFile * self;
  const gchar * group, * key, * val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "sss", &group, &key, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key) ||
      !gum_key_file_validate_utf8_text (ctx, val, "string"))
    return JS_EXCEPTION;
  g_key_file_set_string (self, group, key, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_integer)
{
  GKeyFile * self;
  const gchar * group, * key;
  gint64 val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssq", &group, &key, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key))
    return JS_EXCEPTION;
  g_key_file_set_int64 (self, group, key, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_double)
{
  GKeyFile * self;
  const gchar * group, * key;
  gdouble val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssn", &group, &key, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key))
    return JS_EXCEPTION;
  g_key_file_set_double (self, group, key, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_boolean)
{
  GKeyFile * self;
  const gchar * group, * key;
  gboolean val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "sst", &group, &key, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key))
    return JS_EXCEPTION;
  g_key_file_set_boolean (self, group, key, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_string_list)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue arr_val;
  guint len = 0;
  gchar ** list = NULL;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssA", &group, &key, &arr_val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key))
    return JS_EXCEPTION;
  if (!_gum_quick_js_array_to_strv (ctx, arr_val, core, TRUE, NULL, &list, &len))
    return JS_EXCEPTION;

  g_key_file_set_string_list (self, group, key,
      (const gchar * const *) list, len);
  g_strfreev (list);
  return JS_DupValue (ctx, this_val);
}

static gboolean
gum_key_file_prepare_set_list (JSContext * ctx,
                               JSValueConst this_val,
                               GumQuickArgs * args,
                               GumQuickCore * core,
                               GKeyFile ** out_self,
                               const gchar ** out_group,
                               const gchar ** out_key,
                               JSValue * out_arr,
                               guint * out_len)
{
  if (!gum_key_file_get (ctx, this_val, core, out_self))
    return FALSE;
  if (!_gum_quick_args_parse (args, "ssA", out_group, out_key, out_arr))
    return FALSE;
  if (!gum_key_file_validate_group (ctx, *out_group) ||
      !gum_key_file_validate_key (ctx, *out_key))
    return FALSE;
  {
    int64_t len64 = 0;
    if (JS_GetLength (ctx, *out_arr, &len64) < 0)
      return FALSE;
    if (len64 > GUM_KEY_FILE_MAX_INT_LIST)
    {
      _gum_quick_throw_literal (ctx, "array too large");
      return FALSE;
    }
    *out_len = (guint) len64;
  }
  return TRUE;
}

static JSValue
gum_key_file_set_typed_list (JSContext * ctx,
                             JSValueConst this_val,
                             GumQuickArgs * args,
                             GumQuickCore * core,
                             GumKeyFileListKind kind)
{
  GKeyFile * self;
  const gchar * group, * key;
  JSValue arr_val;
  guint len = 0;
  gsize elem_size;
  gpointer list;

  if (!gum_key_file_prepare_set_list (ctx, this_val, args, core, &self,
      &group, &key, &arr_val, &len))
    return JS_EXCEPTION;

  elem_size = (kind == GUM_KF_LIST_INT) ? sizeof (gint)
      : (kind == GUM_KF_LIST_DOUBLE) ? sizeof (gdouble) : sizeof (gboolean);
  list = g_malloc0 ((len > 0 ? len : 1) * elem_size);

  for (guint i = 0; i < len; i++)
  {
    JSValue item = JS_GetPropertyUint32 (ctx, arr_val, i);
    gboolean ok = FALSE;

    if (JS_IsException (item))
    {
      g_free (list);
      return JS_EXCEPTION;
    }

    switch (kind)
    {
      case GUM_KF_LIST_INT:
        ok = _gum_quick_int_get (ctx, item, &((gint *) list)[i]);
        break;
      case GUM_KF_LIST_DOUBLE:
        ok = _gum_quick_float64_get (ctx, item, &((gdouble *) list)[i]);
        break;
      case GUM_KF_LIST_BOOL:
        ok = _gum_quick_boolean_get (ctx, item, &((gboolean *) list)[i]);
        break;
    }
    JS_FreeValue (ctx, item);
    if (!ok)
    {
      g_free (list);
      return JS_EXCEPTION;
    }
  }

  switch (kind)
  {
    case GUM_KF_LIST_INT:
      g_key_file_set_integer_list (self, group, key, list, len);
      break;
    case GUM_KF_LIST_DOUBLE:
      g_key_file_set_double_list (self, group, key, list, len);
      break;
    case GUM_KF_LIST_BOOL:
      g_key_file_set_boolean_list (self, group, key, list, len);
      break;
  }

  g_free (list);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_integer_list)
{
  return gum_key_file_set_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_INT);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_value)
{
  GKeyFile * self;
  const gchar * group, * key, * val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "sss", &group, &key, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key) ||
      !gum_key_file_validate_utf8_text (ctx, val, "value"))
    return JS_EXCEPTION;
  /* Prevent INI group/key injection via raw unescaped newlines. */
  if (strpbrk (val, "\r\n") != NULL)
    return _gum_quick_throw_literal (ctx,
        "KeyFile raw value must not contain CR or LF characters");
  g_key_file_set_value (self, group, key, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_locale_string)
{
  GKeyFile * self;
  const gchar * group, * key, * locale, * val;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssss", &group, &key, &locale, &val))
    return JS_EXCEPTION;
  if (!gum_key_file_validate_group (ctx, group) ||
      !gum_key_file_validate_key (ctx, key) ||
      !gum_key_file_validate_locale (ctx, locale) ||
      !gum_key_file_validate_utf8_text (ctx, val, "locale string"))
    return JS_EXCEPTION;
  if (strchr (key, '[') != NULL)
    return gum_quick_throw (ctx,
        "key '%s' must not already contain a '[locale]' suffix", key);
  g_key_file_set_locale_string (self, group, key, locale, val);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_double_list)
{
  return gum_key_file_set_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_DOUBLE);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_boolean_list)
{
  return gum_key_file_set_typed_list (ctx, this_val, args, core,
      GUM_KF_LIST_BOOL);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_set_comment)
{
  GKeyFile * self;
  const gchar * group, * key, * comment;
  GError * error = NULL;

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s?s?s", &group, &key, &comment))
    return JS_EXCEPTION;
  if (group == NULL && key != NULL)
    return _gum_quick_throw_literal (ctx, "key requires a group name");
  if (!gum_key_file_validate_utf8_text (ctx, comment, "comment"))
    return JS_EXCEPTION;

  if (!g_key_file_set_comment (self, group, key, comment, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_key_file_save_sync)
{
  GKeyFile * self;
  const gchar * path;
  GError * error = NULL;
  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  if (!g_key_file_save_to_file (self, path, &error))
    return gum_quick_throw_error (ctx, &error);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_key_file_save)
{
  GKeyFile * self;
  const gchar * path;
  JSValue options_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  gboolean make_backup = FALSE;
  gboolean is_private = FALSE;
  GFileCreateFlags create_flags = G_FILE_CREATE_REPLACE_DESTINATION;
  gsize len = 0;
  GError * error = NULL;
  gchar * raw;
  GBytes * bytes;
  GCancellable * cancellable = NULL;
  gpointer gio_data = NULL;
  JSValue promise;
  GFile * file;

  GUMJS_MAKE_CALL (call);

  if (!gum_key_file_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "s|v", &path, &options_val))
    return JS_EXCEPTION;
  if (!gum_quick_call_parse_options (call, options_val, &plain_opts))
    return JS_EXCEPTION;
  if (!gum_quick_call_opt_bool (call, plain_opts, "makeBackup", &make_backup) ||
      !gum_quick_call_opt_bool (call, plain_opts, "private", &is_private))
    return JS_EXCEPTION;
  if (is_private)
    create_flags |= G_FILE_CREATE_PRIVATE;

  raw = g_key_file_to_data (self, &len, &error);
  if (raw == NULL)
    return gum_quick_throw_error (ctx, &error);

  promise = gum_quick_call_new_gio_promise (call, NULL,
      gum_quick_key_file_save_finish, NULL, NULL, NULL,
      &cancellable, &gio_data);
  if (gio_data == NULL)
  {
    g_free (raw);
    return promise;
  }

  bytes = g_bytes_new_take (raw, len);
  file = g_file_new_for_path (path);
  g_file_replace_contents_bytes_async (file, bytes, NULL, make_backup,
      create_flags, cancellable, gum_quick_promise_gio_callback, gio_data);
  g_object_unref (file);
  g_bytes_unref (bytes);

  return promise;
}

static JSValue
gum_quick_key_file_save_finish (GumQuickPromise * promise,
                                JSContext * ctx,
                                GObject * source,
                                GAsyncResult * result,
                                gpointer op_data)
{
  GError * error = NULL;

  (void) promise;
  (void) op_data;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    return gum_quick_throw_error (ctx, &error);

  return JS_UNDEFINED;
}
