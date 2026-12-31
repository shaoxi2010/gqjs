/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickesm.h"

#include "gumdefs.h"
#include "gumquick-runtime.h"
#include "gumquickmacros.h"
#include "gumquickvm-priv.h"

#include <stdlib.h>
#include <string.h>

#define GUM_QUICK_RUNTIME_PREFIX "/gumqjs/runtime"

typedef struct _GumESAsset GumESAsset;
typedef struct _GumQuickModuleInitOperation GumQuickModuleInitOperation;

struct _GumESAsset
{
  gint ref_count;
  const gchar * name;
  gconstpointer data;
  gsize data_size;
  GDestroyNotify data_destroy;
};

struct _GumQuickModuleInitOperation
{
  gchar * name;
  JSValue module;
  JSValue perform_init;
  GSource * source;
  GumQuickCore * core;
};

static GumESAsset * gum_es_asset_new (const gchar * name, gconstpointer data,
    gsize data_size, GDestroyNotify data_destroy);
static void gum_es_asset_unref (GumESAsset * asset);
static GHashTable * gum_quick_esm_ensure_assets (GumQuickEsmState * self);
static gboolean gum_quick_esm_init_module (GumQuickModuleInitOperation * op);
static void gum_quick_module_init_op_free (GumQuickModuleInitOperation * op);

GUMJS_DECLARE_FUNCTION (gumjs_script_load)
GUMJS_DECLARE_FUNCTION (gumjs_script_untrack_module)

static const JSCFunctionListEntry gumjs_esm_prim_entries[] =
{
  JS_CFUNC_DEF ("loadModule", 0, gumjs_script_load),
  JS_CFUNC_DEF ("untrackModule", 1, gumjs_script_untrack_module),
};

static GResource * gum_quick_get_runtime_resource (void);
static char * gum_normalize_module_name (JSContext * ctx,
    const char * base_name, const char * name, JSValueConst attributes,
    void * opaque);
static int gum_check_import_attributes (JSContext * ctx, void * opaque,
    JSValueConst attributes);
static int gum_compile_check_import_attributes (JSContext * ctx, void * opaque,
    JSValueConst attributes);
static JSModuleDef * gum_load_module (JSContext * ctx,
    const char * module_name, void * opaque, JSValueConst attributes);
static JSValue gum_compile_module (JSContext * ctx, const GumESAsset * asset);
static char * gum_compile_stub_normalize (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_compile_stub_load (JSContext * ctx,
    const char * module_name, void * opaque, JSValueConst attributes);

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

static void gum_quick_ensure_runtime_cache (void);

typedef struct
{
  const gchar * filename;
  GBytes * bytecode;
} GumRuntimeScript;

static const gchar * const g_runtime_script_files[] =
{
  "error-handler.js",
  "abort.js",
  "console.js",
  "core.js",
};

static GumRuntimeScript g_runtime_scripts[G_N_ELEMENTS (g_runtime_script_files)];

static void
gum_quick_ensure_runtime_cache (void)
{
  static gsize initialized = 0;

  /* Precompile the 4 independent IIFE runtime scripts once per process as
   * JS_TAG_FUNCTION_BYTECODE — zero ESM loader privilege escalation. */
  if (g_once_init_enter (&initialized))
  {
    GResource * resource = gum_quick_get_runtime_resource ();
    JSRuntime * rt = JS_NewRuntime ();
    JSContext * ctx = (rt != NULL) ? _gum_quick_context_new (rt) : NULL;

    _gum_quick_runtime_apply_debug_flags (rt);

    if (ctx != NULL)
    {
      for (gsize i = 0; i < G_N_ELEMENTS (g_runtime_script_files); i++)
      {
        const gchar * name = g_runtime_script_files[i];
        gchar * res_path = g_strconcat (GUM_QUICK_RUNTIME_PREFIX "/", name, NULL);
        gchar * disp_name = g_strdup_printf ("<internal:%s>", name);
        GBytes * src_bytes = g_resource_lookup_data (resource, res_path,
            G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);

        g_runtime_scripts[i].filename = name;
        g_runtime_scripts[i].bytecode = NULL;

        if (src_bytes != NULL)
        {
          gsize data_size = 0;
          const guint8 * raw = g_bytes_get_data (src_bytes, &data_size);
          gchar * copy = g_malloc (data_size + 1);
          JSValue compiled;

          if (data_size > 0)
            memcpy (copy, raw, data_size);
          copy[data_size] = '\0';
          g_bytes_unref (src_bytes);

          compiled = JS_Eval (ctx, copy, data_size, disp_name,
              JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT |
              JS_EVAL_FLAG_COMPILE_ONLY);
          g_free (copy);

          if (!JS_IsException (compiled))
          {
            size_t bc_size = 0;
            uint8_t * bc = JS_WriteObject (ctx, &bc_size, compiled,
                JS_WRITE_OBJ_BYTECODE);
            if (bc != NULL)
            {
              g_runtime_scripts[i].bytecode = g_bytes_new (bc, bc_size);
              js_free (ctx, bc);
            }
            JS_FreeValue (ctx, compiled);
          }
          else
          {
            JSValue exc = JS_GetException (ctx);
            const char * msg = JS_ToCString (ctx, exc);
            g_warning ("runtime compile failed for %s: %s", disp_name,
                msg != NULL ? msg : "unknown");
            if (msg != NULL)
              JS_FreeCString (ctx, msg);
            JS_FreeValue (ctx, exc);
          }
        }
        g_free (disp_name);
        g_free (res_path);
      }
    }

    if (ctx != NULL)
      JS_FreeContext (ctx);
    if (rt != NULL)
      JS_FreeRuntime (rt);

    g_once_init_leave (&initialized, 1);
  }
}

static GHashTable *
gum_quick_esm_ensure_assets (GumQuickEsmState * self)
{
  if (self->es_assets == NULL)
  {
    self->es_assets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
        (GDestroyNotify) gum_es_asset_unref);
  }
  return self->es_assets;
}

void
_gum_quick_esm_init (GumQuickEsmState * self,
                     GumQuickCore * core,
                     JSContext * ctx)
{
  (void) core;

  self->es_assets = NULL;
  self->pending_module_inits = g_hash_table_new (NULL, NULL);

  gum_quick_ensure_runtime_cache ();

  JS_SetModuleLoaderFunc2 (JS_GetRuntime (ctx),
      NULL,
      gum_load_module,
      gum_check_import_attributes,
      self);
  JS_SetModuleNormalizeFunc2 (JS_GetRuntime (ctx),
      gum_normalize_module_name);
}

void
_gum_quick_esm_populate_bootstrap (GumQuickEsmState * self,
                                   JSContext * ctx,
                                   JSValue prim)
{
  (void) self;
  JS_SetPropertyFunctionList (ctx, prim, gumjs_esm_prim_entries,
      G_N_ELEMENTS (gumjs_esm_prim_entries));
}

void
_gum_quick_esm_flush (GumQuickEsmState * self)
{
  if (self->pending_module_inits != NULL)
  {
    GHashTableIter mod_iter;
    gpointer mod_key;
    GPtrArray * ops = g_ptr_array_new ();

    g_hash_table_iter_init (&mod_iter, self->pending_module_inits);
    while (g_hash_table_iter_next (&mod_iter, &mod_key, NULL))
    {
      g_ptr_array_add (ops, mod_key);
      g_hash_table_iter_steal (&mod_iter);
    }
    for (guint i = 0; i < ops->len; i++)
    {
      GumQuickModuleInitOperation * op = g_ptr_array_index (ops, i);
      GSource * source = g_steal_pointer (&op->source);
      if (source != NULL)
      {
        g_source_destroy (source);
        g_source_unref (source);
      }
    }
    g_ptr_array_unref (ops);
  }
}

void
_gum_quick_esm_dispose (GumQuickEsmState * self)
{
  _gum_quick_esm_flush (self);
}

void
_gum_quick_esm_finalize (GumQuickEsmState * self)
{
  g_clear_pointer (&self->pending_module_inits, g_hash_table_unref);
  g_clear_pointer (&self->es_assets, g_hash_table_unref);
}

gboolean
_gum_quick_esm_load_runtime (GumQuickEsmState * self,
                             JSContext * ctx,
                             JSValue prim,
                             GError ** error)
{
  (void) self;

  gum_quick_ensure_runtime_cache ();

  for (gsize i = 0; i < G_N_ELEMENTS (g_runtime_scripts); i++)
  {
    GBytes * bc = g_runtime_scripts[i].bytecode;
    gsize bc_size = 0;
    const guint8 * bc_data;
    JSValue script, fn, ret;

    if (bc == NULL)
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
          "Built-in runtime script '%s' is missing",
          g_runtime_script_files[i]);
      return FALSE;
    }

    bc_data = g_bytes_get_data (bc, &bc_size);
    script = JS_ReadObject (ctx, bc_data, bc_size, JS_READ_OBJ_BYTECODE);
    if (JS_IsException (script))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, error);
      JS_FreeValue (ctx, exc);
      return FALSE;
    }

    fn = JS_EvalFunction (ctx, script);
    if (JS_IsException (fn))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, error);
      JS_FreeValue (ctx, exc);
      return FALSE;
    }

    ret = JS_Call (ctx, fn, JS_UNDEFINED, 1, &prim);
    JS_FreeValue (ctx, fn);
    if (JS_IsException (ret))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, error);
      JS_FreeValue (ctx, exc);
      return FALSE;
    }
    JS_FreeValue (ctx, ret);
  }

  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_load)
{
  GumQuickEsmState * esm = core->esm;
  GHashTable * es_assets = gum_quick_esm_ensure_assets (esm);
  const gchar * name, * source;
  JSValue perform_init, module;
  gchar * name_copy;
  GumQuickModuleInitOperation * op;
  GSource * gsource;

  if (core->flushing)
    return _gum_quick_throw_literal (ctx, "VM is unloading");

  if (!_gum_quick_args_parse (args, "ssF", &name, &source, &perform_init))
    return JS_EXCEPTION;

  if (name[0] == '\0')
    return _gum_quick_throw_literal (ctx, "module name must not be empty");

  if (g_str_has_prefix (name, GUM_QUICK_RUNTIME_PREFIX "/") ||
      g_strcmp0 (name, GUM_QUICK_RUNTIME_PREFIX) == 0)
    return gum_quick_throw (ctx, "module name '%s' is reserved", name);

  if (g_hash_table_contains (es_assets, name))
    return gum_quick_throw (ctx, "module '%s' already exists", name);

  module = JS_Eval (ctx, source, strlen (source), name,
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY |
      JS_EVAL_FLAG_BACKTRACE_BARRIER);
  if (JS_IsException (module))
    return _gum_quick_rethrow_parse_error (ctx, name);

  _gum_quick_populate_import_meta (ctx, JS_VALUE_GET_PTR (module), name);

  name_copy = g_strdup (name);
  g_hash_table_insert (es_assets, name_copy,
      gum_es_asset_new (name_copy, NULL, 0, NULL));

  op = g_slice_new0 (GumQuickModuleInitOperation);
  op->name = g_strdup (name);
  op->module = module;
  op->perform_init = JS_DupValue (ctx, perform_init);
  op->core = core;

  gsource = g_idle_source_new ();
  g_source_set_priority (gsource, G_PRIORITY_DEFAULT);
  op->source = g_source_ref (gsource);
  g_source_set_callback (gsource, (GSourceFunc) gum_quick_esm_init_module,
      op, (GDestroyNotify) gum_quick_module_init_op_free);
  g_hash_table_add (esm->pending_module_inits, op);
  g_source_attach (gsource, core->js_context);
  g_source_unref (gsource);

  _gum_quick_core_pin (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_untrack_module)
{
  const gchar * name;
  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;
  if (core->esm != NULL && core->esm->es_assets != NULL)
    g_hash_table_remove (core->esm->es_assets, name);
  return JS_UNDEFINED;
}

static void
gum_quick_module_init_op_free (GumQuickModuleInitOperation * op)
{
  GumQuickCore * self = op->core;
  GumQuickScope scope;

  if (self != NULL && self->ctx != NULL)
  {
    JSContext * ctx = self->ctx;
    _gum_quick_scope_enter (&scope, self);
    if (self->esm != NULL && self->esm->pending_module_inits != NULL)
      g_hash_table_remove (self->esm->pending_module_inits, op);
    if (!JS_IsUndefined (op->module))
    {
      if (self->esm != NULL && self->esm->es_assets != NULL)
        g_hash_table_remove (self->esm->es_assets, op->name);
      JS_FreeValue (ctx, op->module);
      op->module = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (op->perform_init))
    {
      JS_FreeValue (ctx, op->perform_init);
      op->perform_init = JS_UNDEFINED;
    }
    g_clear_pointer (&op->source, g_source_unref);
    _gum_quick_core_unpin (self);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    g_clear_pointer (&op->source, g_source_unref);
  }

  g_free (op->name);
  g_slice_free (GumQuickModuleInitOperation, op);
}

static gboolean
gum_quick_esm_init_module (GumQuickModuleInitOperation * op)
{
  GumQuickCore * self = op->core;
  JSContext * ctx = self->ctx;
  GumQuickScope scope;
  JSModuleDef * mod;
  JSValue mod_val;
  JSValue result;
  JSValue ns = JS_UNDEFINED;
  gboolean failed = FALSE;

  _gum_quick_scope_enter (&scope, self);

  if (self->esm != NULL && self->esm->pending_module_inits != NULL)
    g_hash_table_remove (self->esm->pending_module_inits, op);

  if (self->flushing || ctx == NULL)
  {
    _gum_quick_scope_leave (&scope);
    return G_SOURCE_REMOVE;
  }

  mod_val = op->module;
  op->module = JS_UNDEFINED;
  mod = JS_VALUE_GET_PTR (mod_val);
  result = JS_EvalFunction (ctx, mod_val);
  if (JS_IsException (result) || JS_HasException (ctx))
  {
    JSValue exception;
    if (!JS_IsException (result))
      JS_FreeValue (ctx, result);
    exception = JS_GetException (ctx);
    result = JS_NewSettledPromise (ctx, TRUE, exception);
    if (JS_IsException (result))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
      _gum_quick_core_on_unhandled_exception (self, exception);
    }
    else
    {
      JS_PromiseMarkAsHandled (ctx, result);
      _gum_quick_core_clear_unhandled_rejection (self, result);
    }
    JS_FreeValue (ctx, exception);
    failed = TRUE;
  }
  else if (JS_PromiseState (ctx, result) == JS_PROMISE_REJECTED)
  {
    failed = TRUE;
  }
  else
  {
    ns = JS_GetModuleNamespace (ctx, mod);
    if (JS_IsException (ns))
    {
      JSValue exception = JS_GetException (ctx);
      JS_FreeValue (ctx, result);
      result = JS_NewSettledPromise (ctx, TRUE, exception);
      if (JS_IsException (result))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
        _gum_quick_core_on_unhandled_exception (self, exception);
      }
      else
      {
        JS_PromiseMarkAsHandled (ctx, result);
        _gum_quick_core_clear_unhandled_rejection (self, result);
      }
      JS_FreeValue (ctx, exception);
      ns = JS_UNDEFINED;
      failed = TRUE;
    }
  }

  if (failed && self->esm != NULL && self->esm->es_assets != NULL)
    g_hash_table_remove (self->esm->es_assets, op->name);

  if (!JS_IsException (result))
  {
    JSValue argv[2] = { result, ns };
    _gum_quick_scope_call_void (&scope, op->perform_init, JS_UNDEFINED,
        2, argv);
  }
  JS_FreeValue (ctx, ns);
  if (!JS_IsException (result))
    JS_FreeValue (ctx, result);

  _gum_quick_scope_leave (&scope);

  return G_SOURCE_REMOVE;
}

static gboolean
gum_quick_get_prop_int64 (JSContext * ctx,
                          JSValueConst obj,
                          const gchar * prop,
                          gint64 * out_val)
{
  JSValue v = JS_GetPropertyStr (ctx, obj, prop);
  gboolean ok = FALSE;

  if (JS_IsException (v))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  if (JS_IsNumber (v) && JS_ToInt64 (ctx, out_val, v) == 0)
    ok = TRUE;
  else if (JS_HasException (ctx))
    JS_FreeValue (ctx, JS_GetException (ctx));

  JS_FreeValue (ctx, v);
  return ok;
}

static gboolean
gum_quick_is_syntax_error (JSContext * ctx,
                           JSValueConst exc)
{
  JSValue name_val;
  const char * name;
  gboolean is_syntax = FALSE;

  if (!JS_IsObject (exc))
    return FALSE;

  name_val = JS_GetPropertyStr (ctx, exc, "name");
  if (JS_IsException (name_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  if (JS_IsString (name_val))
  {
    name = JS_ToCString (ctx, name_val);
    if (name != NULL)
    {
      is_syntax = (strcmp (name, "SyntaxError") == 0);
      JS_FreeCString (ctx, name);
    }
    else if (JS_HasException (ctx))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }
  JS_FreeValue (ctx, name_val);

  return is_syntax;
}

static gboolean
gum_quick_get_parse_error_pos (JSContext * ctx,
                               JSValueConst exc,
                               const gchar * filename,
                               guint64 * out_line,
                               guint64 * out_col)
{
  JSValue file_val;
  JSValue stack_val;
  const char * stack;
  const char * p;
  gsize fname_len;
  gchar * end = NULL;
  guint64 line, col;
  gboolean found = FALSE;

  if (!JS_IsObject (exc))
    return FALSE;

  /* Live VMs install Error.prepareStackTrace, which stamps fileName/line/column. */
  file_val = JS_GetPropertyStr (ctx, exc, "fileName");
  if (JS_IsException (file_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }
  else if (JS_IsString (file_val))
  {
    const char * err_file = JS_ToCString (ctx, file_val);
    gboolean same_file = (err_file != NULL && strcmp (err_file, filename) == 0);
    if (err_file != NULL)
      JS_FreeCString (ctx, err_file);
    else if (JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    JS_FreeValue (ctx, file_val);

    if (!same_file)
      return FALSE;

    {
      gint64 l = 0, c = 0;
      if (gum_quick_get_prop_int64 (ctx, exc, "lineNumber", &l) && l > 0)
      {
        gum_quick_get_prop_int64 (ctx, exc, "columnNumber", &c);
        *out_line = (guint64) l;
        *out_col = (c > 0) ? (guint64) c : 0;
        return TRUE;
      }
    }
    return FALSE;
  }
  else
  {
    JS_FreeValue (ctx, file_val);
  }

  /* Bare contexts (e.g. AOT compile) emit "    at <filename>:<line>:<col>\n". */
  stack_val = JS_GetPropertyStr (ctx, exc, "stack");
  if (JS_IsException (stack_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  if (!JS_IsString (stack_val))
  {
    JS_FreeValue (ctx, stack_val);
    return FALSE;
  }

  stack = JS_ToCString (ctx, stack_val);
  if (stack == NULL)
  {
    if (JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    JS_FreeValue (ctx, stack_val);
    return FALSE;
  }

  p = stack;
  while (*p == ' ' || *p == '\t')
    p++;
  fname_len = strlen (filename);
  if (g_str_has_prefix (p, "at ") &&
      strncmp (p + 3, filename, fname_len) == 0 &&
      p[3 + fname_len] == ':')
  {
    const gchar * num = p + 3 + fname_len + 1;
    line = g_ascii_strtoull (num, &end, 10);
    if (end > num && *end == ':')
    {
      const gchar * col_start = end + 1;
      col = g_ascii_strtoull (col_start, &end, 10);
      if (end > col_start && (*end == '\n' || *end == '\0'))
      {
        *out_line = line;
        *out_col = col;
        found = TRUE;
      }
    }
  }

  JS_FreeCString (ctx, stack);
  JS_FreeValue (ctx, stack_val);
  return found;
}

static gchar *
gum_quick_dup_exc_message (JSContext * ctx,
                           JSValueConst exc)
{
  JSValue msg_val;
  gchar * copy = NULL;

  if (!JS_IsObject (exc))
    return NULL;

  msg_val = JS_GetPropertyStr (ctx, exc, "message");
  if (JS_IsException (msg_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return NULL;
  }
  if (JS_IsString (msg_val))
  {
    const char * s = JS_ToCString (ctx, msg_val);
    if (s != NULL)
    {
      copy = g_strdup (s);
      JS_FreeCString (ctx, s);
    }
    else if (JS_HasException (ctx))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }
  JS_FreeValue (ctx, msg_val);

  return copy;
}

static gboolean
gum_quick_prefer_module_exception (JSContext * ctx,
                                   JSValueConst global_exc,
                                   JSValueConst module_exc,
                                   const gchar * filename)
{
  guint64 g_line = 0, g_col = 0;
  guint64 m_line = 0, m_col = 0;

  /* Non-SyntaxError or error outside @filename means ESM parsing succeeded
   * and failure occurred later while loading/resolving imported modules. */
  if (!gum_quick_is_syntax_error (ctx, module_exc) ||
      !gum_quick_get_parse_error_pos (ctx, module_exc, filename, &m_line, &m_col))
    return TRUE;

  if (!gum_quick_get_parse_error_pos (ctx, global_exc, filename, &g_line, &g_col))
    return FALSE;

  if (m_line != g_line)
    return m_line > g_line;
  if (m_col != g_col)
    return m_col > g_col;

  /* QuickJS js_parse_error() leaves col_num at 1 on many single-line errors:
   * differing messages at the same position mean global choked on ESM syntax,
   * unless module rejected `await` as a reserved identifier. */
  {
    gchar * g_msg = gum_quick_dup_exc_message (ctx, global_exc);
    gchar * m_msg = gum_quick_dup_exc_message (ctx, module_exc);
    gboolean prefer_mod = (g_msg != NULL && m_msg != NULL &&
        strcmp (g_msg, m_msg) != 0 &&
        strstr (m_msg, "reserved identifier") == NULL);
    g_free (g_msg);
    g_free (m_msg);
    return prefer_mod;
  }
}

JSValue
_gum_quick_compile_source (JSContext * ctx,
                           const gchar * source,
                           gsize source_len,
                           const gchar * filename,
                           gboolean * out_is_module)
{
  const gchar * fname = (filename != NULL && filename[0] != '\0')
      ? filename
      : "<eval>";
  gboolean force_module = g_str_has_suffix (fname, ".mjs");
  JSValue compiled;
  JSValue global_exc;
  JSValue module_exc;

  if (force_module)
  {
    compiled = JS_Eval (ctx, source, source_len, fname,
        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
    if (!JS_IsException (compiled) && out_is_module != NULL)
      *out_is_module = TRUE;
    return compiled;
  }

  /* Compile with QuickJS's own parser: strict global first so plain scripts
   * keep global bindings, retrying as ES Module only on compile failure. */
  compiled = JS_Eval (ctx, source, source_len, fname,
      JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
  if (!JS_IsException (compiled))
  {
    if (out_is_module != NULL)
      *out_is_module = FALSE;
    return compiled;
  }

  global_exc = JS_GetException (ctx);
  if (!gum_quick_is_syntax_error (ctx, global_exc))
    return JS_Throw (ctx, global_exc);

  compiled = JS_Eval (ctx, source, source_len, fname,
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
  if (!JS_IsException (compiled))
  {
    JS_FreeValue (ctx, global_exc);
    if (out_is_module != NULL)
      *out_is_module = TRUE;
    return compiled;
  }

  module_exc = JS_GetException (ctx);
  if (gum_quick_prefer_module_exception (ctx, global_exc, module_exc, fname))
  {
    JS_FreeValue (ctx, global_exc);
    return JS_Throw (ctx, module_exc);
  }

  JS_FreeValue (ctx, module_exc);
  return JS_Throw (ctx, global_exc);
}

static char *
gum_compile_stub_normalize (JSContext * ctx,
                            const char * base_name,
                            const char * name,
                            void * opaque)
{
  (void) base_name;
  (void) opaque;
  return js_strdup (ctx, name);
}

static JSModuleDef *
gum_compile_stub_load (JSContext * ctx,
                       const char * module_name,
                       void * opaque,
                       JSValueConst attributes)
{
  (void) opaque;
  (void) attributes;
  return JS_NewCModule (ctx, module_name, NULL);
}

static int
gum_check_import_attributes (JSContext * ctx,
                             void * opaque,
                             JSValueConst attributes)
{
  JSPropertyEnum * tab = NULL;
  uint32_t len = 0;

  (void) opaque;
  if (JS_IsUndefined (attributes) || JS_IsNull (attributes))
    return 0;
  if (!JS_IsObject (attributes))
  {
    JS_ThrowTypeError (ctx, "import attributes must be an object");
    return -1;
  }

  if (JS_GetOwnPropertyNames (ctx, &tab, &len, attributes,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
    return -1;

  for (uint32_t i = 0; i < len; i++)
  {
    const char * key = JS_AtomToCString (ctx, tab[i].atom);
    JSValue val;
    const char * str;

    if (key == NULL)
      goto fail;
    if (g_strcmp0 (key, "type") != 0)
    {
      JS_ThrowTypeError (ctx, "unsupported import attribute '%s'", key);
      JS_FreeCString (ctx, key);
      goto fail;
    }
    JS_FreeCString (ctx, key);

    val = JS_GetProperty (ctx, attributes, tab[i].atom);
    if (JS_IsException (val))
      goto fail;
    if (!JS_IsString (val))
    {
      JS_FreeValue (ctx, val);
      JS_ThrowTypeError (ctx, "import attribute 'type' must be a string");
      goto fail;
    }
    str = JS_ToCString (ctx, val);
    JS_FreeValue (ctx, val);
    if (str == NULL)
      goto fail;
    if (g_strcmp0 (str, "json") != 0)
    {
      JS_ThrowTypeError (ctx, "unsupported import attribute type '%s'", str);
      JS_FreeCString (ctx, str);
      goto fail;
    }
    JS_FreeCString (ctx, str);
  }

  JS_FreePropertyEnum (ctx, tab, len);
  return 0;

fail:
  JS_FreePropertyEnum (ctx, tab, len);
  return -1;
}

static int
gum_compile_check_import_attributes (JSContext * ctx,
                                     void * opaque,
                                     JSValueConst attributes)
{
  JSPropertyEnum * tab = NULL;
  uint32_t len = 0;

  if (gum_check_import_attributes (ctx, opaque, attributes) < 0)
    return -1;
  if (JS_IsUndefined (attributes) || JS_IsNull (attributes))
    return 0;
  if (JS_GetOwnPropertyNames (ctx, &tab, &len, attributes,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
    return -1;
  JS_FreePropertyEnum (ctx, tab, len);
  if (len > 0)
  {
    JS_ThrowTypeError (ctx,
        "static import attributes are not preserved in QuickJS bytecode; "
        "run source directly or use dynamic import()");
    return -1;
  }
  return 0;
}

static gboolean
gum_is_json_import (JSContext * ctx,
                    JSValueConst attributes,
                    gboolean * out_is_json)
{
  JSValue val;
  const char * str;

  *out_is_json = FALSE;
  if (JS_IsUndefined (attributes) || !JS_IsObject (attributes))
    return TRUE;

  val = JS_GetPropertyStr (ctx, attributes, "type");
  if (JS_IsException (val))
    return FALSE;
  if (JS_IsString (val))
  {
    str = JS_ToCString (ctx, val);
    JS_FreeValue (ctx, val);
    if (str == NULL)
      return FALSE;
    *out_is_json = (g_strcmp0 (str, "json") == 0);
    JS_FreeCString (ctx, str);
    return TRUE;
  }
  JS_FreeValue (ctx, val);
  return TRUE;
}

static int
gum_json_module_init (JSContext * ctx,
                      JSModuleDef * m)
{
  JSValue val = JS_GetModulePrivateValue (ctx, m);
  JS_SetModulePrivateValue (ctx, m, JS_UNDEFINED);
  return JS_SetModuleExport (ctx, m, "default", val);
}

static JSModuleDef *
gum_create_json_module (JSContext * ctx,
                        const char * module_name,
                        const gchar * data,
                        gsize size,
                        gboolean nul_terminated)
{
  gchar * copy = nul_terminated ? NULL : g_strndup (data, size);
  const gchar * json_buf = (copy != NULL) ? copy : data;
  JSValue val;
  JSModuleDef * m;

  /* Parse before JS_NewCModule so syntax errors leave loaded_modules clean. */
  val = JS_ParseJSON (ctx, json_buf, size, module_name);
  g_free (copy);
  if (JS_IsException (val))
    return NULL;

  m = JS_NewCModule (ctx, module_name, gum_json_module_init);
  if (m == NULL)
  {
    JS_FreeValue (ctx, val);
    return NULL;
  }
  if (JS_AddModuleExport (ctx, m, "default") != 0)
  {
    JS_FreeValue (ctx, val);
    return NULL;
  }
  JS_SetModulePrivateValue (ctx, m, val); /* steals val */
  return m;
}

GBytes *
_gum_quick_esm_compile_bytecode (const gchar * name,
                         const gchar * source,
                         GError ** error)
{
  JSRuntime * rt;
  JSContext * ctx;
  gchar * filename;
  JSValue val;
  GBytes * bytes = NULL;

  if (name != NULL && g_str_has_suffix (name, ".json"))
  {
    g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Cannot compile JSON module '%s' to bytecode", name);
    return NULL;
  }

  rt = JS_NewRuntime ();
  if (rt == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to allocate QuickJS runtime");
    return NULL;
  }
  _gum_quick_runtime_apply_debug_flags (rt);
  ctx = _gum_quick_context_new (rt);
  if (ctx == NULL)
  {
    JS_FreeRuntime (rt);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Failed to allocate QuickJS context");
    return NULL;
  }

  /* Strip any build-host directory prefix to a portable basename so AOT .qjs
   * bytecode resolves relative imports against runtime script_path. */
  if (name == NULL || name[0] == '\0')
  {
    filename = g_strdup ("<compile>");
  }
  else if (name[0] == '<')
  {
    filename = g_strdup (name);
  }
  else
  {
    gchar * base = g_path_get_basename (name);
    if (g_str_has_suffix (base, ".js") || g_str_has_suffix (base, ".mjs"))
      filename = base;
    else
    {
      filename = g_strconcat (base, ".js", NULL);
      g_free (base);
    }
  }

  /* Single-file ESM compilation: record raw specifiers; load deps at runtime.
   * Upstream QuickJS v0.19 JS_WriteObject drops static req_module_entries.attributes. */
  JS_SetModuleLoaderFunc2 (rt, gum_compile_stub_normalize,
      gum_compile_stub_load, gum_compile_check_import_attributes, NULL);

  val = _gum_quick_compile_source (ctx, source, strlen (source), filename, NULL);

  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    const char * msg = JS_ToCString (ctx, exc);
    guint64 line = 0, col = 0;

    gum_quick_get_parse_error_pos (ctx, exc, filename, &line, &col);
    g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
        "Script(line %" G_GUINT64_FORMAT "): %s",
        line, msg != NULL ? msg : "syntax error");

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

  g_free (filename);
  JS_FreeContext (ctx);
  JS_FreeRuntime (rt);

  return bytes;
}

GBytes *
gum_quick_compile_bytecode (const gchar * source,
                            const gchar * filename,
                            GError ** error)
{
  g_return_val_if_fail (source != NULL, NULL);
  return _gum_quick_esm_compile_bytecode (
      (filename != NULL && filename[0] != '\0') ? filename : "<compile>",
      source, error);
}

static JSModuleDef *
gum_load_module (JSContext * ctx,
                 const char * module_name,
                 void * opaque,
                 JSValueConst attributes)
{
  GumQuickEsmState * program = opaque;
  GumESAsset * asset;
  JSValue val;
  JSModuleDef * mod;
  gboolean is_json = FALSE;
  gboolean is_json_path;

  if (!gum_is_json_import (ctx, attributes, &is_json))
    return NULL;
  is_json_path = g_str_has_suffix (module_name, ".json");

  asset = (program->es_assets != NULL)
      ? g_hash_table_lookup (program->es_assets, module_name)
      : NULL;
  if (asset != NULL)
  {
    if (is_json)
      return gum_create_json_module (ctx, module_name, asset->data,
          asset->data_size, FALSE);
    if (is_json_path)
    {
      JS_ThrowTypeError (ctx,
          "module '%s' needs an import attribute of { type: 'json' }",
          module_name);
      return NULL;
    }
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

    if (vm != NULL && (_gum_quick_is_native_module_path (module_name) ||
        _gum_quick_host_is_preloaded_native (vm, module_name)))
    {
      if (is_json)
      {
        JS_ThrowTypeError (ctx,
            "native module '%s' cannot be imported with { type: 'json' }",
            module_name);
        return NULL;
      }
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

    if (!is_json && is_json_path)
    {
      JS_ThrowTypeError (ctx,
          "module '%s' needs an import attribute of { type: 'json' }",
          module_name);
      return NULL;
    }

    if (!g_file_get_contents (module_name, &contents, &size, &err))
    {
      JS_ThrowPlainError (ctx, "%s",
          err != NULL ? err->message : "failed to read module");
      g_clear_error (&err);
      return NULL;
    }

    if (is_json)
    {
      mod = gum_create_json_module (ctx, module_name, contents, size, TRUE);
      g_free (contents);
      return mod;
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

  JS_ThrowPlainError (ctx, "could not load module '%s'", module_name);
  return NULL;
}

void
_gum_quick_populate_import_meta (JSContext * ctx,
                                 JSModuleDef * mod,
                                 const gchar * name)
{
  JSValue meta;
  gchar * url = NULL;
  gchar * dir = NULL;
  gchar * file = NULL;

  meta = JS_GetImportMeta (ctx, mod);
  if (JS_IsException (meta))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return;
  }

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
    file = g_strdup (name);
  }
  else
  {
    gchar * abs = g_canonicalize_filename (name, NULL);
    url = g_filename_to_uri (abs, NULL, NULL);
    if (url == NULL)
      url = g_strconcat ("file://", abs, NULL);
    dir = g_path_get_dirname (abs);
    file = abs;
  }

  {
    JSValue url_val = JS_NewString (ctx, url);
    if (JS_IsException (url_val) ||
        JS_DefinePropertyValueStr (ctx, meta, "url", url_val, JS_PROP_C_W_E) < 0)
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  {
    JSValue dir_val = JS_NewString (ctx, dir);
    if (JS_IsException (dir_val) ||
        JS_DefinePropertyValueStr (ctx, meta, "dirname", dir_val, JS_PROP_C_W_E) < 0)
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  if (file != NULL)
  {
    JSValue file_val = JS_NewString (ctx, file);
    if (JS_IsException (file_val) ||
        JS_DefinePropertyValueStr (ctx, meta, "filename", file_val, JS_PROP_C_W_E) < 0)
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  g_free (file);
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
    return JS_ThrowPlainError (ctx, "module '%s' has no source", asset->name);

  if (asset->data_size > 0 &&
      ((const guint8 *) asset->data)[0] == GUM_QUICKJS_BYTECODE_MAGIC)
  {
    val = JS_ReadObject (ctx, asset->data, asset->data_size,
        JS_READ_OBJ_BYTECODE);
  }
  else
  {
    val = JS_Eval (ctx, (const gchar *) asset->data, asset->data_size,
        asset->name,
        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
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

gchar *
_gum_quick_canonicalize_path (const gchar * path,
                              gboolean require_existing)
{
  if (path == NULL || path[0] == '\0')
    return NULL;

#ifdef G_OS_UNIX
  {
    char * resolved = realpath (path, NULL);
    if (resolved != NULL)
    {
      gchar * copy = g_strdup (resolved);
      free (resolved);
      return copy;
    }
  }
#else
  if (require_existing && !g_file_test (path, G_FILE_TEST_EXISTS))
    return NULL;
  return g_canonicalize_filename (path, NULL);
#endif

  return require_existing ? NULL : g_canonicalize_filename (path, NULL);
}

static gchar *
gum_try_regular_file (const gchar * path)
{
  if (path == NULL || !g_file_test (path, G_FILE_TEST_IS_REGULAR))
    return NULL;

  return _gum_quick_canonicalize_path (path, FALSE);
}

static gchar *
gum_resolve_disk_module_path (const gchar * candidate,
                              gboolean allow_native,
                              gboolean report_disabled_native)
{
  static const gchar * const extensions[] = { ".js", ".mjs" };
  gchar * found;

  if (candidate == NULL || !g_path_is_absolute (candidate))
    return NULL;

  if (_gum_quick_is_native_module_path (candidate))
    return (allow_native || report_disabled_native)
        ? _gum_quick_host_resolve_native_path (candidate, FALSE)
        : NULL;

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

  if (allow_native)
  {
    found = _gum_quick_host_resolve_native_path (candidate, FALSE);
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

    if (allow_native)
    {
      gchar * idx_base = g_strconcat (candidate, "/index", NULL);
      found = _gum_quick_host_resolve_native_path (idx_base, FALSE);
      g_free (idx_base);
      if (found != NULL)
        return found;
    }
  }

  /* When native modules are disabled, only probe .so after all JS candidates
   * (including dir/index.js) fail so .so never shadows JS, yet importing a
   * native-only stem surfaces a clear "disabled" policy error. */
  if (!allow_native && report_disabled_native)
    return _gum_quick_host_resolve_native_path (candidate, TRUE);

  return NULL;
}

static gchar *
gum_resolve_installed_js_module (const gchar * subpath)
{
  const gchar * env_dir;
  const gchar * dirs[2];
  guint n_dirs = 0;

  if (!_gum_quick_is_safe_module_subpath (subpath))
    return NULL;

  env_dir = g_getenv ("GQJS_JS_DIR");
  if (env_dir != NULL && env_dir[0] != '\0')
    dirs[n_dirs++] = env_dir;
#ifdef GQJS_DATADIR
  dirs[n_dirs++] = GQJS_DATADIR "/gumqjs";
#endif

  for (guint i = 0; i < n_dirs; i++)
  {
    gchar * base_dir = g_canonicalize_filename (dirs[i], NULL);
    gchar * cand = g_build_filename (base_dir, subpath, NULL);
    gchar * resolved = gum_resolve_disk_module_path (cand, FALSE, FALSE);
    g_free (cand);
    g_free (base_dir);
    if (resolved != NULL)
      return resolved;
  }

  return NULL;
}

static char *
gum_normalize_module_name (JSContext * ctx,
                           const char * base_name,
                           const char * name,
                           JSValueConst attributes,
                           void * opaque)
{
  GumQuickEsmState * self = opaque;
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickVm * vm = (core != NULL) ? core->vm : NULL;
  gboolean is_json = FALSE;
  gboolean allow_native;
  gboolean is_relative;
  char * result;
  const char * base_dir_end;
  gboolean base_is_abs;
  guint base_dir_length;
  const char * cursor;

  if (!gum_is_json_import (ctx, attributes, &is_json))
    return NULL;
  allow_native = !is_json && _gum_quick_host_allows_native_modules (vm);

  is_relative = (strcmp (name, ".") == 0 ||
      strcmp (name, "..") == 0 ||
      g_str_has_prefix (name, "./") ||
      g_str_has_prefix (name, "../"));

  if (!is_relative)
  {
    GumESAsset * asset = (self->es_assets != NULL)
        ? g_hash_table_lookup (self->es_assets, name)
        : NULL;
    if (asset != NULL)
      return js_strdup (ctx, asset->name);

    if (g_str_has_prefix (name, "file://"))
    {
      gchar * uri_path = g_filename_from_uri (name, NULL, NULL);
      if (uri_path != NULL)
      {
        gchar * canon = g_canonicalize_filename (uri_path, NULL);
        gchar * disk = gum_resolve_disk_module_path (canon, allow_native, TRUE);
        if (disk != NULL)
        {
          result = js_strdup (ctx, disk);
          g_free (disk);
        }
        else
        {
          result = js_strdup (ctx, canon);
        }
        g_free (canon);
        g_free (uri_path);
        return result;
      }
    }

    if (g_str_has_prefix (name, "gumqjs/"))
    {
      gchar * builtin_js = gum_resolve_installed_js_module (name + 7);
      if (builtin_js != NULL)
      {
        result = js_strdup (ctx, builtin_js);
        g_free (builtin_js);
        return result;
      }
    }

    if (vm != NULL)
    {
      gchar * alias_dir = NULL;
      const gchar * subpath = NULL;
      if (_gum_quick_host_lookup_module_dir_alias (vm, name, &alias_dir,
          &subpath))
      {
        gchar * resolved = NULL;
        if (_gum_quick_is_safe_module_subpath (subpath))
        {
          gchar * cand = g_build_filename (alias_dir, subpath, NULL);
          resolved = gum_resolve_disk_module_path (cand, FALSE, FALSE);
          g_free (cand);
          if (resolved != NULL &&
              (!_gum_quick_path_is_within_dir (resolved, alias_dir) ||
               _gum_quick_is_native_module_path (resolved)))
          {
            g_clear_pointer (&resolved, g_free);
          }
        }
        g_free (alias_dir);
        if (resolved != NULL)
        {
          result = js_strdup (ctx, resolved);
          g_free (resolved);
          return result;
        }
        JS_ThrowReferenceError (ctx, "could not resolve module '%s'", name);
        return NULL;
      }
    }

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
      gchar * disk = gum_resolve_disk_module_path (name, allow_native, TRUE);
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
  base_is_abs = (base_name != NULL && base_name[0] == '/');
  base_dir_length = (base_dir_end != NULL) ? (guint) (base_dir_end - base_name) : 0;

  result = js_malloc (ctx, base_dir_length + 1 + strlen (name) + 1);
  if (result == NULL)
    return NULL;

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
    else if (strcmp (cursor, ".") == 0)
    {
      cursor += 1;
      break;
    }
    else if (g_str_has_prefix (cursor, "../") || strcmp (cursor, "..") == 0)
    {
      char * new_end;
      gsize advance = (cursor[2] == '/') ? 3 : 2;

      if (result[0] == '\0')
      {
        /* Above root '/' on an absolute base: POSIX clamps /.. to /. */
        if (base_is_abs)
        {
          cursor += advance;
          continue;
        }
        break;
      }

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
      cursor += advance;
    }
    else
    {
      break;
    }
  }

  if (result[0] != '\0' || base_is_abs)
    strcat (result, "/");
  strcat (result, cursor);

  if (self->es_assets != NULL &&
      g_hash_table_contains (self->es_assets, result))
    return result;

  if (base_dir_end != NULL)
  {
    gchar * abs_cand = g_path_is_absolute (result)
        ? g_strdup (result)
        : g_canonicalize_filename (result, NULL);
    gchar * disk = gum_resolve_disk_module_path (abs_cand, allow_native, TRUE);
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
    gchar * disk = NULL;

    /* Compiled .qjs modules carry a basename; resolve relative to script_path first. */
    if (vm != NULL)
    {
      gchar * script_path = _gum_quick_vm_dup_script_path (vm);
      if (script_path != NULL && g_path_is_absolute (script_path))
      {
        gchar * script_dir = g_path_get_dirname (script_path);
        gchar * cand = g_canonicalize_filename (name, script_dir);
        disk = gum_resolve_disk_module_path (cand, allow_native, TRUE);
        g_free (cand);
        g_free (script_dir);
      }
      g_free (script_path);
    }

    if (disk == NULL)
    {
      gchar * cwd_cand = g_canonicalize_filename (name, NULL);
      disk = gum_resolve_disk_module_path (cwd_cand, allow_native, TRUE);
      g_free (cwd_cand);
    }

    if (disk != NULL)
    {
      js_free (ctx, result);
      result = js_strdup (ctx, disk);
      g_free (disk);
    }
  }

  return result;
}

static GumESAsset *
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

static void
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
