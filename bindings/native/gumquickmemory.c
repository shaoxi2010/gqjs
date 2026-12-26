/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickmemory.h"

#include "gumquickmacros.h"

#include <string.h>

GUMJS_DECLARE_FUNCTION (gumjs_memory_alloc)
GUMJS_DECLARE_FUNCTION (gumjs_memory_copy)
GUMJS_DECLARE_FUNCTION (gumjs_memory_alloc_utf8_string)
GUMJS_DECLARE_FUNCTION (gumjs_memory_alloc_utf16_string)

static const JSCFunctionListEntry gumjs_memory_entries[] =
{
  JS_CFUNC_DEF ("alloc", 1, gumjs_memory_alloc),
  JS_CFUNC_DEF ("copy", 3, gumjs_memory_copy),
  JS_CFUNC_DEF ("allocUtf8String", 1, gumjs_memory_alloc_utf8_string),
  JS_CFUNC_DEF ("allocUtf16String", 1, gumjs_memory_alloc_utf16_string),
};

void
_gum_quick_memory_init (GumQuickMemory * self,
                        JSValue ns,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue obj;

  self->core = core;

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_memory_entries,
      G_N_ELEMENTS (gumjs_memory_entries));
  JS_DefinePropertyValueStr (ctx, ns, "Memory", obj, JS_PROP_C_W_E);
}

void
_gum_quick_memory_dispose (GumQuickMemory * self)
{
  (void) self;
}

void
_gum_quick_memory_finalize (GumQuickMemory * self)
{
  (void) self;
}

GUMJS_DEFINE_FUNCTION (gumjs_memory_alloc)
{
  gsize size;
  gpointer buf;

  if (!_gum_quick_args_parse (args, "Z", &size))
    return JS_EXCEPTION;

  if (size == 0 || size > 0x7fffffff)
    return _gum_quick_throw_literal (ctx, "invalid size");

  buf = g_try_malloc0 (size);
  if (buf == NULL)
    return _gum_quick_throw_literal (ctx, "out of memory");

  return _gum_quick_native_resource_new (ctx, buf, g_free, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_memory_copy)
{
  gpointer destination, source;
  gsize size;

  if (!_gum_quick_args_parse (args, "ppZ", &destination, &source, &size))
    return JS_EXCEPTION;

  if (size == 0)
    return JS_UNDEFINED;
  if (size > 0x7fffffff)
    return _gum_quick_throw_literal (ctx, "invalid size");
  if (destination == NULL || source == NULL)
    return _gum_quick_throw_literal (ctx, "invalid null pointer");

  memmove (destination, source, size);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_memory_alloc_utf8_string)
{
  const gchar * str;

  if (!_gum_quick_args_parse (args, "s", &str))
    return JS_EXCEPTION;

  return _gum_quick_native_resource_new (ctx, g_strdup (str), g_free, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_memory_alloc_utf16_string)
{
  const gchar * str;
  gunichar2 * str_utf16;
  GError * error = NULL;

  if (!_gum_quick_args_parse (args, "s", &str))
    return JS_EXCEPTION;

  str_utf16 = g_utf8_to_utf16 (str, -1, NULL, NULL, &error);
  if (str_utf16 == NULL)
    return _gum_quick_throw_error (ctx, &error);

  return _gum_quick_native_resource_new (ctx, str_utf16, g_free, core);
}
