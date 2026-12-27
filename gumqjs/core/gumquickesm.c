/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickesm.h"

#include "gumdefs.h"
#include "gumquick-runtime.h"

#include <stdlib.h>
#include <string.h>

/* quickjs-ng v0.9.0 BC_VERSION */
#define GUM_QUICKJS_BYTECODE_MAGIC 19

typedef struct _GumCompileProgramOperation GumCompileProgramOperation;

struct _GumCompileProgramOperation
{
  GumESProgram * program;
  GError * error;
};

static GumESProgram * gum_es_program_new (void);
static char * gum_normalize_module_name_during_compilation (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static char * gum_normalize_module_name_during_runtime (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_load_module_during_compilation (JSContext * ctx,
    const char * module_name, void * opaque);
static JSModuleDef * gum_load_module_during_runtime (JSContext * ctx,
    const char * module_name, void * opaque);
static char * gum_es_program_normalize_module_name (GumESProgram * self,
    JSContext * ctx, const char * base_name, const char * name);
static JSValue gum_compile_module (JSContext * ctx, const GumESAsset * asset);
static GError * gum_capture_parse_error (JSContext * ctx,
    const gchar * filename);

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

void
gum_es_restore_module_loader (JSContext * ctx,
                              GumESProgram * program)
{
  JS_SetModuleLoaderFunc (JS_GetRuntime (ctx),
      gum_normalize_module_name_during_runtime,
      gum_load_module_during_runtime,
      program);
}

GumESProgram *
gum_es_program_new_runtime (JSContext * ctx)
{
  GumESProgram * program = gum_es_program_new ();
  gum_es_restore_module_loader (ctx, program);
  return program;
}

GumESProgram *
gum_es_compile_program (JSContext * ctx,
                        const gchar * name,
                        const gchar * source,
                        GError ** error)
{
  GumESProgram * program;
  GumCompileProgramOperation op;
  JSRuntime * rt;
  const gchar * package_marker = "📦\n";
  const gchar * delimiter_marker = "\n✄\n";
  const gchar * alias_marker = "\n↻ ";
  GumESAsset * entrypoint = NULL;

  program = gum_es_program_new ();

  op.program = program;
  op.error = NULL;

  rt = JS_GetRuntime (ctx);

  if (g_str_has_prefix (source, package_marker))
  {
    const gchar * source_end, * header_cursor;

    JS_SetModuleLoaderFunc (rt,
        gum_normalize_module_name_during_compilation,
        gum_load_module_during_compilation,
        &op);

    source_end = source + strlen (source);
    header_cursor = source + strlen (package_marker);

    do
    {
      const gchar * asset_cursor, * header_end;
      guint i;
      JSValue val;

      entrypoint = NULL;

      asset_cursor = strstr (header_cursor, delimiter_marker);
      if (asset_cursor == NULL)
        goto malformed_package;

      header_end = asset_cursor;

      for (i = 0; header_cursor != header_end; i++)
      {
        guint64 asset_size;
        const gchar * size_end, * rest_start, * rest_end;
        gchar * asset_name, * asset_data;
        GumESAsset * asset;

        if (i != 0 && !g_str_has_prefix (asset_cursor, delimiter_marker))
          goto malformed_package;
        asset_cursor += strlen (delimiter_marker);

        asset_size = g_ascii_strtoull (header_cursor, (gchar **) &size_end, 10);
        if (size_end == header_cursor || size_end >= header_end ||
            *size_end != ' ')
          goto malformed_package;
        if (asset_size == 0 || asset_size > GUM_MAX_ASSET_SIZE)
          goto malformed_package;
        if ((gsize) (source_end - asset_cursor) < asset_size)
          goto malformed_package;

        rest_start = size_end + 1;
        rest_end = memchr (rest_start, '\n', (gsize) (header_end - rest_start));
        if (rest_end == NULL)
          rest_end = header_end;
        if (rest_end == rest_start)
          goto malformed_package;

        asset_name = g_strndup (rest_start, rest_end - rest_start);
        if (g_hash_table_contains (program->es_assets, asset_name))
        {
          g_free (asset_name);
          goto malformed_package;
        }

        asset_data = g_strndup (asset_cursor, asset_size);

        asset = gum_es_asset_new (asset_name, asset_data, asset_size, g_free);
        g_hash_table_insert (program->es_assets, asset_name, asset);

        while (rest_end < header_end &&
            g_str_has_prefix (rest_end, alias_marker))
        {
          const gchar * alias_start, * alias_end;
          gchar * asset_alias;

          alias_start = rest_end + strlen (alias_marker);
          if (alias_start >= header_end)
            goto malformed_package;
          alias_end = memchr (alias_start, '\n',
              (gsize) (header_end - alias_start));
          if (alias_end == NULL)
            alias_end = header_end;
          if (alias_end == alias_start)
            goto malformed_package;

          asset_alias = g_strndup (alias_start, alias_end - alias_start);
          if (g_hash_table_contains (program->es_assets, asset_alias))
          {
            g_free (asset_alias);
            goto malformed_package;
          }
          g_hash_table_insert (program->es_assets, asset_alias,
              gum_es_asset_ref (asset));

          rest_end = alias_end;
        }

        if (entrypoint == NULL && g_str_has_suffix (asset_name, ".js"))
          entrypoint = asset;

        header_cursor = (rest_end < header_end && *rest_end == '\n')
            ? rest_end + 1
            : rest_end;
        asset_cursor += asset_size;
      }

      if (entrypoint == NULL)
        goto malformed_package;

      val = gum_compile_module (ctx, entrypoint);
      if (JS_IsException (val))
        goto malformed_entrypoint;

      g_array_append_val (program->entrypoints, val);

      if (g_str_has_prefix (asset_cursor, delimiter_marker))
        header_cursor = asset_cursor + strlen (delimiter_marker);
      else
        header_cursor = NULL;
    }
    while (header_cursor != NULL);
  }
  else
  {
    gchar * stripped = _gum_quick_strip_shebang (source);
    const gchar * code = (stripped != NULL) ? stripped : source;
    JSValue val;

    program->global_filename =
        (g_str_has_suffix (name, ".js") || g_str_has_suffix (name, ".mjs"))
        ? g_strconcat ("/", name, NULL)
        : g_strconcat ("/", name, ".js", NULL);

    val = JS_Eval (ctx, code, strlen (code), program->global_filename,
        JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);

    if (JS_IsException (val))
    {
      g_free (stripped);
      goto malformed_code;
    }

    g_array_append_val (program->entrypoints, val);
    g_free (stripped);
  }

  goto beach;

malformed_package:
  {
    op.error = g_error_new (GUM_ERROR, GUM_ERROR_INVALID_DATA,
        "Malformed package");
    goto propagate_error;
  }
malformed_entrypoint:
  {
    if (op.error == NULL)
      op.error = gum_capture_parse_error (ctx, entrypoint->name);
    goto propagate_error;
  }
malformed_code:
  {
    JSValue exception_val, line_val;
    const char * message;
    uint32_t line;

    exception_val = JS_GetException (ctx);
    message = JS_ToCString (ctx, exception_val);
    line_val = JS_GetPropertyStr (ctx, exception_val, "lineNumber");
    JS_ToUint32 (ctx, &line, line_val);

    op.error = g_error_new (GUM_ERROR, GUM_ERROR_FAILED,
        "Script(line %u): %s", line, message);

    JS_FreeValue (ctx, line_val);
    JS_FreeCString (ctx, message);
    JS_FreeValue (ctx, exception_val);
    goto propagate_error;
  }
propagate_error:
  {
    g_propagate_error (error, op.error);
    gum_es_program_free (program, ctx);
    program = NULL;
    goto beach;
  }
beach:
  {
    if (program != NULL)
      gum_es_restore_module_loader (ctx, program);
    else
      JS_SetModuleLoaderFunc (rt, NULL, NULL, NULL);

    return program;
  }
}

GBytes *
gum_es_compile_bytecode (const gchar * name,
                         const gchar * source,
                         GError ** error)
{
  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  GBytes * bytes = NULL;
  GError * local_error = NULL;

  rt = JS_NewRuntime ();
  ctx = JS_NewContext (rt);

  program = gum_es_compile_program (ctx, name, source, &local_error);
  if (local_error == NULL)
  {
    JSValue val = g_array_index (program->entrypoints, JSValue, 0);
    uint8_t * code;
    size_t size;

    code = JS_WriteObject (ctx, &size, val, JS_WRITE_OBJ_BYTECODE);
    if (code != NULL)
    {
      bytes = g_bytes_new (code, size);
      js_free (ctx, code);
    }
    else
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Failed to serialize QuickJS bytecode");
    }

    gum_es_program_free (program, ctx);
  }
  else
  {
    g_propagate_error (error, local_error);
  }

  JS_FreeContext (ctx);
  JS_FreeRuntime (rt);

  return bytes;
}

static char *
gum_normalize_module_name_during_compilation (JSContext * ctx,
                                              const char * base_name,
                                              const char * name,
                                              void * opaque)
{
  GumCompileProgramOperation * op = opaque;

  return gum_es_program_normalize_module_name (op->program, ctx, base_name,
      name);
}

static char *
gum_normalize_module_name_during_runtime (JSContext * ctx,
                                          const char * base_name,
                                          const char * name,
                                          void * opaque)
{
  GumESProgram * program = opaque;

  return gum_es_program_normalize_module_name (program, ctx, base_name, name);
}

static JSModuleDef *
gum_load_module_during_compilation (JSContext * ctx,
                                    const char * module_name,
                                    void * opaque)
{
  GumCompileProgramOperation * op = opaque;
  GumESAsset * asset;
  JSValue val;

  asset = g_hash_table_lookup (op->program->es_assets, module_name);
  if (asset == NULL)
    goto not_found;

  val = gum_compile_module (ctx, asset);
  if (JS_IsException (val))
    goto malformed_module;

  JS_FreeValue (ctx, val);
  return JS_VALUE_GET_PTR (val);

not_found:
  {
    if (op->error == NULL)
    {
      op->error = g_error_new (GUM_ERROR, GUM_ERROR_FAILED,
          "Could not load module '%s'", module_name);
    }
    return NULL;
  }
malformed_module:
  {
    if (op->error == NULL)
      op->error = gum_capture_parse_error (ctx, asset->name);
    return NULL;
  }
}

static JSModuleDef *
gum_load_module_during_runtime (JSContext * ctx,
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

static GumESProgram *
gum_es_program_new (void)
{
  GumESProgram * program;
  const GumQuickRuntimeModule * cur;

  program = g_slice_new0 (GumESProgram);
  program->entrypoints = g_array_new (FALSE, FALSE, sizeof (JSValue));
  program->es_assets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) gum_es_asset_unref);

  for (cur = gumjs_runtime_modules; cur->name != NULL; cur++)
  {
    gchar * name = g_strconcat ("/gumqjs/runtime/", cur->name, NULL);
    GumESAsset * asset = gum_es_asset_new (name, cur->bytecode,
        cur->bytecode_size, NULL);

    if (program->runtime == NULL)
      program->runtime = gum_es_asset_ref (asset);

    g_hash_table_insert (program->es_assets, name, asset);
  }

  return program;
}

void
gum_es_program_free (GumESProgram * program,
                     JSContext * ctx)
{
  GArray * entrypoints;
  guint i;

  if (program == NULL)
    return;

  g_free (program->global_filename);

  g_clear_pointer (&program->runtime, gum_es_asset_unref);
  g_clear_pointer (&program->es_assets, g_hash_table_unref);

  entrypoints = program->entrypoints;
  for (i = 0; i != entrypoints->len; i++)
    JS_FreeValue (ctx, g_array_index (entrypoints, JSValue, i));
  g_array_free (entrypoints, TRUE);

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
gum_es_program_normalize_module_name (GumESProgram * self,
                                      JSContext * ctx,
                                      const char * base_name,
                                      const char * name)
{
  char * result;
  const char * base_dir_end;
  guint base_dir_length;
  const char * cursor;

  if (name[0] != '.')
  {
    GumESAsset * asset = g_hash_table_lookup (self->es_assets, name);
    if (asset != NULL)
      return js_strdup (ctx, asset->name);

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

static GError *
gum_capture_parse_error (JSContext * ctx,
                         const gchar * filename)
{
  GError * error;
  JSValue exception_val, message_val, line_val;
  const char * message;
  uint32_t line;

  exception_val = JS_GetException (ctx);
  message_val = JS_GetPropertyStr (ctx, exception_val, "message");
  line_val = JS_GetPropertyStr (ctx, exception_val, "lineNumber");

  message = JS_ToCString (ctx, message_val);
  JS_ToUint32 (ctx, &line, line_val);

  error = g_error_new (GUM_ERROR, GUM_ERROR_FAILED,
      "Could not parse '%s' line %u: %s", filename, line, message);

  JS_FreeCString (ctx, message);
  JS_FreeValue (ctx, line_val);
  JS_FreeValue (ctx, message_val);

  JS_Throw (ctx, exception_val);
  return error;
}
