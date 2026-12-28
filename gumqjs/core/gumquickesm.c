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
#define GUM_QUICK_MAX_TEMPLATE_DEPTH 64

static GResource * gum_quick_get_runtime_resource (void);
static char * gum_normalize_module_name (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_load_module (JSContext * ctx,
    const char * module_name, void * opaque);
static JSValue gum_compile_module (JSContext * ctx, const GumESAsset * asset);
static char * gum_compile_stub_normalize (JSContext * ctx,
    const char * base_name, const char * name, void * opaque);
static JSModuleDef * gum_compile_stub_load (JSContext * ctx,
    const char * module_name, void * opaque);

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
  int job_rc = 0;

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
    _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  if (JS_ResolveModule (ctx, entrypoint) < 0)
  {
    /* JS_ResolveModule() frees entrypoint on failure via js_free_modules(). */
    JSValue exc = JS_GetException (ctx);
    _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  promise = JS_EvalFunction (ctx, entrypoint);
  if (JS_IsException (promise))
  {
    JSValue exc = JS_GetException (ctx);
    _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    return FALSE;
  }

  rt = JS_GetRuntime (ctx);
  while ((job_rc = JS_ExecutePendingJob (rt, &pctx)) > 0)
  {
  }
  if (job_rc < 0)
  {
    JSContext * err_ctx = (pctx != NULL) ? pctx : ctx;
    JSValue exc = JS_GetException (err_ctx);
    _gum_quick_set_error_from_exception (err_ctx, exc, error);
    JS_FreeValue (err_ctx, exc);
    JS_FreeValue (ctx, promise);
    return FALSE;
  }

  if (JS_PromiseState (ctx, promise) == JS_PROMISE_REJECTED)
  {
    JSValue reason = JS_PromiseResult (ctx, promise);
    _gum_quick_set_error_from_exception (ctx, reason, error);
    JS_FreeValue (ctx, reason);
    JS_FreeValue (ctx, promise);
    return FALSE;
  }

  JS_FreeValue (ctx, promise);
  return TRUE;
}

static gboolean
gum_quick_is_ident_char (gchar ch)
{
  return g_ascii_isalnum (ch) || ch == '_' || ch == '$';
}

static gboolean
gum_quick_word_allows_regex (const gchar * start,
                             gsize len)
{
  static const struct
  {
    const gchar * word;
    gsize len;
  } k_words[] = {
    { "return", 6 }, { "throw", 5 }, { "case", 4 }, { "typeof", 6 },
    { "void", 4 }, { "delete", 6 }, { "in", 2 }, { "instanceof", 10 },
    { "new", 3 }, { "of", 2 }, { "await", 5 }, { "yield", 5 },
    { "else", 4 }, { "do", 2 },
  };
  for (guint i = 0; i < G_N_ELEMENTS (k_words); i++)
  {
    if (k_words[i].len == len && memcmp (start, k_words[i].word, len) == 0)
      return TRUE;
  }
  return FALSE;
}

static gboolean
gum_quick_word_is_decl_kw (const gchar * start,
                           gsize len)
{
  return (len == 3 && memcmp (start, "var", 3) == 0) ||
      (len == 3 && memcmp (start, "let", 3) == 0) ||
      (len == 5 && memcmp (start, "const", 5) == 0) ||
      (len == 8 && memcmp (start, "function", 8) == 0) ||
      (len == 5 && memcmp (start, "class", 5) == 0);
}

static const gchar *
gum_quick_skip_ws_and_comments (const gchar * p,
                                gboolean allow_newline)
{
  while (*p != '\0')
  {
    if (*p == ' ' || *p == '\t' || *p == '\r' || (allow_newline && *p == '\n'))
    {
      p++;
    }
    else if (p[0] == '/' && p[1] == '/')
    {
      p += 2;
      while (*p != '\0' && *p != '\n')
        p++;
    }
    else if (p[0] == '/' && p[1] == '*')
    {
      p += 2;
      while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
        p++;
      if (*p != '\0')
        p += 2;
    }
    else
    {
      break;
    }
  }
  return p;
}

static const gchar *
gum_quick_skip_regex_literal (const gchar * p)
{
  gboolean in_class = FALSE;

  p++; /* skip opening '/' */
  while (*p != '\0' && *p != '\n' && *p != '\r')
  {
    if (*p == '\\' && p[1] != '\0')
    {
      p += 2;
      continue;
    }
    if (*p == '[')
      in_class = TRUE;
    else if (*p == ']' && in_class)
      in_class = FALSE;
    else if (*p == '/' && !in_class)
    {
      p++;
      while (g_ascii_isalpha (*p))
        p++;
      return p;
    }
    p++;
  }
  return p;
}

static const gchar *
gum_quick_skip_template_literal (const gchar * p,
                                 guint nesting)
{
  p++; /* skip opening '`' */
  if (nesting >= GUM_QUICK_MAX_TEMPLATE_DEPTH)
  {
    while (*p != '\0')
      p++;
    return p;
  }

  while (*p != '\0')
  {
    if (*p == '\\' && p[1] != '\0')
    {
      p += 2;
      continue;
    }
    if (*p == '`')
      return p + 1;
    if (*p == '$' && p[1] == '{')
    {
      gint depth = 1;
      gboolean allow_regex = TRUE;

      p += 2;
      while (*p != '\0' && depth > 0)
      {
        gchar c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
          p++;
        }
        else if (c == '/' && p[1] == '/')
        {
          p += 2;
          while (*p != '\0' && *p != '\n')
            p++;
        }
        else if (c == '/' && p[1] == '*')
        {
          p += 2;
          while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
            p++;
          if (*p != '\0')
            p += 2;
        }
        else if (c == '/' && allow_regex)
        {
          p = gum_quick_skip_regex_literal (p);
          allow_regex = FALSE;
        }
        else if (c == '\'' || c == '"')
        {
          gchar q = *p++;
          while (*p != '\0' && *p != q)
            p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
          if (*p == q)
            p++;
          allow_regex = FALSE;
        }
        else if (c == '`')
        {
          p = gum_quick_skip_template_literal (p, nesting + 1);
          allow_regex = FALSE;
        }
        else if (g_ascii_isalpha (c) || c == '_' || c == '$')
        {
          const gchar * wstart = p;
          p++;
          while (gum_quick_is_ident_char (*p))
            p++;
          allow_regex = gum_quick_word_allows_regex (wstart,
              (gsize) (p - wstart));
        }
        else if (g_ascii_isdigit (c))
        {
          p++;
          while (g_ascii_isalnum (*p) || *p == '.' || *p == '_')
            p++;
          allow_regex = FALSE;
        }
        else
        {
          if (c == '{')
            depth++;
          else if (c == '}')
            depth--;
          allow_regex = (c != ')' && c != ']');
          p++;
        }
      }
      continue;
    }
    p++;
  }
  return p;
}

gboolean
_gum_quick_source_is_module (const gchar * source,
                             const gchar * filename)
{
  const gchar * p = source;
  gboolean stmt_start = TRUE;
  gboolean allow_regex = TRUE;
  gboolean after_dot = FALSE;
  gboolean after_decl_kw = FALSE;
  gboolean in_arrow_expr = FALSE;
  gboolean arrow_seen_body = FALSE;
  gint arrow_paren_depth = 0;
  gint brace_depth = 0;
  gint paren_depth = 0;

  if (filename != NULL && g_str_has_suffix (filename, ".mjs"))
    return TRUE;

  /* Skip optional UTF-8 BOM. */
  if ((guint8) p[0] == 0xEF && (guint8) p[1] == 0xBB && (guint8) p[2] == 0xBF)
    p += 3;

  if (p[0] == '#' && p[1] == '!')
  {
    p += 2;
    while (*p != '\0' && *p != '\n' && *p != '\r')
      p++;
  }

  while (*p != '\0')
  {
    gchar ch = *p;

    if (ch == ' ' || ch == '\t' || ch == '\r')
    {
      p++;
      continue;
    }
    if (ch == '\n')
    {
      p++;
      if (brace_depth == 0)
      {
        stmt_start = TRUE;
        if (in_arrow_expr && arrow_seen_body && paren_depth <= arrow_paren_depth)
          in_arrow_expr = FALSE;
      }
      continue;
    }
    if (ch == ';')
    {
      p++;
      if (brace_depth == 0)
      {
        stmt_start = TRUE;
        in_arrow_expr = FALSE;
      }
      allow_regex = TRUE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      continue;
    }
    if (ch == '/' && p[1] == '/')
    {
      p += 2;
      while (*p != '\0' && *p != '\n')
        p++;
      continue;
    }
    if (ch == '/' && p[1] == '*')
    {
      p += 2;
      while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
        p++;
      if (*p != '\0')
        p += 2;
      continue;
    }
    if (ch == '/' && allow_regex)
    {
      p = gum_quick_skip_regex_literal (p);
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      if (in_arrow_expr)
        arrow_seen_body = TRUE;
      continue;
    }
    if (ch == '\'' || ch == '"')
    {
      gchar quote = ch;
      p++;
      while (*p != '\0' && *p != quote)
      {
        if (*p == '\\' && p[1] != '\0')
          p += 2;
        else
          p++;
      }
      if (*p == quote)
        p++;
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      if (in_arrow_expr)
        arrow_seen_body = TRUE;
      continue;
    }
    if (ch == '`')
    {
      p = gum_quick_skip_template_literal (p, 0);
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      if (in_arrow_expr)
        arrow_seen_body = TRUE;
      continue;
    }
    if (ch == '{')
    {
      brace_depth++;
      stmt_start = FALSE;
      allow_regex = TRUE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      p++;
      continue;
    }
    if (ch == '}')
    {
      if (brace_depth > 0)
        brace_depth--;
      stmt_start = (brace_depth == 0);
      allow_regex = TRUE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      p++;
      continue;
    }
    if (ch == '=' && p[1] == '>')
    {
      p += 2;
      if (brace_depth == 0)
      {
        const gchar * q = gum_quick_skip_ws_and_comments (p, TRUE);
        if (*q != '{')
        {
          in_arrow_expr = TRUE;
          arrow_seen_body = FALSE;
          arrow_paren_depth = paren_depth;
        }
      }
      stmt_start = FALSE;
      allow_regex = TRUE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      continue;
    }

    if (g_ascii_isalpha (ch) || ch == '_' || ch == '$')
    {
      const gchar * word_start = p;
      gsize wlen;

      p++;
      while (gum_quick_is_ident_char (*p))
        p++;
      wlen = (gsize) (p - word_start);

      if (!after_dot)
      {
        if (wlen == 6 && memcmp (word_start, "export", 6) == 0 &&
            brace_depth == 0 && stmt_start)
        {
          const gchar * q = gum_quick_skip_ws_and_comments (p, TRUE);
          if (*q != '(' && *q != ':' && *q != '=' && *q != '.')
            return TRUE;
        }
        else if (wlen == 6 && memcmp (word_start, "import", 6) == 0)
        {
          const gchar * q = gum_quick_skip_ws_and_comments (p, TRUE);
          if (*q == '.')
          {
            const gchar * m = gum_quick_skip_ws_and_comments (q + 1, TRUE);
            if (g_str_has_prefix (m, "meta") && !gum_quick_is_ident_char (m[4]))
              return TRUE;
          }
          else if (brace_depth == 0 && stmt_start &&
              *q != '(' && *q != ':' && *q != '=')
          {
            return TRUE;
          }
        }
        else if (wlen == 5 && memcmp (word_start, "await", 5) == 0 &&
            brace_depth == 0 && !after_decl_kw && !in_arrow_expr)
        {
          const gchar * q = gum_quick_skip_ws_and_comments (p, TRUE);
          gchar nc = *q;
          /* UnaryExpression after `await` cannot begin with these delimiters. */
          if (nc != '\0' && nc != ';' && nc != ',' && nc != ')' &&
              nc != ']' && nc != '}' && nc != ':' && nc != '=' && nc != '.')
          {
            return TRUE;
          }
        }
      }

      if (in_arrow_expr && !(wlen == 5 && memcmp (word_start, "await", 5) == 0))
        arrow_seen_body = TRUE;

      allow_regex = gum_quick_word_allows_regex (word_start, wlen);
      after_decl_kw = !after_dot && gum_quick_word_is_decl_kw (word_start, wlen);
      after_dot = FALSE;
      stmt_start = FALSE;
      continue;
    }

    if (g_ascii_isdigit (ch))
    {
      p++;
      while (g_ascii_isalnum (*p) || *p == '.' || *p == '_')
        p++;
      allow_regex = FALSE;
      after_dot = FALSE;
      after_decl_kw = FALSE;
      stmt_start = FALSE;
      if (in_arrow_expr)
        arrow_seen_body = TRUE;
      continue;
    }

    if (ch == '(')
    {
      paren_depth++;
    }
    else if (ch == ')')
    {
      if (paren_depth > 0)
        paren_depth--;
      if (in_arrow_expr && paren_depth < arrow_paren_depth)
        in_arrow_expr = FALSE;
      else if (in_arrow_expr)
        arrow_seen_body = TRUE;
    }
    else if (ch == ',' && brace_depth == 0 && in_arrow_expr &&
        paren_depth <= arrow_paren_depth)
    {
      in_arrow_expr = FALSE;
    }

    allow_regex = (ch != ')' && ch != ']');
    after_dot = (ch == '.');
    after_decl_kw = FALSE;
    stmt_start = FALSE;
    p++;
  }

  return FALSE;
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
                       void * opaque)
{
  (void) opaque;
  return JS_NewCModule (ctx, module_name, NULL);
}

GBytes *
gum_es_compile_bytecode (const gchar * name,
                         const gchar * source,
                         GError ** error)
{
  JSRuntime * rt;
  JSContext * ctx;
  gchar * filename;
  gboolean is_mod;
  int eval_flags;
  JSValue val;
  GBytes * bytes = NULL;

  rt = JS_NewRuntime ();
  ctx = JS_NewContext (rt);

  if (name[0] == '/' || name[0] == '<' ||
      g_str_has_suffix (name, ".js") || g_str_has_suffix (name, ".mjs"))
    filename = g_strdup (name);
  else
    filename = g_strconcat (name, ".js", NULL);

  is_mod = _gum_quick_source_is_module (source, filename);
  if (is_mod)
  {
    /* Single-file ESM compilation: record raw specifiers; load deps at runtime. */
    JS_SetModuleLoaderFunc (rt, gum_compile_stub_normalize,
        gum_compile_stub_load, NULL);
    eval_flags = JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT |
        JS_EVAL_FLAG_COMPILE_ONLY;
  }
  else
  {
    eval_flags = JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT |
        JS_EVAL_FLAG_COMPILE_ONLY;
  }

  val = JS_Eval (ctx, source, strlen (source), filename, eval_flags);
  g_free (filename);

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
  char * resolved;

  if (path == NULL || path[0] == '\0')
    return NULL;

  resolved = realpath (path, NULL);
  if (resolved != NULL)
  {
    gchar * copy = g_strdup (resolved);
    free (resolved);
    return copy;
  }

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
gum_resolve_disk_module_path (const gchar * candidate)
{
  static const gchar * const extensions[] = { ".js", ".mjs" };
  gchar * found;

  if (candidate == NULL || !g_path_is_absolute (candidate))
    return NULL;

  if (g_str_has_suffix (candidate, ".so"))
    return _gum_quick_host_resolve_native_path (candidate, FALSE);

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

  found = _gum_quick_host_resolve_native_path (candidate, FALSE);
  if (found != NULL)
    return found;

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

    {
      gchar * idx_base = g_strconcat (candidate, "/index", NULL);
      found = _gum_quick_host_resolve_native_path (idx_base, FALSE);
      g_free (idx_base);
      if (found != NULL)
        return found;
    }
  }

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
  dirs[n_dirs++] = GQJS_DATADIR "/gumqjs/js";
#endif

  for (guint i = 0; i < n_dirs; i++)
  {
    gchar * base_dir = g_canonicalize_filename (dirs[i], NULL);
    gchar * cand = g_build_filename (base_dir, subpath, NULL);
    gchar * resolved = gum_resolve_disk_module_path (cand);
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
                           void * opaque)
{
  GumESProgram * self = opaque;
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickVm * vm = (core != NULL) ? core->vm : NULL;
  gboolean is_relative;
  char * result;
  const char * base_dir_end;
  gboolean base_is_abs;
  guint base_dir_length;
  const char * cursor;

  is_relative = (strcmp (name, ".") == 0 ||
      strcmp (name, "..") == 0 ||
      g_str_has_prefix (name, "./") ||
      g_str_has_prefix (name, "../"));

  if (!is_relative)
  {
    GumESAsset * asset = g_hash_table_lookup (self->es_assets, name);
    if (asset != NULL)
      return js_strdup (ctx, asset->name);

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
    gchar * disk = NULL;

    /* Compiled .qjs modules carry a basename; resolve relative to script_path first. */
    if (vm != NULL)
    {
      gchar * script_path = _gum_quick_vm_dup_script_path (vm);
      if (script_path != NULL && g_path_is_absolute (script_path))
      {
        gchar * script_dir = g_path_get_dirname (script_path);
        gchar * cand = g_canonicalize_filename (name, script_dir);
        disk = gum_resolve_disk_module_path (cand);
        g_free (cand);
        g_free (script_dir);
      }
      g_free (script_path);
    }

    if (disk == NULL)
    {
      gchar * cwd_cand = g_canonicalize_filename (name, NULL);
      disk = gum_resolve_disk_module_path (cwd_cand);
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
