/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — script evaluation, bytecode loading & C -> JS calls
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm-priv.h"

#include "gumquickvalue.h"
#include "gumquickvariant.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct _GumQuickAsyncCallBox GumQuickAsyncCallBox;
typedef struct _GumQuickAsyncCallDispatch GumQuickAsyncCallDispatch;

struct _GumQuickAsyncCallBox
{
  GMainContext * reply_context;
  gboolean dispatch_reply_async;
  GumQuickAsyncCallReady callback;
  gpointer user_data;
  GDestroyNotify destroy;
};

struct _GumQuickAsyncCallDispatch
{
  GumQuickAsyncCallReady callback;
  GVariant * result;
  GError * error;
  gpointer user_data;
  GDestroyNotify destroy;
};

static void gum_quick_async_call_box_finalize (JSRuntime * rt, JSValue val);

static const JSClassDef gum_quick_async_call_box_def =
{
  .class_name = "GumQuickAsyncCallBox",
  .finalizer = gum_quick_async_call_box_finalize,
};

void
_gum_quick_eval_register_classes (JSRuntime * rt,
                                  GumQuickVm * self)
{
  JS_NewClassID (rt, &self->async_call_box_class);
  JS_NewClass (rt, self->async_call_box_class, &gum_quick_async_call_box_def);
}

/* ── Internal exception formatting & path traversal ──────────────────────── */

void
_gum_quick_set_error_from_exception (JSContext * ctx,
                                     JSValueConst exception,
                                     GError ** error)
{
  JSValue stack_val;
  const char * stack_str = NULL;
  const char * msg_str = NULL;

  if (error == NULL)
    return;

  stack_val = JS_GetPropertyStr (ctx, exception, "stack");
  if (!JS_IsException (stack_val) && JS_IsString (stack_val))
  {
    stack_str = JS_ToCString (ctx, stack_val);
    if (stack_str == NULL && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
  }
  else if (JS_IsException (stack_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }

  if (stack_str != NULL && stack_str[0] != '\0')
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, stack_str);
  }
  else
  {
    msg_str = JS_ToCString (ctx, exception);
    if (msg_str == NULL && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        msg_str != NULL ? msg_str : "JavaScript exception");
  }

  if (stack_str != NULL)
    JS_FreeCString (ctx, stack_str);
  if (msg_str != NULL)
    JS_FreeCString (ctx, msg_str);
  JS_FreeValue (ctx, stack_val);
}

static gboolean
gum_quick_resolve_path (JSContext * ctx,
                      const gchar * path,
                      JSValue * out_parent,
                      JSValue * out_value,
                      gboolean * out_had_parent,
                      GError ** error)
{
  gchar ** parts;
  guint count, i;
  JSValue cur;
  JSValue parent = JS_UNDEFINED;

  if (path == NULL || path[0] == '\0')
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "empty JS path");
    return FALSE;
  }

  parts = g_strsplit (path, ".", -1);
  count = g_strv_length (parts);
  cur = JS_GetGlobalObject (ctx);

  for (i = 0; i < count; i++)
  {
    JSValue next;

    if (parts[i][0] == '\0')
    {
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid JS path '%s'", path);
      return FALSE;
    }

    if (JS_IsNull (cur) || JS_IsUndefined (cur))
    {
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      g_set_error (error, GUM_ERROR, GUM_ERROR_NOT_FOUND,
          "JS path '%s' is undefined", path);
      return FALSE;
    }

    next = JS_GetPropertyStr (ctx, cur, parts[i]);
    if (JS_IsException (next))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, error);
      JS_FreeValue (ctx, exc);
      JS_FreeValue (ctx, parent);
      JS_FreeValue (ctx, cur);
      g_strfreev (parts);
      return FALSE;
    }

    JS_FreeValue (ctx, parent);
    parent = cur;
    cur = next;
  }

  g_strfreev (parts);

  if (out_had_parent != NULL)
    *out_had_parent = (count > 1);

  if (out_parent != NULL)
    *out_parent = parent;
  else
    JS_FreeValue (ctx, parent);

  *out_value = cur;
  return TRUE;
}

static gboolean
gum_quick_unpack_call_args (JSContext * ctx,
                            GVariant * args,
                            JSValue ** out_argv,
                            int * out_argc,
                            GError ** error)
{
  *out_argv = NULL;
  *out_argc = 0;

  if (args == NULL)
    return TRUE;

  if (g_variant_is_of_type (args, G_VARIANT_TYPE_TUPLE))
  {
    gsize n = g_variant_n_children (args);
    JSValue * argv = (n > 0) ? g_new (JSValue, n) : NULL;
    for (gsize i = 0; i < n; i++)
    {
      GVariant * child = g_variant_get_child_value (args, i);
      argv[i] = gum_quick_variant_to_js (ctx, child);
      g_variant_unref (child);
      if (JS_IsException (argv[i]))
      {
        JSValue exc = JS_GetException (ctx);
        _gum_quick_set_error_from_exception (ctx, exc, error);
        JS_FreeValue (ctx, exc);
        for (gsize j = 0; j < i; j++)
          JS_FreeValue (ctx, argv[j]);
        g_free (argv);
        return FALSE;
      }
    }
    *out_argv = argv;
    *out_argc = (int) n;
    return TRUE;
  }

  JSValue * argv = g_new (JSValue, 1);
  argv[0] = gum_quick_variant_to_js (ctx, args);
  if (JS_IsException (argv[0]))
  {
    JSValue exc = JS_GetException (ctx);
    _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    g_free (argv);
    return FALSE;
  }
  *out_argv = argv;
  *out_argc = 1;
  return TRUE;
}

static void
gum_quick_free_call_args (JSContext * ctx,
                        JSValue * argv,
                        int argc)
{
  for (int i = 0; i < argc; i++)
    JS_FreeValue (ctx, argv[i]);
  g_free (argv);
}


/* ── Eval / Exec / Dofile / Compile / LoadBytes ──────────────────────────── */

typedef struct
{
  const gchar * source;
  const gchar * filename;
  gboolean want_result;
  gboolean ok;
  GVariant * result;
  GError * error;
} GumEvalOp;

static gboolean
gum_quick_check_module_eval_result (GumQuickCore * core,
                                  JSContext * ctx,
                                  JSValue val,
                                  GError ** error)
{
  JSRuntime * rt;
  JSContext * pctx;

  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    if (!clean_exit)
      _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    return clean_exit;
  }

  /* QuickJS-NG TLA modules may return a pending promise with a pending uncatchable exception. */
  if (JS_HasException (ctx))
  {
    JSValue exc = JS_GetException (ctx);
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    if (!clean_exit)
      _gum_quick_set_error_from_exception (ctx, exc, error);
    JS_FreeValue (ctx, exc);
    JS_FreeValue (ctx, val);
    return clean_exit;
  }

  /* Drain microtasks (bounded) so TLA rejections settle without starving the loop. */
  rt = JS_GetRuntime (ctx);
  {
    int job_rc = 0;
    guint jobs_run = 0;
    while (jobs_run < GUM_QUICK_MAX_JOBS_PER_TURN &&
        (job_rc = JS_ExecutePendingJob (rt, &pctx)) > 0)
    {
      jobs_run++;
    }
    if (job_rc < 0)
    {
      JSContext * err_ctx = (pctx != NULL) ? pctx : ctx;
      JSValue exc = JS_GetException (err_ctx);
      gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
      if (!clean_exit)
        _gum_quick_set_error_from_exception (err_ctx, exc, error);
      JS_FreeValue (err_ctx, exc);
      JS_FreeValue (ctx, val);
      return clean_exit;
    }
  }

  if (JS_PromiseState (ctx, val) == JS_PROMISE_REJECTED)
  {
    gboolean clean_exit = _gum_quick_vm_is_exit_requested (core->vm);
    JSValue reason = JS_PromiseResult (ctx, val);
    if (!clean_exit)
      _gum_quick_set_error_from_exception (ctx, reason, error);
    JS_FreeValue (ctx, reason);

    _gum_quick_core_clear_unhandled_rejection (core, val);

    JS_FreeValue (ctx, val);
    return clean_exit;
  }

  JS_FreeValue (ctx, val);
  return TRUE;
}

static gboolean
gum_quick_word_allows_regex (const gchar * start,
                           gsize len)
{
  static const gchar * const k_words[] = {
    "return", "throw", "case", "typeof", "void", "delete",
    "in", "instanceof", "new", "of", "await", "yield", "else", "do",
  };
  for (guint i = 0; i < G_N_ELEMENTS (k_words); i++)
  {
    if (strlen (k_words[i]) == len && strncmp (start, k_words[i], len) == 0)
      return TRUE;
  }
  return FALSE;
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
gum_quick_skip_template_literal (const gchar * p)
{
  p++; /* skip opening '`' */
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
      p += 2;
      while (*p != '\0' && depth > 0)
      {
        if (*p == '/' && p[1] == '/')
        {
          p += 2;
          while (*p != '\0' && *p != '\n')
            p++;
        }
        else if (*p == '/' && p[1] == '*')
        {
          p += 2;
          while (*p != '\0' && !(p[0] == '*' && p[1] == '/'))
            p++;
          if (*p != '\0')
            p += 2;
        }
        else if (*p == '\'' || *p == '"')
        {
          gchar q = *p++;
          while (*p != '\0' && *p != q)
            p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
          if (*p == q)
            p++;
        }
        else if (*p == '`')
        {
          p = gum_quick_skip_template_literal (p);
        }
        else
        {
          if (*p == '{')
            depth++;
          else if (*p == '}')
            depth--;
          p++;
        }
      }
      continue;
    }
    p++;
  }
  return p;
}

static gboolean
gum_quick_source_is_module (const gchar * source,
                          const gchar * filename)
{
  const gchar * p = source;
  gboolean stmt_start = TRUE;
  gboolean allow_regex = TRUE;
  gboolean after_dot = FALSE;
  gint brace_depth = 0;

  if (filename != NULL && g_str_has_suffix (filename, ".mjs"))
    return TRUE;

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
        stmt_start = TRUE;
      continue;
    }
    if (ch == ';')
    {
      p++;
      if (brace_depth == 0)
        stmt_start = TRUE;
      allow_regex = TRUE;
      after_dot = FALSE;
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
      continue;
    }
    if (ch == '`')
    {
      p = gum_quick_skip_template_literal (p);
      stmt_start = FALSE;
      allow_regex = FALSE;
      after_dot = FALSE;
      continue;
    }
    if (ch == '{')
    {
      brace_depth++;
      stmt_start = FALSE;
      allow_regex = TRUE;
      after_dot = FALSE;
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
      p++;
      continue;
    }

    if (brace_depth == 0 && stmt_start)
    {
      if (g_str_has_prefix (p, "export"))
      {
        const gchar * q = p + 6;
        while (*q == ' ' || *q == '\t')
          q++;
        if (*q != '(' && *q != ':' && !g_ascii_isalnum (p[6]) &&
            p[6] != '_' && p[6] != '$')
          return TRUE;
      }
      else if (g_str_has_prefix (p, "import"))
      {
        const gchar * q = p + 6;
        if (!g_ascii_isalnum (*q) && *q != '_' && *q != '$')
        {
          while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
            q++;
          if (*q == '.' && g_str_has_prefix (q + 1, "meta"))
            return TRUE;
          if (*q != '(' && *q != ':')
            return TRUE;
        }
      }
    }

    if (!after_dot && g_str_has_prefix (p, "import"))
    {
      const gchar * q = p + 6;
      if (!g_ascii_isalnum (*q) && *q != '_' && *q != '$')
      {
        while (*q == ' ' || *q == '\t')
          q++;
        if (*q == '.' && g_str_has_prefix (q + 1, "meta") &&
            !g_ascii_isalnum (q[5]) && q[5] != '_' && q[5] != '$')
          return TRUE;
      }
    }

    if (g_ascii_isalpha (ch) || ch == '_' || ch == '$')
    {
      const gchar * word_start = p;
      p++;
      while (g_ascii_isalnum (*p) || *p == '_' || *p == '$')
        p++;
      allow_regex = gum_quick_word_allows_regex (word_start,
          (gsize) (p - word_start));
      after_dot = FALSE;
    }
    else if (g_ascii_isdigit (ch))
    {
      p++;
      while (g_ascii_isalnum (*p) || *p == '.' || *p == '_')
        p++;
      allow_regex = FALSE;
      after_dot = FALSE;
    }
    else
    {
      allow_regex = (ch != ')' && ch != ']');
      after_dot = (ch == '.');
      p++;
    }
    stmt_start = FALSE;
  }

  return FALSE;
}

static void
gum_quick_vm_do_eval (GumQuickVm * self,
                    gpointer data)
{
  GumEvalOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  const gchar * fname = (op->filename != NULL) ? op->filename : "<eval>";
  const gchar * src;
  gsize len;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  src = op->source;
  len = strlen (src);

  if (!op->want_result && gum_quick_source_is_module (src, op->filename))
  {
    JSValue compiled = JS_Eval (ctx, src, len, fname,
        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException (compiled))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      JSModuleDef * mod = JS_VALUE_GET_PTR (compiled);
      _gum_quick_populate_import_meta (ctx, mod, fname);

      JSValue res = JS_EvalFunction (ctx, compiled);
      op->ok = gum_quick_check_module_eval_result (core, ctx, res, &op->error);
    }
  }
  else
  {
    JSValue res = JS_Eval (ctx, src, len, fname,
        JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT);
    if (JS_IsException (res))
    {
      JSValue exc = JS_GetException (ctx);
      if (_gum_quick_vm_is_exit_requested (self))
      {
        op->ok = TRUE;
      }
      else
      {
        _gum_quick_set_error_from_exception (ctx, exc, &op->error);
        op->ok = FALSE;
      }
      JS_FreeValue (ctx, exc);
    }
    else
    {
      op->ok = TRUE;
      if (op->want_result)
      {
        op->result = gum_quick_js_to_variant (ctx, res, &op->error);
        if (op->error != NULL)
          op->ok = FALSE;
      }
      JS_FreeValue (ctx, res);
    }
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_exec (GumQuickVm * self,
                 const gchar * source,
                 const gchar * filename,
                 GError ** error)
{
  GumEvalOp op = { .source = source, .filename = filename, .want_result = FALSE };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, FALSE);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !_gum_quick_vm_run_sync (self, gum_quick_vm_do_eval, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

GVariant *
gum_quick_vm_eval (GumQuickVm * self,
                 const gchar * source,
                 const gchar * filename,
                 GError ** error)
{
  GumEvalOp op = { .source = source, .filename = filename, .want_result = TRUE };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, NULL);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !_gum_quick_vm_run_sync (self, gum_quick_vm_do_eval, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  if (!op.ok)
  {
    g_clear_pointer (&op.result, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.result;
}

GBytes *
gum_quick_vm_compile (GumQuickVm * self,
                    const gchar * source,
                    const gchar * filename,
                    GError ** error)
{
  const gchar * fname = (filename != NULL) ? filename : "<compile>";

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && source != NULL, NULL);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  /* Compiles directly on an isolated temporary JSRuntime: safe on any thread, no re-entrancy. */
  return gum_es_compile_bytecode (fname, source, error);
}

typedef struct
{
  GBytes * bytecode;
  gboolean ok;
  GError * error;
} GumLoadBytesOp;

static void
gum_quick_vm_do_load_bytes (GumQuickVm * self,
                          gpointer data)
{
  GumLoadBytesOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  gsize size = 0;
  gconstpointer raw = g_bytes_get_data (op->bytecode, &size);
  JSValue val;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  val = JS_ReadObject (ctx, raw, size, JS_READ_OBJ_BYTECODE);
  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    _gum_quick_set_error_from_exception (ctx, exc, &op->error);
    JS_FreeValue (ctx, exc);
    op->ok = FALSE;
  }
  else
  {
    gboolean is_mod = (JS_VALUE_GET_TAG (val) == JS_TAG_MODULE);
    if (is_mod && JS_ResolveModule (ctx, val) < 0)
    {
      /* JS_ResolveModule() already frees @val on failure via js_free_modules(). */
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      JSValue res = JS_EvalFunction (ctx, val);
      if (is_mod)
      {
        op->ok = gum_quick_check_module_eval_result (core, ctx, res, &op->error);
      }
      else if (JS_IsException (res))
      {
        JSValue exc = JS_GetException (ctx);
        if (_gum_quick_vm_is_exit_requested (self))
        {
          op->ok = TRUE;
        }
        else
        {
          _gum_quick_set_error_from_exception (ctx, exc, &op->error);
          op->ok = FALSE;
        }
        JS_FreeValue (ctx, exc);
      }
      else
      {
        JS_FreeValue (ctx, res);
        op->ok = TRUE;
      }
    }
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_load_bytes (GumQuickVm * self,
                       GBytes * bytecode,
                       GError ** error)
{
  GumLoadBytesOp op = { .bytecode = bytecode };

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && bytecode != NULL, FALSE);
  if (g_atomic_int_get (&self->closing) || g_atomic_int_get (&self->closed) ||
      !_gum_quick_vm_run_sync (self, gum_quick_vm_do_load_bytes, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

gboolean
gum_quick_vm_dofile (GumQuickVm * self,
                   const gchar * path,
                   GError ** error)
{
  gchar * contents = NULL;
  gsize len = 0;
  char * resolved;
  gchar * abs_path;
  gboolean ok;

  g_return_val_if_fail (GUM_IS_QUICK_VM (self) && path != NULL, FALSE);

  if (!g_file_get_contents (path, &contents, &len, error))
    return FALSE;

  resolved = realpath (path, NULL);
  abs_path = (resolved != NULL)
      ? g_strdup (resolved)
      : g_canonicalize_filename (path, NULL);
  free (resolved);
  gum_quick_vm_set_script_path (self, abs_path);

  if (g_str_has_suffix (path, ".qjs") || g_str_has_suffix (path, ".qjsc"))
  {
    GBytes * b = g_bytes_new_take (contents, len);
    ok = gum_quick_vm_load_bytes (self, b, error);
    g_bytes_unref (b);
  }
  else
  {
    ok = gum_quick_vm_exec (self, contents, abs_path, error);
    g_free (contents);
  }

  g_free (abs_path);
  return ok;
}


/* ── C -> JS Sync/Async Calls & Globals ──────────────────────────────────── */

typedef struct
{
  const gchar * func_path;
  GumQuickCallback * cb_handle;
  GVariant * args;
  gboolean ok;
  GVariant * result;
  GError * error;
} GumCallOp;

static void
gum_quick_vm_do_call (GumQuickVm * self,
                    gpointer data)
{
  GumCallOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue fn = JS_UNDEFINED;
  JSValue this_val = JS_UNDEFINED;
  JSValue * argv = NULL;
  int argc = 0;
  JSValue res;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (op->cb_handle != NULL)
  {
    g_mutex_lock (&self->state_mutex);
    if (g_hash_table_contains (self->callbacks, op->cb_handle))
      fn = JS_DupValue (ctx, op->cb_handle->func);
    g_mutex_unlock (&self->state_mutex);

    if (JS_IsUndefined (fn))
    {
      g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
          "JS callback is no longer valid");
      _gum_quick_scope_leave (&scope);
      return;
    }
  }
  else
  {
    JSValue parent = JS_UNDEFINED;
    gboolean had_parent = FALSE;

    if (!gum_quick_resolve_path (ctx, op->func_path, &parent, &fn, &had_parent,
        &op->error))
    {
      _gum_quick_scope_leave (&scope);
      return;
    }

    if (!JS_IsFunction (ctx, fn))
    {
      g_set_error (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "'%s' is not a function", op->func_path);
      JS_FreeValue (ctx, fn);
      JS_FreeValue (ctx, parent);
      _gum_quick_scope_leave (&scope);
      return;
    }

    if (had_parent)
      this_val = parent;
    else
      JS_FreeValue (ctx, parent);
  }

  if (!gum_quick_unpack_call_args (ctx, op->args, &argv, &argc, &op->error))
  {
    JS_FreeValue (ctx, fn);
    JS_FreeValue (ctx, this_val);
    _gum_quick_scope_leave (&scope);
    return;
  }
  res = JS_Call (ctx, fn, this_val, argc, argv);
  gum_quick_free_call_args (ctx, argv, argc);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, this_val);

  if (JS_IsException (res))
  {
    JSValue exc = JS_GetException (ctx);
    if (_gum_quick_vm_is_exit_requested (self))
    {
      op->ok = TRUE;
    }
    else
    {
      _gum_quick_set_error_from_exception (ctx, exc, &op->error);
      op->ok = FALSE;
    }
    JS_FreeValue (ctx, exc);
  }
  else
  {
    op->result = gum_quick_js_to_variant (ctx, res, &op->error);
    op->ok = (op->error == NULL);
    JS_FreeValue (ctx, res);
  }

  _gum_quick_scope_leave (&scope);
}

GVariant *
_gum_quick_vm_call_internal (GumQuickVm * self,
                             const gchar * func_path,
                             GumQuickCallback * cb_handle,
                             GVariant * args,
                             GError ** error)
{
  GumCallOp op = { .func_path = func_path, .cb_handle = cb_handle };

  if (args != NULL)
    g_variant_ref_sink (args);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        (cb_handle != NULL) ? "JS callback VM has been closed" : "VM is closed");
    return NULL;
  }

  op.args = args;
  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_call, &op))
  {
    g_clear_pointer (&args, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED,
        (cb_handle != NULL) ? "JS callback VM has been closed" : "VM is closed");
    return NULL;
  }
  g_clear_pointer (&args, g_variant_unref);

  if (!op.ok)
  {
    g_clear_pointer (&op.result, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.result;
}

GVariant *
gum_quick_vm_call (GumQuickVm * self,
                   const gchar * func_path,
                   GVariant * args,
                   GError ** error)
{
  return _gum_quick_vm_call_internal (self, func_path, NULL, args, error);
}

GVariant *
gum_quick_vm_call_va (GumQuickVm * self,
                    const gchar * func_path,
                    GError ** error,
                    const gchar * format,
                    ...)
{
  GVariant * args = NULL;

  if (format != NULL && format[0] != '\0')
  {
    va_list ap;
    va_start (ap, format);
    args = g_variant_new_va (format, NULL, &ap);
    va_end (ap);
  }

  return gum_quick_vm_call (self, func_path, args, error);
}

static void
gum_quick_async_call_dispatch_free (GumQuickAsyncCallDispatch * d)
{
  if (d->destroy != NULL)
    d->destroy (d->user_data);
  g_clear_pointer (&d->result, g_variant_unref);
  g_clear_error (&d->error);
  g_slice_free (GumQuickAsyncCallDispatch, d);
}

static gboolean
gum_quick_async_call_dispatch_run (GumQuickAsyncCallDispatch * d)
{
  if (d->callback != NULL)
    d->callback (d->result, d->error, d->user_data);
  return FALSE;
}

static void
gum_quick_deliver_async_fields (GMainContext * reply_ctx,
                                gboolean force_async,
                                GumQuickAsyncCallReady cb,
                                gpointer ud,
                                GDestroyNotify destroy,
                                GVariant * result,
                                GError * error)
{
  if (!force_async || reply_ctx == NULL)
  {
    if (cb != NULL)
      cb (result, error, ud);
    if (destroy != NULL)
      destroy (ud);
    g_clear_pointer (&result, g_variant_unref);
    g_clear_error (&error);
    g_clear_pointer (&reply_ctx, g_main_context_unref);
    return;
  }

  GumQuickAsyncCallDispatch * d = g_slice_new (GumQuickAsyncCallDispatch);
  d->callback = cb;
  d->result = result;
  d->error = error;
  d->user_data = ud;
  d->destroy = destroy;

  GSource * src = g_idle_source_new ();
  g_source_set_callback (src, (GSourceFunc) gum_quick_async_call_dispatch_run,
      d, (GDestroyNotify) gum_quick_async_call_dispatch_free);
  g_source_attach (src, reply_ctx);
  g_source_unref (src);
  g_main_context_wakeup (reply_ctx);
  g_clear_pointer (&reply_ctx, g_main_context_unref);
}

static void
gum_quick_deliver_async_call (GumQuickAsyncCallBox * box,
                              gboolean force_async,
                              GVariant * result,
                              GError * error)
{
  GumQuickAsyncCallReady cb = box->callback;
  gpointer ud = box->user_data;
  GDestroyNotify destroy = box->destroy;
  GMainContext * reply_ctx = g_steal_pointer (&box->reply_context);
  gboolean dispatch_async = force_async || box->dispatch_reply_async;

  box->callback = NULL;
  box->user_data = NULL;
  box->destroy = NULL;

  gum_quick_deliver_async_fields (reply_ctx, dispatch_async, cb, ud, destroy,
      result, error);
}

static void
gum_quick_async_call_box_finalize (JSRuntime * rt,
                                 JSValue val)
{
  GumQuickAsyncCallBox * box = JS_GetOpaque (val, JS_GetClassID (val));
  (void) rt;
  if (box == NULL)
    return;

  /* Always notify callback + destroy asynchronously outside GC/JS_FreeRuntime. */
  if (box->callback != NULL || box->destroy != NULL)
  {
    GError * err = (box->callback != NULL)
        ? g_error_new_literal (GUM_ERROR, GUM_ERROR_FAILED,
            "Promise abandoned or VM closed")
        : NULL;
    gum_quick_deliver_async_call (box, TRUE, NULL, err);
  }
  g_clear_pointer (&box->reply_context, g_main_context_unref);
  g_free (box);
}

static JSValue
gum_quick_async_call_on_settled (JSContext * ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst * argv,
                               int magic,
                               JSValue * func_data)
{
  GumQuickAsyncCallBox * box =
      JS_GetOpaque (func_data[0], JS_GetClassID (func_data[0]));
  (void) this_val;

  if (box == NULL || (box->callback == NULL && box->destroy == NULL))
    return JS_UNDEFINED;

  /* Defer delivery onto reply_context so host callbacks never re-enter QuickJS scope. */
  if (magic == 0)
  {
    GError * err = NULL;
    GVariant * res = (argc > 0)
        ? gum_quick_js_to_variant (ctx, argv[0], &err) : NULL;
    gum_quick_deliver_async_call (box, TRUE, res, err);
  }
  else
  {
    GError * err = NULL;
    if (argc > 0)
      _gum_quick_set_error_from_exception (ctx, argv[0], &err);
    else
      g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED,
          "Promise rejected");
    gum_quick_deliver_async_call (box, TRUE, NULL, err);
  }

  return JS_UNDEFINED;
}

typedef struct
{
  gchar * func_path;
  GumQuickCallback * cb_handle;
  GVariant * args;
  GMainContext * reply_context;
  gboolean dispatch_reply_async;
  GumQuickAsyncCallReady callback;
  gpointer user_data;
  GDestroyNotify destroy;
} GumAsyncCallJob;

static void
gum_quick_async_call_job_free (GumAsyncCallJob * job)
{
  g_free (job->func_path);
  g_clear_pointer (&job->cb_handle, gum_quick_callback_unref);
  g_clear_pointer (&job->args, g_variant_unref);
  if (job->callback != NULL || job->destroy != NULL)
  {
    GError * err = (job->callback != NULL)
        ? g_error_new_literal (GUM_ERROR, GUM_ERROR_FAILED, "VM is closed")
        : NULL;
    gum_quick_deliver_async_fields (g_steal_pointer (&job->reply_context),
        job->dispatch_reply_async, job->callback, job->user_data, job->destroy,
        NULL, err);
  }
  g_clear_pointer (&job->reply_context, g_main_context_unref);
  g_free (job);
}

static void
gum_quick_vm_do_call_async_job (GumQuickVm * self,
                              gpointer data)
{
  GumAsyncCallJob * job = data;
  GumQuickAsyncCallBox * box;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;
  JSValue fn = JS_UNDEFINED;
  JSValue this_val = JS_UNDEFINED;
  JSValue * argv = NULL;
  int argc = 0;
  JSValue res;
  GError * err = NULL;

  box = g_new0 (GumQuickAsyncCallBox, 1);
  box->reply_context = g_steal_pointer (&job->reply_context);
  box->dispatch_reply_async = job->dispatch_reply_async;
  box->callback = job->callback;
  box->user_data = job->user_data;
  box->destroy = job->destroy;
  job->callback = NULL;
  job->user_data = NULL;
  job->destroy = NULL;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    gum_quick_deliver_async_call (box, FALSE, NULL, err);
    g_free (box);
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (job->cb_handle != NULL)
  {
    g_mutex_lock (&self->state_mutex);
    if (g_hash_table_contains (self->callbacks, job->cb_handle))
      fn = JS_DupValue (ctx, job->cb_handle->func);
    g_mutex_unlock (&self->state_mutex);

    if (JS_IsUndefined (fn))
    {
      g_set_error_literal (&err, GUM_ERROR, GUM_ERROR_FAILED,
          "JS callback is no longer valid");
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, FALSE, NULL, err);
      g_free (box);
      return;
    }
  }
  else
  {
    JSValue parent = JS_UNDEFINED;
    gboolean had_parent = FALSE;

    if (!gum_quick_resolve_path (ctx, job->func_path, &parent, &fn, &had_parent,
        &err))
    {
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, FALSE, NULL, err);
      g_free (box);
      return;
    }

    if (!JS_IsFunction (ctx, fn))
    {
      g_set_error (&err, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "'%s' is not a function", job->func_path);
      JS_FreeValue (ctx, fn);
      JS_FreeValue (ctx, parent);
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, FALSE, NULL, err);
      g_free (box);
      return;
    }

    if (had_parent)
      this_val = parent;
    else
      JS_FreeValue (ctx, parent);
  }

  if (!gum_quick_unpack_call_args (ctx, job->args, &argv, &argc, &err))
  {
    JS_FreeValue (ctx, fn);
    JS_FreeValue (ctx, this_val);
    _gum_quick_scope_leave (&scope);
    gum_quick_deliver_async_call (box, FALSE, NULL, err);
    g_free (box);
    return;
  }

  res = JS_Call (ctx, fn, this_val, argc, argv);
  gum_quick_free_call_args (ctx, argv, argc);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, this_val);

  if (JS_IsException (res))
  {
    JSValue exc = JS_GetException (ctx);
    if (!_gum_quick_vm_is_exit_requested (self))
      _gum_quick_set_error_from_exception (ctx, exc, &err);
    JS_FreeValue (ctx, exc);
    _gum_quick_scope_leave (&scope);
    gum_quick_deliver_async_call (box, FALSE, NULL, err);
    g_free (box);
    return;
  }

  if (JS_IsObject (res))
  {
    JSValue then_fn = JS_GetPropertyStr (ctx, res, "then");
    if (JS_IsException (then_fn))
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, &err);
      JS_FreeValue (ctx, exc);
      JS_FreeValue (ctx, res);
      _gum_quick_scope_leave (&scope);
      gum_quick_deliver_async_call (box, FALSE, NULL, err);
      g_free (box);
      return;
    }
    if (JS_IsFunction (ctx, then_fn))
    {
      JSValue box_obj = JS_NewObjectClass (ctx, self->async_call_box_class);
      if (JS_IsException (box_obj))
      {
        JSValue exc = JS_GetException (ctx);
        _gum_quick_set_error_from_exception (ctx, exc, &err);
        JS_FreeValue (ctx, exc);
        JS_FreeValue (ctx, then_fn);
        JS_FreeValue (ctx, res);
        _gum_quick_scope_leave (&scope);
        gum_quick_deliver_async_call (box, FALSE, NULL, err);
        g_free (box);
        return;
      }
      JS_SetOpaque (box_obj, box);

      JSValue handlers[2];
      handlers[0] = JS_NewCFunctionData (ctx, gum_quick_async_call_on_settled,
          1, 0, 1, &box_obj);
      handlers[1] = JS_NewCFunctionData (ctx, gum_quick_async_call_on_settled,
          1, 1, 1, &box_obj);

      gboolean deliver_err = FALSE;
      GMainContext * err_reply_ctx = NULL;
      gboolean err_dispatch_async = FALSE;
      GumQuickAsyncCallReady err_cb = NULL;
      gpointer err_ud = NULL;
      GDestroyNotify err_destroy = NULL;

      if (JS_IsException (handlers[0]) || JS_IsException (handlers[1]))
      {
        JSValue exc = JS_GetException (ctx);
        _gum_quick_set_error_from_exception (ctx, exc, &err);
        JS_FreeValue (ctx, exc);
        deliver_err = TRUE;
      }
      else
      {
        JSValue chained = JS_Call (ctx, then_fn, res, 2, handlers);
        if (JS_IsException (chained))
        {
          JSValue exc = JS_GetException (ctx);
          _gum_quick_set_error_from_exception (ctx, exc, &err);
          JS_FreeValue (ctx, exc);
          deliver_err = TRUE;
        }
        else
        {
          JS_FreeValue (ctx, chained);
        }
      }

      if (deliver_err)
      {
        if (box->callback != NULL || box->destroy != NULL)
        {
          err_reply_ctx = g_steal_pointer (&box->reply_context);
          err_dispatch_async = box->dispatch_reply_async;
          err_cb = box->callback;
          err_ud = box->user_data;
          err_destroy = box->destroy;
          box->callback = NULL;
          box->user_data = NULL;
          box->destroy = NULL;
        }
        else
        {
          g_clear_error (&err);
          deliver_err = FALSE;
        }
      }

      JS_FreeValue (ctx, handlers[0]);
      JS_FreeValue (ctx, handlers[1]);
      JS_FreeValue (ctx, box_obj);
      JS_FreeValue (ctx, then_fn);
      JS_FreeValue (ctx, res);
      _gum_quick_scope_leave (&scope);

      if (deliver_err)
      {
        gum_quick_deliver_async_fields (err_reply_ctx, err_dispatch_async,
            err_cb, err_ud, err_destroy, NULL, err);
      }
      return;
    }
    JS_FreeValue (ctx, then_fn);
  }

  GVariant * out = gum_quick_js_to_variant (ctx, res, &err);
  JS_FreeValue (ctx, res);
  _gum_quick_scope_leave (&scope);

  gum_quick_deliver_async_call (box, FALSE, out, err);
  g_free (box);
}

void
_gum_quick_vm_call_async_internal (GumQuickVm * self,
                                const gchar * func_path,
                                GumQuickCallback * cb_handle,
                                GVariant * args,
                                GumQuickAsyncCallReady callback,
                                gpointer user_data,
                                GDestroyNotify destroy)
{
  gboolean on_js_thread;

  if (args != NULL)
    g_variant_ref_sink (args);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed) || self->js_context == NULL)
  {
    GError * err = g_error_new_literal (GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    g_clear_pointer (&args, g_variant_unref);
    if (callback != NULL)
      callback (NULL, err, user_data);
    g_error_free (err);
    if (destroy != NULL)
      destroy (user_data);
    return;
  }

  on_js_thread = _gum_quick_vm_is_on_js_thread (self);

  GumAsyncCallJob * job = g_new0 (GumAsyncCallJob, 1);
  job->func_path = g_strdup (func_path);
  job->cb_handle = (cb_handle != NULL) ? gum_quick_callback_ref (cb_handle) : NULL;
  job->args = args;
  job->reply_context = on_js_thread
      ? g_main_context_ref (self->js_context)
      : g_main_context_ref_thread_default ();
  job->dispatch_reply_async = !on_js_thread;
  job->callback = callback;
  job->user_data = user_data;
  job->destroy = destroy;

  if (on_js_thread)
  {
    _gum_quick_vm_run_on_js_context (self, gum_quick_vm_do_call_async_job, job);
    gum_quick_async_call_job_free (job);
  }
  else
  {
    _gum_quick_vm_post_job (self, gum_quick_vm_do_call_async_job, job,
        (GDestroyNotify) gum_quick_async_call_job_free);
  }
}

void
gum_quick_vm_call_async (GumQuickVm * self,
                       const gchar * func_path,
                       GVariant * args,
                       GumQuickAsyncCallReady callback,
                       gpointer user_data,
                       GDestroyNotify destroy)
{
  _gum_quick_vm_call_async_internal (self, func_path, NULL, args, callback,
      user_data, destroy);
}

typedef struct
{
  const gchar * path;
  GVariant * value;
  gboolean is_set;
  gboolean ok;
  GVariant * out;
  GError * error;
} GumGlobalOp;

static void
gum_quick_vm_do_global (GumQuickVm * self,
                      gpointer data)
{
  GumGlobalOp * op = data;
  GumQuickCore * core;
  GumQuickScope scope;
  JSContext * ctx;

  if (!_gum_quick_vm_is_live (self))
  {
    g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_FAILED,
        "VM is closed");
    op->ok = FALSE;
    return;
  }

  core = &self->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  if (op->is_set)
  {
    gchar ** parts;
    guint count;
    JSValue cur;

    if (op->path == NULL || op->path[0] == '\0')
    {
      g_set_error_literal (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid empty global path");
      _gum_quick_scope_leave (&scope);
      return;
    }

    parts = g_strsplit (op->path, ".", -1);
    count = g_strv_length (parts);
    for (guint i = 0; i < count; i++)
    {
      if (parts[i][0] == '\0')
      {
        g_set_error (&op->error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
            "invalid global path '%s'", op->path);
        g_strfreev (parts);
        _gum_quick_scope_leave (&scope);
        return;
      }
    }

    cur = JS_GetGlobalObject (ctx);
    for (guint i = 0; i + 1 < count; i++)
    {
      JSValue next = JS_GetPropertyStr (ctx, cur, parts[i]);
      if (JS_IsException (next))
      {
        JSValue exc = JS_GetException (ctx);
        _gum_quick_set_error_from_exception (ctx, exc, &op->error);
        JS_FreeValue (ctx, exc);
        JS_FreeValue (ctx, cur);
        g_strfreev (parts);
        _gum_quick_scope_leave (&scope);
        return;
      }
      if (JS_IsUndefined (next) || JS_IsNull (next))
      {
        JS_FreeValue (ctx, next);
        next = JS_NewObject (ctx);
        if (JS_IsException (next) ||
            JS_DefinePropertyValueStr (ctx, cur, parts[i],
                JS_DupValue (ctx, next), JS_PROP_C_W_E) < 0)
        {
          JSValue exc = JS_GetException (ctx);
          _gum_quick_set_error_from_exception (ctx, exc, &op->error);
          JS_FreeValue (ctx, exc);
          JS_FreeValue (ctx, next);
          JS_FreeValue (ctx, cur);
          g_strfreev (parts);
          _gum_quick_scope_leave (&scope);
          return;
        }
      }
      JS_FreeValue (ctx, cur);
      cur = next;
    }

    JSValue jv = gum_quick_variant_to_js (ctx, op->value);
    if (JS_IsException (jv) ||
        JS_SetPropertyStr (ctx, cur, parts[count - 1], jv) < 0)
    {
      JSValue exc = JS_GetException (ctx);
      _gum_quick_set_error_from_exception (ctx, exc, &op->error);
      JS_FreeValue (ctx, exc);
      op->ok = FALSE;
    }
    else
    {
      op->ok = TRUE;
    }

    JS_FreeValue (ctx, cur);
    g_strfreev (parts);
  }
  else
  {
    JSValue val = JS_UNDEFINED;
    if (gum_quick_resolve_path (ctx, op->path, NULL, &val, NULL, &op->error))
    {
      op->out = gum_quick_js_to_variant (ctx, val, &op->error);
      op->ok = (op->error == NULL);
      JS_FreeValue (ctx, val);
    }
  }

  _gum_quick_scope_leave (&scope);
}

gboolean
gum_quick_vm_set_global (GumQuickVm * self,
                       const gchar * path,
                       GVariant * value,
                       GError ** error)
{
  GumGlobalOp op = { .path = path, .is_set = TRUE };

  if (value != NULL)
    g_variant_ref_sink (value);

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed))
  {
    g_clear_pointer (&value, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }

  op.value = value;
  if (!_gum_quick_vm_run_sync (self, gum_quick_vm_do_global, &op))
  {
    g_clear_pointer (&value, g_variant_unref);
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return FALSE;
  }
  g_clear_pointer (&value, g_variant_unref);

  if (!op.ok)
    g_propagate_error (error, op.error);
  return op.ok;
}

GVariant *
gum_quick_vm_get_global (GumQuickVm * self,
                       const gchar * path,
                       GError ** error)
{
  GumGlobalOp op = { .path = path, .is_set = FALSE };

  if (!GUM_IS_QUICK_VM (self) || g_atomic_int_get (&self->closing) ||
      g_atomic_int_get (&self->closed) ||
      !_gum_quick_vm_run_sync (self, gum_quick_vm_do_global, &op))
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_FAILED, "VM is closed");
    return NULL;
  }

  if (!op.ok)
  {
    g_clear_pointer (&op.out, g_variant_unref);
    g_propagate_error (error, op.error);
    return NULL;
  }
  return op.out;
}

