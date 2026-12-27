/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumqjsbackend.h"

#include "gum-init.h"
#include "gumqjs.h"
#include "gumqjs-runtime.h"
#include "gumqjsbackend-priv.h"
#include "gumqjsscript.h"
#include "gumscripttask.h"
#include "gumsourcemap.h"

#include <stdlib.h>
#include <string.h>

/* quickjs-ng v0.9.0 BC_VERSION */
#define GUM_QUICKJS_BYTECODE_MAGIC 19

typedef struct _GumCompileProgramOperation GumCompileProgramOperation;
typedef struct _GumCreateScriptData GumCreateScriptData;
typedef struct _GumCreateScriptFromBytesData GumCreateScriptFromBytesData;
typedef struct _GumCompileScriptData GumCompileScriptData;
typedef struct _GumLoadRuntimeData GumLoadRuntimeData;

struct _GumQjsBackend
{
  GObject parent;

  GRecMutex scope_mutex;

  GumScriptScheduler * scheduler;
};

struct _GumCompileProgramOperation
{
  GumESProgram * program;
  GError * error;
};

struct _GumCreateScriptData
{
  gchar * name;
  gchar * source;
};

struct _GumCreateScriptFromBytesData
{
  GBytes * bytes;
};

struct _GumCompileScriptData
{
  gchar * name;
  gchar * source;
};

struct _GumLoadRuntimeData
{
  GumRuntimeLoadedFunc func;
  gpointer data;
  GDestroyNotify data_destroy;
};

enum _GumLoadRuntimeMagic
{
  GUM_LOAD_RUNTIME_MAGIC_ON_SUCCESS,
  GUM_LOAD_RUNTIME_MAGIC_ON_FAILURE,
};

enum
{
  PROP_0,
  PROP_SCHEDULER,
};

static void gum_qjs_backend_constructed (GObject * object);
static void gum_qjs_backend_get_property (GObject * object,
    guint property_id, GValue * value, GParamSpec * pspec);
static void gum_qjs_backend_set_property (GObject * object,
    guint property_id, const GValue * value, GParamSpec * pspec);
static void gum_qjs_backend_dispose (GObject * object);
static void gum_qjs_backend_finalize (GObject * object);

static char * gum_normalize_module_name_during_compilation (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static char * gum_normalize_module_name_during_runtime (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_load_module_during_compilation (JSContext * ctx,
    const char * module_name, void * opaque);
static JSModuleDef * gum_load_module_during_runtime (JSContext * ctx,
    const char * module_name, void * opaque);
static gchar * gum_resolve_disk_module_path (const gchar * candidate);
static JSValue gum_compile_module (JSContext * ctx, const GumESAsset * asset);

static GumScriptTask * gum_create_script_task_new (GumQjsBackend * backend,
    const gchar * name, const gchar * source, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
static void gum_create_script_task_run (GumScriptTask * task,
    GumQjsBackend * self, GumCreateScriptData * d, GCancellable * cancellable);
static void gum_create_script_data_free (GumCreateScriptData * d);
static GumScriptTask * gum_create_script_from_bytes_task_new (
    GumQjsBackend * backend, GBytes * bytes, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
static void gum_create_script_from_bytes_task_run (GumScriptTask * task,
    GumQjsBackend * self, GumCreateScriptFromBytesData * d,
    GCancellable * cancellable);
static void gum_create_script_from_bytes_data_free (
    GumCreateScriptFromBytesData * d);
static GumScriptTask * gum_compile_script_task_new (GumQjsBackend * backend,
    const gchar * name, const gchar * source, GCancellable * cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
static void gum_compile_script_task_run (GumScriptTask * task,
    GumQjsBackend * self, GumCompileScriptData * d, GCancellable * cancellable);
static void gum_compile_script_data_free (GumCompileScriptData * d);

static GumESProgram * gum_es_program_new (void);
static void gum_load_runtime_box_finalize (JSRuntime * rt, JSValue val);
static JSValue gum_es_program_on_runtime_loaded (JSContext * ctx,
    JSValueConst this_val, int argc, JSValueConst * argv, int magic,
    JSValue * func_data);
static char * gum_es_program_normalize_module_name (GumESProgram * self,
    JSContext * ctx, const char * base_name, const char * name);

static GError * gum_capture_parse_error (JSContext * ctx,
    const gchar * filename);

static const JSClassDef gum_load_runtime_box_def =
{
  .class_name = "GumLoadRuntimeBox",
  .finalizer = gum_load_runtime_box_finalize,
};

G_DEFINE_TYPE (GumQjsBackend, gum_qjs_backend, G_TYPE_OBJECT)

static void
gum_qjs_backend_class_init (GumQjsBackendClass * klass)
{
  GObjectClass * object_class = G_OBJECT_CLASS (klass);

  object_class->constructed = gum_qjs_backend_constructed;
  object_class->get_property = gum_qjs_backend_get_property;
  object_class->set_property = gum_qjs_backend_set_property;
  object_class->dispose = gum_qjs_backend_dispose;
  object_class->finalize = gum_qjs_backend_finalize;

  g_object_class_install_property (object_class, PROP_SCHEDULER,
      g_param_spec_object ("scheduler", "Scheduler",
      "Script scheduler driving this backend", GUM_TYPE_SCRIPT_SCHEDULER,
      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
}

static void
gum_qjs_backend_init (GumQjsBackend * self)
{
  g_rec_mutex_init (&self->scope_mutex);
  self->scheduler = NULL;
}

static void
gum_qjs_backend_constructed (GObject * object)
{
  GumQjsBackend * self = GUM_QJS_BACKEND (object);

  if (self->scheduler == NULL)
    self->scheduler = gum_script_scheduler_new ();

  G_OBJECT_CLASS (gum_qjs_backend_parent_class)->constructed (object);
}

static void
gum_qjs_backend_get_property (GObject * object,
                              guint property_id,
                              GValue * value,
                              GParamSpec * pspec)
{
  GumQjsBackend * self = GUM_QJS_BACKEND (object);

  switch (property_id)
  {
    case PROP_SCHEDULER:
      g_value_set_object (value, self->scheduler);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
  }
}

static void
gum_qjs_backend_set_property (GObject * object,
                              guint property_id,
                              const GValue * value,
                              GParamSpec * pspec)
{
  GumQjsBackend * self = GUM_QJS_BACKEND (object);

  switch (property_id)
  {
    case PROP_SCHEDULER:
      g_clear_object (&self->scheduler);
      self->scheduler = g_value_dup_object (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
  }
}

static void
gum_qjs_backend_dispose (GObject * object)
{
  GumQjsBackend * self = GUM_QJS_BACKEND (object);

  g_clear_object (&self->scheduler);

  G_OBJECT_CLASS (gum_qjs_backend_parent_class)->dispose (object);
}

static void
gum_qjs_backend_finalize (GObject * object)
{
  GumQjsBackend * self = GUM_QJS_BACKEND (object);

  g_rec_mutex_clear (&self->scope_mutex);

  G_OBJECT_CLASS (gum_qjs_backend_parent_class)->finalize (object);
}

GumQjsBackend *
gum_qjs_backend_new (GumScriptScheduler * scheduler)
{
  GumScriptScheduler * owned = NULL;
  GumQjsBackend * backend;

  if (scheduler == NULL)
  {
    owned = gum_script_scheduler_new ();
    scheduler = owned;
  }

  backend = g_object_new (GUM_TYPE_QJS_BACKEND,
      "scheduler", scheduler,
      NULL);

  g_clear_object (&owned);
  return backend;
}

gchar *
_gum_qjs_strip_shebang (const gchar * source)
{
  gchar * stripped;

  if (source == NULL || source[0] != '#' || source[1] != '!')
    return NULL;

  /* Replace '#!' with '//' in-place copy to preserve 1-based lines and columns. */
  stripped = g_strdup (source);
  stripped[0] = '/';
  stripped[1] = '/';
  return stripped;
}

void
gum_qjs_backend_restore_module_loader (JSContext * ctx,
                                       GumESProgram * program)
{
  JS_SetModuleLoaderFunc (JS_GetRuntime (ctx),
      gum_normalize_module_name_during_runtime,
      gum_load_module_during_runtime,
      program);
}

GumESProgram *
gum_qjs_backend_compile_program (GumQjsBackend * self,
                                 JSContext * ctx,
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
    gchar * stripped = _gum_qjs_strip_shebang (source);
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

    program->global_source_map = gum_source_map_try_extract_inline (code);
    g_free (stripped);
  }

  goto beach;

malformed_package:
  {
    op.error = g_error_new (
        GUM_ERROR,
        GUM_ERROR_INVALID_DATA,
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

    op.error = g_error_new (
        GUM_ERROR,
        GUM_ERROR_FAILED,
        "Script(line %u): %s",
        line,
        message);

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
    {
      JS_SetModuleLoaderFunc (rt,
          gum_normalize_module_name_during_runtime,
          gum_load_module_during_runtime,
          program);
    }
    else
    {
      JS_SetModuleLoaderFunc (rt, NULL, NULL, NULL);
    }

    return program;
  }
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
      op->error = g_error_new (
          GUM_ERROR,
          GUM_ERROR_FAILED,
          "Could not load module '%s'",
          module_name);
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
    gchar * sm;

    if (!g_file_get_contents (module_name, &contents, &size, &err))
    {
      JSValue js_err = JS_NewError (ctx);
      JS_SetPropertyStr (ctx, js_err, "message",
          JS_NewString (ctx, err != NULL ? err->message : "failed to read module"));
      g_clear_error (&err);
      JS_Throw (ctx, js_err);
      return NULL;
    }

    sm = gum_source_map_try_extract_inline (contents);
    if (sm != NULL && program->es_assets != NULL)
    {
      gchar * map_name = g_strconcat (module_name, ".map", NULL);
      g_hash_table_replace (program->es_assets, map_name,
          gum_es_asset_new (map_name, sm, strlen (sm), g_free));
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
    gchar * message;
    JSValue error;

    message = g_strdup_printf ("could not load module '%s'", module_name);

    error = JS_NewError (ctx);
    JS_SetPropertyStr (ctx, error, "message", JS_NewString (ctx, message));

    g_free (message);

    JS_Throw (ctx, error);

    return NULL;
  }
}

void
_gum_qjs_populate_import_meta (JSContext * ctx,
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
  _gum_qjs_populate_import_meta (ctx, mod, asset->name);

  return val;
}

GumESProgram *
gum_qjs_backend_read_program (GumQjsBackend * self,
                              JSContext * ctx,
                              GBytes * bytecode,
                              GError ** error)
{
  GumESProgram * program;
  JSValue val;
  gconstpointer code;
  gsize size;

  program = gum_es_program_new ();

  code = g_bytes_get_data (bytecode, &size);

  val = JS_ReadObject (ctx, code, size, JS_READ_OBJ_BYTECODE);

  if (JS_IsException (val))
    goto malformed_code;

  if (JS_VALUE_GET_TAG (val) != JS_TAG_MODULE)
    program->global_filename = g_strdup ("<bytecode>");

  g_array_append_val (program->entrypoints, val);

  JS_SetModuleLoaderFunc (JS_GetRuntime (ctx),
      gum_normalize_module_name_during_runtime,
      gum_load_module_during_runtime,
      program);

  return program;

malformed_code:
  {
    JSValue exception_val;
    const char * message_str;

    gum_es_program_free (program, ctx);

    exception_val = JS_GetException (ctx);
    message_str = JS_ToCString (ctx, exception_val);

    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        message_str != NULL ? message_str : "Malformed bytecode");

    if (message_str != NULL)
      JS_FreeCString (ctx, message_str);
    JS_FreeValue (ctx, exception_val);

    return NULL;
  }
}

GRecMutex *
gum_qjs_backend_get_scope_mutex (GumQjsBackend * self)
{
  return &self->scope_mutex;
}

GumScriptScheduler *
gum_qjs_backend_get_scheduler (GumQjsBackend * self)
{
  return self->scheduler;
}

void
gum_qjs_backend_create (GumQjsBackend * self,
                        const gchar * name,
                        const gchar * source,
                        GCancellable * cancellable,
                        GAsyncReadyCallback callback,
                        gpointer user_data)
{
  GumScriptTask * task;

  task = gum_create_script_task_new (self, name, source, cancellable,
      callback, user_data);
  gum_script_task_run_in_js_thread (task, self->scheduler);
  g_object_unref (task);
}

GumQjsScript *
gum_qjs_backend_create_finish (GumQjsBackend * self,
                               GAsyncResult * result,
                               GError ** error)
{
  (void) self;
  return gum_script_task_propagate_pointer (GUM_SCRIPT_TASK (result), error);
}

GumQjsScript *
gum_qjs_backend_create_sync (GumQjsBackend * self,
                             const gchar * name,
                             const gchar * source,
                             GCancellable * cancellable,
                             GError ** error)
{
  GumQjsScript * script;
  GumScriptTask * task;

  task = gum_create_script_task_new (self, name, source, cancellable,
      NULL, NULL);
  gum_script_task_run_in_js_thread_sync (task, self->scheduler);
  script = gum_script_task_propagate_pointer (task, error);
  g_object_unref (task);

  return script;
}

static GumScriptTask *
gum_create_script_task_new (GumQjsBackend * backend,
                            const gchar * name,
                            const gchar * source,
                            GCancellable * cancellable,
                            GAsyncReadyCallback callback,
                            gpointer user_data)
{
  GumScriptTask * task;
  GumCreateScriptData * d;

  d = g_slice_new (GumCreateScriptData);
  d->name = g_strdup (name);
  d->source = g_strdup (source);

  task = gum_script_task_new ((GumScriptTaskFunc) gum_create_script_task_run,
      backend, cancellable, callback, user_data);
  gum_script_task_set_task_data (task, d,
      (GDestroyNotify) gum_create_script_data_free);

  return task;
}

static void
gum_create_script_task_run (GumScriptTask * task,
                            GumQjsBackend * self,
                            GumCreateScriptData * d,
                            GCancellable * cancellable)
{
  GumQjsScript * script;
  GError * error = NULL;

  (void) cancellable;

  script = g_object_new (GUM_TYPE_QJS_SCRIPT,
      "name", d->name,
      "source", d->source,
      "main-context", gum_script_task_get_context (task),
      "backend", self,
      NULL);

  gum_qjs_script_create_context (script, &error);

  if (error == NULL)
  {
    gum_script_task_return_pointer (task, script, g_object_unref);
  }
  else
  {
    gum_script_task_return_error (task, error);
    g_object_unref (script);
  }
}

static void
gum_create_script_data_free (GumCreateScriptData * d)
{
  g_free (d->name);
  g_free (d->source);

  g_slice_free (GumCreateScriptData, d);
}

void
gum_qjs_backend_create_from_bytes (GumQjsBackend * self,
                                   GBytes * bytes,
                                   GCancellable * cancellable,
                                   GAsyncReadyCallback callback,
                                   gpointer user_data)
{
  GumScriptTask * task;

  task = gum_create_script_from_bytes_task_new (self, bytes, cancellable,
      callback, user_data);
  gum_script_task_run_in_js_thread (task, self->scheduler);
  g_object_unref (task);
}

GumQjsScript *
gum_qjs_backend_create_from_bytes_finish (GumQjsBackend * self,
                                          GAsyncResult * result,
                                          GError ** error)
{
  (void) self;
  return gum_script_task_propagate_pointer (GUM_SCRIPT_TASK (result), error);
}

GumQjsScript *
gum_qjs_backend_create_from_bytes_sync (GumQjsBackend * self,
                                        GBytes * bytes,
                                        GCancellable * cancellable,
                                        GError ** error)
{
  GumQjsScript * script;
  GumScriptTask * task;

  task = gum_create_script_from_bytes_task_new (self, bytes, cancellable,
      NULL, NULL);
  gum_script_task_run_in_js_thread_sync (task, self->scheduler);
  script = gum_script_task_propagate_pointer (task, error);
  g_object_unref (task);

  return script;
}

static GumScriptTask *
gum_create_script_from_bytes_task_new (GumQjsBackend * backend,
                                       GBytes * bytes,
                                       GCancellable * cancellable,
                                       GAsyncReadyCallback callback,
                                       gpointer user_data)
{
  GumScriptTask * task;
  GumCreateScriptFromBytesData * d;

  d = g_slice_new (GumCreateScriptFromBytesData);
  d->bytes = g_bytes_ref (bytes);

  task = gum_script_task_new (
      (GumScriptTaskFunc) gum_create_script_from_bytes_task_run, backend,
      cancellable, callback, user_data);
  gum_script_task_set_task_data (task, d,
      (GDestroyNotify) gum_create_script_from_bytes_data_free);

  return task;
}

static void
gum_create_script_from_bytes_task_run (GumScriptTask * task,
                                       GumQjsBackend * self,
                                       GumCreateScriptFromBytesData * d,
                                       GCancellable * cancellable)
{
  GumQjsScript * script;
  GError * error = NULL;

  (void) cancellable;

  script = g_object_new (GUM_TYPE_QJS_SCRIPT,
      "bytecode", d->bytes,
      "main-context", gum_script_task_get_context (task),
      "backend", self,
      NULL);

  gum_qjs_script_create_context (script, &error);

  if (error == NULL)
  {
    gum_script_task_return_pointer (task, script, g_object_unref);
  }
  else
  {
    gum_script_task_return_error (task, error);
    g_object_unref (script);
  }
}

static void
gum_create_script_from_bytes_data_free (GumCreateScriptFromBytesData * d)
{
  g_bytes_unref (d->bytes);

  g_slice_free (GumCreateScriptFromBytesData, d);
}

void
gum_qjs_backend_compile (GumQjsBackend * self,
                         const gchar * name,
                         const gchar * source,
                         GCancellable * cancellable,
                         GAsyncReadyCallback callback,
                         gpointer user_data)
{
  GumScriptTask * task;

  task = gum_compile_script_task_new (self, name, source, cancellable, callback,
      user_data);
  gum_script_task_run_in_js_thread (task, self->scheduler);
  g_object_unref (task);
}

GBytes *
gum_qjs_backend_compile_finish (GumQjsBackend * self,
                                GAsyncResult * result,
                                GError ** error)
{
  (void) self;
  return gum_script_task_propagate_pointer (GUM_SCRIPT_TASK (result), error);
}

static GBytes *
gum_qjs_backend_compile_direct (GumQjsBackend * self,
                                const gchar * name,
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

  program = gum_qjs_backend_compile_program (self, ctx, name, source,
      &local_error);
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

GBytes *
gum_qjs_backend_compile_sync (GumQjsBackend * self,
                              const gchar * name,
                              const gchar * source,
                              GCancellable * cancellable,
                              GError ** error)
{
  if (g_cancellable_set_error_if_cancelled (cancellable, error))
    return NULL;

  /* Compiles in an isolated temporary JSRuntime: safe on any thread without pumping loops. */
  return gum_qjs_backend_compile_direct (self, name, source, error);
}

static GumScriptTask *
gum_compile_script_task_new (GumQjsBackend * backend,
                             const gchar * name,
                             const gchar * source,
                             GCancellable * cancellable,
                             GAsyncReadyCallback callback,
                             gpointer user_data)
{
  GumScriptTask * task;
  GumCompileScriptData * d;

  d = g_slice_new (GumCompileScriptData);
  d->name = g_strdup (name);
  d->source = g_strdup (source);

  task = gum_script_task_new ((GumScriptTaskFunc) gum_compile_script_task_run,
      backend, cancellable, callback, user_data);
  gum_script_task_set_task_data (task, d,
      (GDestroyNotify) gum_compile_script_data_free);

  return task;
}

static void
gum_compile_script_task_run (GumScriptTask * task,
                             GumQjsBackend * self,
                             GumCompileScriptData * d,
                             GCancellable * cancellable)
{
  GError * error = NULL;
  GBytes * bytes;

  (void) cancellable;

  bytes = gum_qjs_backend_compile_direct (self, d->name, d->source, &error);
  if (bytes != NULL)
    gum_script_task_return_pointer (task, bytes, (GDestroyNotify) g_bytes_unref);
  else
    gum_script_task_return_error (task, error);
}

static void
gum_compile_script_data_free (GumCompileScriptData * d)
{
  g_free (d->name);
  g_free (d->source);

  g_slice_free (GumCompileScriptData, d);
}

void
gum_qjs_backend_with_lock_held (GumQjsBackend * self,
                                GumQjsLockedFunc func,
                                gpointer user_data)
{
  g_rec_mutex_lock (&self->scope_mutex);
  func (user_data);
  g_rec_mutex_unlock (&self->scope_mutex);
}

gboolean
gum_qjs_backend_is_locked (GumQjsBackend * self)
{
  if (!g_rec_mutex_trylock (&self->scope_mutex))
    return TRUE;

  g_rec_mutex_unlock (&self->scope_mutex);

  return FALSE;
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
    gchar * name;
    GumESAsset * asset;

    name = g_strconcat ("/gumqjs/runtime/", cur->name, NULL);
    asset = gum_es_asset_new (name, cur->bytecode, cur->bytecode_size, NULL);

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

  g_free (program->global_source_map);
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
gum_es_program_is_esm (GumESProgram * self)
{
  return self->global_filename == NULL;
}

void
gum_es_program_load_runtime (GumESProgram * self,
                             JSContext * ctx,
                             GumRuntimeLoadedFunc func,
                             gpointer data,
                             GDestroyNotify data_destroy)
{
  JSValue entrypoint, promise, data_obj, on_success, on_failure, then, v;
  JSValueConst handlers[2];
  G_GNUC_UNUSED int res;
  GumLoadRuntimeData * d;

  entrypoint = gum_compile_module (ctx, self->runtime);
  g_assert (!JS_IsException (entrypoint));

  res = JS_ResolveModule (ctx, entrypoint);
  g_assert (res == 0);

  promise = JS_EvalFunction (ctx, entrypoint);
  g_assert (!JS_IsException (promise));

  d = g_new (GumLoadRuntimeData, 1);
  d->func = func;
  d->data = data;
  d->data_destroy = data_destroy;

  {
    JSRuntime * rt = JS_GetRuntime (ctx);
    JSClassID box_class = 0;

    JS_NewClassID (rt, &box_class);
    JS_NewClass (rt, box_class, &gum_load_runtime_box_def);
    data_obj = JS_NewObjectClass (ctx, box_class);
    JS_SetOpaque (data_obj, d);
  }

  on_success = JS_NewCFunctionData (ctx, gum_es_program_on_runtime_loaded, 1,
      GUM_LOAD_RUNTIME_MAGIC_ON_SUCCESS, 1, &data_obj);
  on_failure = JS_NewCFunctionData (ctx, gum_es_program_on_runtime_loaded, 1,
      GUM_LOAD_RUNTIME_MAGIC_ON_FAILURE, 1, &data_obj);

  then = JS_GetPropertyStr (ctx, promise, "then");
  handlers[0] = on_success;
  handlers[1] = on_failure;

  v = JS_Call (ctx, then, promise, 2, handlers);
  JS_FreeValue (ctx, v);

  JS_FreeValue (ctx, then);
  JS_FreeValue (ctx, on_failure);
  JS_FreeValue (ctx, on_success);
  JS_FreeValue (ctx, data_obj);
  JS_FreeValue (ctx, promise);
}

static void
gum_load_runtime_box_finalize (JSRuntime * rt,
                               JSValue val)
{
  GumLoadRuntimeData * d;

  (void) rt;

  d = JS_GetOpaque (val, JS_GetClassID (val));
  if (d == NULL)
    return;

  JS_SetOpaque (val, NULL);
  if (d->data_destroy != NULL)
    d->data_destroy (d->data);
  g_free (d);
}

static JSValue
gum_es_program_on_runtime_loaded (JSContext * ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst * argv,
                                  int magic,
                                  JSValue * func_data)
{
  GumLoadRuntimeData * d;
  JSValueConst error;

  (void) ctx;
  (void) this_val;
  (void) argc;

  d = JS_GetOpaque (func_data[0], JS_GetClassID (func_data[0]));
  if (d == NULL)
    return JS_UNDEFINED;
  JS_SetOpaque (func_data[0], NULL);

  error = (magic == GUM_LOAD_RUNTIME_MAGIC_ON_SUCCESS)
      ? JS_NULL
      : argv[0];
  d->func (error, d->data);

  if (d->data_destroy != NULL)
    d->data_destroy (d->data);
  g_free (d);

  return JS_UNDEFINED;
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
    GumESAsset * asset;

    asset = g_hash_table_lookup (self->es_assets, name);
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
  if (base_dir_end != NULL)
    base_dir_length = base_dir_end - base_name;
  else
    base_dir_length = 0;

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
  GumESAsset * asset;

  asset = g_slice_new (GumESAsset);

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

  error = g_error_new (
      GUM_ERROR,
      GUM_ERROR_FAILED,
      "Could not parse '%s' line %u: %s",
      filename,
      line,
      message);

  JS_FreeCString (ctx, message);
  JS_FreeValue (ctx, line_val);
  JS_FreeValue (ctx, message_val);

  JS_Throw (ctx, exception_val);

  return error;
}
