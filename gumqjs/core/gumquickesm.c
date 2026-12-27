/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickesm.h"

#include "gumdefs.h"
#include "gumquick-runtime.h"
#include "gumquickvm-priv.h"

#include <stdlib.h>
#include <string.h>

/* quickjs-ng v0.9.0 BC_VERSION */
#define GUM_QUICKJS_BYTECODE_MAGIC 19
#define GUM_QUICK_RUNTIME_PREFIX "/gumqjs/runtime"
#define GUM_QUICK_RUNTIME_ENTRYPOINT "entrypoint.js"

static GResource * gum_quick_get_runtime_resource (void);
static char * gum_normalize_module_name (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_load_module (JSContext * ctx,
    const char * module_name, void * opaque);
static JSValue gum_compile_module (JSContext * ctx, const GumESAsset * asset);

gchar *
_gum_quick_strip_shebang (const gchar * source)
{
  gchar * stripped;

  if (source == NULL || source[0] != '#' || source[1] != '!')
    return NULL;

  /* Replace '#!' with '//' in a copy to preserve 1-based lines and columns. */
  stripped = g_strdup (source);
  stripped[0] = '/';
  stripped[1] = '/';
  return stripped;
}

static GResource *
gum_quick_get_runtime_resource (void)
{
  static gsize registered = 0;

  /* Explicit lazy registration ensures static libs never lose constructors. */
  if (g_once_init_enter (&registered))
  {
    gum_quick_runtime_register_resource ();
    g_once_init_leave (&registered, 1);
  }

  return gum_quick_runtime_get_resource ();
}

GumESProgram *
gum_es_program_new_runtime (JSContext * ctx)
{
  GumESProgram * program;
  GResource * resource;
  gchar ** children;

  program = g_slice_new0 (GumESProgram);
  program->es_assets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) gum_es_asset_unref);

  resource = gum_quick_get_runtime_resource ();
  children = g_resource_enumerate_children (resource, GUM_QUICK_RUNTIME_PREFIX,
      G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);

  if (children != NULL)
  {
    for (gsize i = 0; children[i] != NULL; i++)
    {
      gchar * path = g_strconcat (GUM_QUICK_RUNTIME_PREFIX "/",
          children[i], NULL);
      GBytes * bytes = g_resource_lookup_data (resource, path,
          G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);

      if (bytes != NULL)
      {
        gsize data_size = 0;
        const guint8 * raw = g_bytes_get_data (bytes, &data_size);
        gchar * copy = g_malloc (data_size + 1);
        GumESAsset * asset;

        if (data_size > 0)
          memcpy (copy, raw, data_size);
        copy[data_size] = '\0';
        g_bytes_unref (bytes);

        asset = gum_es_asset_new (path, copy, data_size, g_free);
        if (g_strcmp0 (children[i], GUM_QUICK_RUNTIME_ENTRYPOINT) == 0)
          program->runtime = gum_es_asset_ref (asset);

        g_hash_table_insert (program->es_assets, path, asset);
      }
      else
      {
        g_free (path);
      }
    }

    g_strfreev (children);
  }

  JS_SetModuleLoaderFunc (JS_GetRuntime (ctx),
      gum_normalize_module_name,
      gum_load_module,
      program);

  return program;
}

void
gum_es_program_free (GumESProgram * program)
{
  if (program == NULL)
    return;

  g_clear_pointer (&program->runtime, gum_es_asset_unref);
  g_clear_pointer (&program->es_assets, g_hash_table_unref);
  g_slice_free (GumESProgram, program);
}

gboolean
gum_es_program_load_runtime (GumESProgram * self,
                             JSContext * ctx,
                             GError ** error)
{
  JSValue entrypoint, promise;
  JSRuntime * rt;
  JSContext * pctx;

  if (self->runtime == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Built-in runtime entrypoint resource is missing");
    return FALSE;
  }

  entrypoint = gum_compile_module (ctx, self->runtime);
  if (JS_IsException (entrypoint))
  {
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg != NULL ? msg : "Failed to load built-in runtime");
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  if (JS_ResolveModule (ctx, entrypoint) < 0)
  {
    /* JS_ResolveModule() frees entrypoint on failure via js_free_modules(). */
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg != NULL ? msg : "Failed to resolve built-in runtime");
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  promise = JS_EvalFunction (ctx, entrypoint);
  if (JS_IsException (promise))
  {
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg != NULL ? msg : "Failed to evaluate built-in runtime");
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  rt = JS_GetRuntime (ctx);
  while (JS_ExecutePendingJob (rt, &pctx) > 0)
  {
  }

  if (JS_PromiseState (ctx, promise) == JS_PROMISE_REJECTED)
  {
    JSValue reason = JS_PromiseResult (ctx, promise);
    const char * msg = JS_ToCString (ctx, reason);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg != NULL ? msg : "Built-in runtime rejected during initialization");
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, reason);
    JS_FreeValue (ctx, promise);
    return FALSE;
  }

  JS_FreeValue (ctx, promise);
  return TRUE;
}

GBytes *
gum_es_compile_bytecode (const gchar * name,
                         const gchar * source,
                         GError ** error)
{
  JSRuntime * rt;
  JSContext * ctx;
  gchar * stripped;
  const gchar * code;
  gchar * filename;
  JSValue val;
  GBytes * bytes = NULL;

  rt = JS_NewRuntime ();
  ctx = JS_NewContext (rt);

  stripped = _gum_quick_strip_shebang (source);
  code = (stripped != NULL) ? stripped : source;
  filename = (g_str_has_suffix (name, ".js") || g_str_has_suffix (name, ".mjs"))
      ? g_strconcat ("/", name, NULL)
      : g_strconcat ("/", name, ".js", NULL);

  val = JS_Eval (ctx, code, strlen (code), filename,
      JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
  g_free (filename);
  g_free (stripped);

  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    JSValue line_val = JS_GetPropertyStr (ctx, exc, "lineNumber");
    uint32_t line = 0;

    JS_ToUint32 (ctx, &line, line_val);
    g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Script(line %u): %s", line, msg != NULL ? msg : "syntax error");

    JS_FreeValue (ctx, line_val);
    if (msg != NULL)
      JS_FreeCString (ctx, msg);
    JS_FreeValue (ctx, exc);
  }
  else
  {
    uint8_t * bc;
    size_t size = 0;

    bc = JS_WriteObject (ctx, &size, val, JS_WRITE_OBJ_BYTECODE);
    if (bc != NULL)
    {
      bytes = g_bytes_new (bc, size);
      js_free (ctx, bc);
    }
    else
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Failed to serialize QuickJS bytecode");
    }

    JS_FreeValue (ctx, val);
  }

  JS_FreeContext (ctx);
  JS_FreeRuntime (rt);

  return bytes;
}

static JSModuleDef *
gum_load_module (JSContext * ctx,
                 const char * module_name,
                 void * opaque)
{
  GumESProgram * program = opaque;
  GumESAsset * asset;
  JSValue val;
  JSModuleDef * mod;

  asset = g_hash_table_lookup (program->es_assets, module_name);
  if (asset != NULL)
  {
    val = gum_compile_module (ctx, asset);
    if (JS_IsException (val))
      return NULL;

    mod = JS_VALUE_GET_PTR (val);
    JS_FreeValue (ctx, val);
    return mod;
  }

  {
    GumQuickCore * core = JS_GetContextOpaque (ctx);
    GumQuickVm * vm = (core != NULL) ? core->vm : NULL;

    if (vm != NULL && (g_str_has_suffix (module_name, ".so") ||
        _gum_quick_host_is_preloaded_native (vm, module_name)))
    {
      return _gum_quick_host_load_native_esm (vm, ctx, module_name);
    }
  }

  if (g_path_is_absolute (module_name) &&
      g_file_test (module_name, G_FILE_TEST_IS_REGULAR))
  {
    gchar * contents = NULL;
    gsize size = 0;
    GError * err = NULL;
    GumESAsset * disk_asset;

    if (!g_file_get_contents (module_name, &contents, &size, &err))
    {
      JSValue js_err = JS_NewError (ctx);
      JS_SetPropertyStr (ctx, js_err, "message",
          JS_NewString (ctx,
              err != NULL ? err->message : "failed to read module"));
      g_clear_error (&err);
      JS_Throw (ctx, js_err);
      return NULL;
    }

    disk_asset = gum_es_asset_new (module_name, contents, size, g_free);
    val = gum_compile_module (ctx, disk_asset);
    gum_es_asset_unref (disk_asset);
    if (JS_IsException (val))
      return NULL;

    mod = JS_VALUE_GET_PTR (val);
    JS_FreeValue (ctx, val);
    return mod;
  }

  {
    gchar * message = g_strdup_printf ("could not load module '%s'",
        module_name);
    JSValue error = JS_NewError (ctx);
    JS_SetPropertyStr (ctx, error, "message", JS_NewString (ctx, message));
    g_free (message);
    JS_Throw (ctx, error);
    return NULL;
  }
}

void
_gum_quick_populate_import_meta (JSContext * ctx,
                                 JSModuleDef * mod,
                                 const gchar * name)
{
  JSValue meta;
  gchar * url = NULL;
  gchar * dir = NULL;

  meta = JS_GetImportMeta (ctx, mod);
  if (JS_IsException (meta))
    return;

  if (name == NULL || name[0] == '\0' || name[0] == '<')
  {
    url = g_strdup (name != NULL ? name : "<eval>");
    dir = g_strdup (".");
  }
  else if (g_path_is_absolute (name))
  {
    url = g_filename_to_uri (name, NULL, NULL);
    if (url == NULL)
      url = g_strconcat ("file://", name, NULL);
    dir = g_path_get_dirname (name);
  }
  else
  {
    gchar * abs = g_canonicalize_filename (name, NULL);
    url = g_filename_to_uri (abs, NULL, NULL);
    if (url == NULL)
      url = g_strconcat ("file://", abs, NULL);
    dir = g_path_get_dirname (abs);
    g_free (abs);
  }

  {
    JSValue url_val = JS_NewString (ctx, url);
    if (!JS_IsException (url_val))
      JS_DefinePropertyValueStr (ctx, meta, "url", url_val, JS_PROP_C_W_E);
  }
  {
    JSValue dir_val = JS_NewString (ctx, dir);
    if (!JS_IsException (dir_val))
      JS_DefinePropertyValueStr (ctx, meta, "dirname", dir_val, JS_PROP_C_W_E);
  }
  g_free (dir);
  g_free (url);
  JS_FreeValue (ctx, meta);
}

static JSValue
gum_compile_module (JSContext * ctx,
                    const GumESAsset * asset)
{
  JSValue val;
  JSModuleDef * mod;

  if (asset->data == NULL)
    return JS_ThrowInternalError (ctx, "module '%s' has no source", asset->name);

  if (asset->data_size > 0 &&
      ((const guint8 *) asset->data)[0] == GUM_QUICKJS_BYTECODE_MAGIC)
  {
    val = JS_ReadObject (ctx, asset->data, asset->data_size,
        JS_READ_OBJ_BYTECODE);
  }
  else
  {
    gchar * stripped = NULL;
    const gchar * code = (const gchar *) asset->data;
    gsize code_len = asset->data_size;

    if (code_len >= 2 && code[0] == '#' && code[1] == '!')
    {
      stripped = g_strndup (code, code_len);
      stripped[0] = '/';
      stripped[1] = '/';
      code = stripped;
    }

    val = JS_Eval (ctx, code, code_len, asset->name,
        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
    g_free (stripped);
  }
  if (JS_IsException (val))
    return JS_EXCEPTION;

  if (JS_VALUE_GET_TAG (val) != JS_TAG_MODULE)
  {
    JS_FreeValue (ctx, val);
    return JS_ThrowTypeError (ctx, "module '%s' is not an ES module",
        asset->name);
  }

  mod = JS_VALUE_GET_PTR (val);
  _gum_quick_populate_import_meta (ctx, mod, asset->name);

  return val;
}

static gchar *
gum_try_regular_file (const gchar * path)
{
  char * resolved;

  if (path == NULL || !g_file_test (path, G_FILE_TEST_IS_REGULAR))
    return NULL;

  resolved = realpath (path, NULL);
  if (resolved != NULL)
  {
    gchar * copy = g_strdup (resolved);
    free (resolved);
    return copy;
  }
  return g_canonicalize_filename (path, NULL);
}

static gchar *
gum_resolve_disk_module_path (const gchar * candidate)
{
  static const gchar * const extensions[] = { ".js", ".mjs" };
  gchar * found;

  if (candidate == NULL || !g_path_is_absolute (candidate))
    return NULL;

  found = gum_try_regular_file (candidate);
  if (found != NULL)
    return found;

  for (guint i = 0; i < G_N_ELEMENTS (extensions); i++)
  {
    gchar * with_ext = g_strconcat (candidate, extensions[i], NULL);
    found = gum_try_regular_file (with_ext);
    g_free (with_ext);
    if (found != NULL)
      return found;
  }

  if (g_file_test (candidate, G_FILE_TEST_IS_DIR))
  {
    for (guint i = 0; i < G_N_ELEMENTS (extensions); i++)
    {
      gchar * idx = g_strconcat (candidate, "/index", extensions[i], NULL);
      found = gum_try_regular_file (idx);
      g_free (idx);
      if (found != NULL)
        return found;
    }
  }

  return NULL;
}

static char *
gum_normalize_module_name (JSContext * ctx,
                           const char * base_name,
                           const char * name,
                           void * opaque)
{
  GumESProgram * self = opaque;
  char * result;
  const char * base_dir_end;
  guint base_dir_length;
  const char * cursor;

  if (name[0] != '.')
  {
    GumQuickCore * core = JS_GetContextOpaque (ctx);
    GumQuickVm * vm = (core != NULL) ? core->vm : NULL;
    GumESAsset * asset = g_hash_table_lookup (self->es_assets, name);
    if (asset != NULL)
      return js_strdup (ctx, asset->name);

    if (vm != NULL)
    {
      gchar * native_path = _gum_quick_host_resolve_native_specifier (vm,
          base_name, name);
      if (native_path != NULL)
      {
        result = js_strdup (ctx, native_path);
        g_free (native_path);
        return result;
      }
    }

    if (g_path_is_absolute (name))
    {
      gchar * disk = gum_resolve_disk_module_path (name);
      if (disk != NULL)
      {
        result = js_strdup (ctx, disk);
        g_free (disk);
        return result;
      }
    }

    return js_strdup (ctx, name);
  }

  /* Resolve relative specifiers against base_name (virtual es_assets take priority). */
  base_dir_end = (base_name != NULL) ? strrchr (base_name, '/') : NULL;
  base_dir_length = (base_dir_end != NULL) ? (guint) (base_dir_end - base_name) : 0;

  result = js_malloc (ctx, base_dir_length + 1 + strlen (name) + 1);
  if (base_dir_length > 0)
    memcpy (result, base_name, base_dir_length);
  result[base_dir_length] = '\0';

  cursor = name;
  while (TRUE)
  {
    if (g_str_has_prefix (cursor, "./"))
    {
      cursor += 2;
    }
    else if (g_str_has_prefix (cursor, "../"))
    {
      char * new_end;

      if (result[0] == '\0')
        break;

      new_end = strrchr (result, '/');
      if (new_end != NULL)
        new_end++;
      else
        new_end = result;

      if (strcmp (new_end, ".") == 0 || strcmp (new_end, "..") == 0)
        break;

      if (new_end > result)
        new_end--;

      *new_end = '\0';
      cursor += 3;
    }
    else
    {
      break;
    }
  }

  strcat (result, "/");
  strcat (result, cursor);

  if (g_hash_table_contains (self->es_assets, result))
    return result;

  if (base_dir_end != NULL)
  {
    gchar * abs_cand = g_path_is_absolute (result)
        ? g_strdup (result)
        : g_canonicalize_filename (result, NULL);
    gchar * disk = gum_resolve_disk_module_path (abs_cand);
    g_free (abs_cand);
    if (disk != NULL)
    {
      js_free (ctx, result);
      result = js_strdup (ctx, disk);
      g_free (disk);
    }
  }
  else
  {
    gchar * cwd_cand = g_canonicalize_filename (name, NULL);
    gchar * disk = gum_resolve_disk_module_path (cwd_cand);
    g_free (cwd_cand);
    if (disk != NULL)
    {
      js_free (ctx, result);
      result = js_strdup (ctx, disk);
      g_free (disk);
    }
  }

  return result;
}

GumESAsset *
gum_es_asset_new (const gchar * name,
                  gconstpointer data,
                  gsize data_size,
                  GDestroyNotify data_destroy)
{
  GumESAsset * asset = g_slice_new (GumESAsset);
  asset->ref_count = 1;
  asset->name = g_strdup (name);
  asset->data = data;
  asset->data_size = data_size;
  asset->data_destroy = data_destroy;
  return asset;
}

GumESAsset *
gum_es_asset_ref (GumESAsset * asset)
{
  g_atomic_int_inc (&asset->ref_count);
  return asset;
}

void
gum_es_asset_unref (GumESAsset * asset)
{
  if (asset == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&asset->ref_count))
    return;

  if (asset->data_destroy != NULL)
    asset->data_destroy ((gpointer) asset->data);

  g_free ((gchar *) asset->name);
  g_slice_free (GumESAsset, asset);
}
