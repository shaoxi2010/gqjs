/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquicksubprocess.h"

#include "gumquickglib.h"
#include "gumquickmacros.h"
#include "gumquickstream.h"

#include <string.h>
#ifdef G_OS_UNIX
# include <signal.h>
#endif

typedef struct _GumQuickExecOperation GumQuickExecOperation;
typedef struct _GumQuickWaitOperation GumQuickWaitOperation;

struct _GumQuickExecOperation
{
  GumQuickModuleOperation operation;
  GSubprocess * proc;
  GBytes * stdin_bytes;
  gboolean binary;
};

struct _GumQuickWaitOperation
{
  GumQuickObjectOperation operation;
};

GUMJS_DECLARE_CONSTRUCTOR (gumjs_subprocess_construct)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_spawn)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_exec)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_shell_quote)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_parse_argv)
static void gum_quick_exec_op_dispose (GumQuickExecOperation * self);
static void gum_quick_exec_op_start (GumQuickExecOperation * self);
static void gum_quick_exec_op_finish (GObject * source, GAsyncResult * result,
    GumQuickExecOperation * self);

GUMJS_DECLARE_GETTER (gumjs_subprocess_get_pid)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdin)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdout)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stderr)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_force_exit)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_send_signal)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_wait)
static void gum_quick_wait_op_start (GumQuickWaitOperation * self);
static void gum_quick_wait_op_finish (GObject * source, GAsyncResult * result,
    GumQuickWaitOperation * self);

static void gum_quick_subprocess_kill_and_unref (GSubprocess * proc);

static const JSClassDef gumjs_subprocess_def =
{
  .class_name = "Subprocess",
  .finalizer = _gum_quick_object_finalize,
};

static const JSCFunctionListEntry gumjs_subprocess_static_entries[] =
{
  JS_CFUNC_DEF ("spawn", 1, gumjs_subprocess_spawn),
  JS_CFUNC_DEF ("_exec", 3, gumjs_subprocess_exec),
  JS_CFUNC_DEF ("shellQuote", 1, gumjs_subprocess_shell_quote),
  JS_CFUNC_DEF ("parseArgv", 1, gumjs_subprocess_parse_argv),
};

static const JSCFunctionListEntry gumjs_subprocess_entries[] =
{
  JS_CGETSET_DEF ("pid", gumjs_subprocess_get_pid, NULL),
  JS_CGETSET_DEF ("stdin", gumjs_subprocess_get_stdin, NULL),
  JS_CGETSET_DEF ("stdout", gumjs_subprocess_get_stdout, NULL),
  JS_CGETSET_DEF ("stderr", gumjs_subprocess_get_stderr, NULL),
  JS_CFUNC_DEF ("forceExit", 0, gumjs_subprocess_force_exit),
  JS_CFUNC_DEF ("sendSignal", 1, gumjs_subprocess_send_signal),
  JS_CFUNC_DEF ("_wait", 1, gumjs_subprocess_wait),
};

void
_gum_quick_subprocess_init (GumQuickSubprocess * self,
                            JSValue ns,
                            GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;
  self->owner_atom = JS_ATOM_NULL;
  _gum_quick_core_store_module_data (core, "subprocess", self);
  _gum_quick_object_manager_init (&self->objects, self, core);
  self->objects.handle_destroy =
      (GDestroyNotify) gum_quick_subprocess_kill_and_unref;

  {
    JSValue sym_ctor = JS_GetPropertyStr (ctx, ns, "Symbol");
    if (JS_IsFunction (ctx, sym_ctor))
    {
      JSValue desc = JS_NewString (ctx, "gumqjs.subprocess");
      JSValue sym = JS_Call (ctx, sym_ctor, JS_UNDEFINED, 1, &desc);
      if (!JS_IsException (sym))
        self->owner_atom = JS_ValueToAtom (ctx, sym);
      else
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, sym);
      JS_FreeValue (ctx, desc);
    }
    else if (JS_IsException (sym_ctor))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeValue (ctx, sym_ctor);
  }

  _gum_quick_create_class (ctx, &gumjs_subprocess_def, core,
      &self->subprocess_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_subprocess_construct,
      gumjs_subprocess_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_subprocess_static_entries,
      G_N_ELEMENTS (gumjs_subprocess_static_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_subprocess_entries,
      G_N_ELEMENTS (gumjs_subprocess_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_subprocess_def.class_name, ctor,
      JS_PROP_C_W_E);
}

static void
gum_quick_subprocess_kill_and_unref (GSubprocess * proc)
{
  /* Prevent GC-dropped Subprocess wrappers from leaking running orphan children. */
  if (g_subprocess_get_identifier (proc) != NULL)
    g_subprocess_force_exit (proc);
  g_object_unref (proc);
}

static gint
subprocess_exit_code (GSubprocess * proc)
{
  if (g_subprocess_get_if_exited (proc))
    return g_subprocess_get_exit_status (proc);
  if (g_subprocess_get_if_signaled (proc))
    return 128 + g_subprocess_get_term_sig (proc);
  return -1;
}

void
_gum_quick_subprocess_flush (GumQuickSubprocess * self)
{
  GHashTableIter iter;
  gpointer handle;

  /* Terminate still-running spawned children so script unload never leaks orphans */
  g_hash_table_iter_init (&iter, self->objects.object_by_handle);
  while (g_hash_table_iter_next (&iter, &handle, NULL))
    g_subprocess_force_exit (G_SUBPROCESS (handle));

  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_subprocess_dispose (GumQuickSubprocess * self)
{
  if (self->owner_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (self->core->ctx, self->owner_atom);
    self->owner_atom = JS_ATOM_NULL;
  }
}

void
_gum_quick_subprocess_finalize (GumQuickSubprocess * self)
{
  _gum_quick_object_manager_free (&self->objects);
}

static GumQuickSubprocess *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "subprocess");
}

static gboolean
gum_subprocess_object_get (JSContext * ctx,
                           JSValueConst val,
                           GumQuickCore * core,
                           GumQuickObject ** object)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->subprocess_class, core,
      (gpointer *) object);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_subprocess_construct)
{
  return _gum_quick_throw_literal (ctx, "use Subprocess.spawn() or Subprocess.exec()");
}

static gboolean
parse_stdio_mode (JSContext * ctx,
                  JSValueConst opts_val,
                  const gchar * prop_name,
                  const gchar * default_mode,
                  gboolean allow_merge,
                  gchar ** out_mode)
{
  JSValue v = JS_GetPropertyStr (ctx, opts_val, prop_name);
  if (JS_IsException (v))
    return FALSE;

  if (JS_IsUndefined (v) || JS_IsNull (v))
  {
    JS_FreeValue (ctx, v);
    *out_mode = g_strdup (default_mode);
    return TRUE;
  }

  if (!JS_IsString (v))
  {
    JS_FreeValue (ctx, v);
    JS_ThrowTypeError (ctx, "options.%s must be a string", prop_name);
    return FALSE;
  }

  const char * mode = JS_ToCString (ctx, v);
  JS_FreeValue (ctx, v);
  if (mode == NULL)
    return FALSE;

  gboolean valid = (strcmp (mode, "inherit") == 0 ||
      strcmp (mode, "pipe") == 0 ||
      strcmp (mode, "null") == 0 ||
      (allow_merge && strcmp (mode, "merge") == 0));
  if (!valid)
  {
    JS_ThrowTypeError (ctx,
        "invalid options.%s '%s' (expected 'inherit', 'pipe', 'null'%s)",
        prop_name, mode, allow_merge ? ", or 'merge'" : "");
    JS_FreeCString (ctx, mode);
    return FALSE;
  }

  *out_mode = g_strdup (mode);
  JS_FreeCString (ctx, mode);
  return TRUE;
}

static gboolean
apply_launcher_stdio (JSContext * ctx,
                      JSValueConst opts_val,
                      gboolean allow_stdio,
                      GSubprocessFlags * flags,
                      GBytes ** out_stdin_bytes)
{
  if (allow_stdio)
  {
    gchar * in_mode = NULL, * out_mode = NULL, * err_mode = NULL;

    if (!parse_stdio_mode (ctx, opts_val, "stdin", "null", FALSE, &in_mode) ||
        !parse_stdio_mode (ctx, opts_val, "stdout", "inherit", FALSE, &out_mode) ||
        !parse_stdio_mode (ctx, opts_val, "stderr", "inherit", TRUE, &err_mode))
    {
      g_free (in_mode);
      g_free (out_mode);
      g_free (err_mode);
      return FALSE;
    }

    if (strcmp (in_mode, "pipe") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    else if (strcmp (in_mode, "inherit") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDIN_INHERIT;

    if (strcmp (out_mode, "pipe") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDOUT_PIPE;
    else if (strcmp (out_mode, "null") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDOUT_SILENCE;

    if (strcmp (err_mode, "pipe") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDERR_PIPE;
    else if (strcmp (err_mode, "null") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDERR_SILENCE;
    else if (strcmp (err_mode, "merge") == 0)
      *flags |= G_SUBPROCESS_FLAGS_STDERR_MERGE;

    g_free (in_mode);
    g_free (out_mode);
    g_free (err_mode);
    return TRUE;
  }

  if (out_stdin_bytes == NULL)
    return TRUE;

  {
    JSValue in_val = JS_GetPropertyStr (ctx, opts_val, "stdin");
    if (JS_IsException (in_val))
      return FALSE;

    if (!JS_IsUndefined (in_val) && !JS_IsNull (in_val))
    {
      if (JS_IsString (in_val))
      {
        size_t slen = 0;
        const char * s = JS_ToCStringLen (ctx, &slen, in_val);
        JS_FreeValue (ctx, in_val);
        if (s == NULL)
          return FALSE;
        *out_stdin_bytes = g_bytes_new (s, slen);
        JS_FreeCString (ctx, s);
      }
      else if (_gum_quick_buffer_view_get (ctx, in_val, out_stdin_bytes))
      {
        JS_FreeValue (ctx, in_val);
      }
      else
      {
        JS_FreeValue (ctx, in_val);
        if (!JS_HasException (ctx))
        {
          JS_ThrowTypeError (ctx,
              "options.stdin must be a string, ArrayBuffer, or ArrayBufferView");
        }
        return FALSE;
      }
      *flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }
    else
    {
      JS_FreeValue (ctx, in_val);
    }
  }

  return TRUE;
}

static gboolean
apply_launcher_env (JSContext * ctx,
                    JSValueConst opts_val,
                    GSubprocessLauncher * launcher)
{
  JSValue clear_val, env_val;
  JSPropertyEnum * props = NULL;
  uint32_t prop_count = 0;

  clear_val = JS_GetPropertyStr (ctx, opts_val, "clearEnv");
  if (JS_IsException (clear_val))
    return FALSE;
  if (JS_ToBool (ctx, clear_val) > 0)
  {
    gchar * empty_env[] = { NULL };
    g_subprocess_launcher_set_environ (launcher, empty_env);
  }
  JS_FreeValue (ctx, clear_val);

  env_val = JS_GetPropertyStr (ctx, opts_val, "env");
  if (JS_IsException (env_val))
    return FALSE;
  if (JS_IsUndefined (env_val) || JS_IsNull (env_val))
  {
    JS_FreeValue (ctx, env_val);
    return TRUE;
  }

  if (!JS_IsObject (env_val) || JS_IsArray (env_val) ||
      JS_IsFunction (ctx, env_val))
  {
    JS_FreeValue (ctx, env_val);
    JS_ThrowTypeError (ctx, "options.env must be a plain object");
    return FALSE;
  }

  if (JS_GetOwnPropertyNames (ctx, &props, &prop_count, env_val,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
  {
    JS_FreeValue (ctx, env_val);
    return FALSE;
  }

  for (uint32_t i = 0; i < prop_count; i++)
  {
    JSValue key_val = JS_AtomToString (ctx, props[i].atom);
    size_t key_len = 0;
    const char * key = NULL;
    JSValue val = JS_UNDEFINED;

    if (!JS_IsException (key_val))
      key = JS_ToCStringLen (ctx, &key_len, key_val);
    JS_FreeValue (ctx, key_val);
    if (key != NULL)
      val = JS_GetProperty (ctx, env_val, props[i].atom);
    if (key == NULL || JS_IsException (val))
    {
      if (key != NULL)
        JS_FreeCString (ctx, key);
      JS_FreeValue (ctx, val);
      JS_FreePropertyEnum (ctx, props, prop_count);
      JS_FreeValue (ctx, env_val);
      return FALSE;
    }
    if (key_len == 0 || memchr (key, '\0', key_len) != NULL ||
        memchr (key, '=', key_len) != NULL)
    {
      JS_ThrowTypeError (ctx, "invalid environment variable name '%s'", key);
      JS_FreeCString (ctx, key);
      JS_FreeValue (ctx, val);
      JS_FreePropertyEnum (ctx, props, prop_count);
      JS_FreeValue (ctx, env_val);
      return FALSE;
    }
    if (JS_IsNull (val) || JS_IsUndefined (val))
    {
      g_subprocess_launcher_unsetenv (launcher, key);
    }
    else
    {
      size_t vlen = 0;
      const char * sval = JS_ToCStringLen (ctx, &vlen, val);
      if (sval == NULL)
      {
        JS_FreeCString (ctx, key);
        JS_FreeValue (ctx, val);
        JS_FreePropertyEnum (ctx, props, prop_count);
        JS_FreeValue (ctx, env_val);
        return FALSE;
      }
      if (memchr (sval, '\0', vlen) != NULL)
      {
        JS_FreeCString (ctx, sval);
        JS_FreeCString (ctx, key);
        JS_FreeValue (ctx, val);
        JS_FreePropertyEnum (ctx, props, prop_count);
        JS_FreeValue (ctx, env_val);
        JS_ThrowTypeError (ctx,
            "environment variable value must not contain NUL bytes");
        return FALSE;
      }
      g_subprocess_launcher_setenv (launcher, key, sval, TRUE);
      JS_FreeCString (ctx, sval);
    }
    JS_FreeCString (ctx, key);
    JS_FreeValue (ctx, val);
  }

  JS_FreePropertyEnum (ctx, props, prop_count);
  JS_FreeValue (ctx, env_val);
  return TRUE;
}

static gboolean
build_subprocess_launcher (JSContext * ctx,
                           JSValueConst opts_val,
                           GSubprocessFlags base_flags,
                           gboolean allow_stdio,
                           GSubprocessLauncher ** out_launcher,
                           GSubprocessFlags * out_flags,
                           GBytes ** out_stdin_bytes)
{
  GSubprocessFlags flags = base_flags;
  GSubprocessLauncher * launcher = NULL;
  GBytes * stdin_bytes = NULL;

  if (!JS_IsUndefined (opts_val) && !JS_IsNull (opts_val))
  {
    if (!JS_IsObject (opts_val))
    {
      JS_ThrowTypeError (ctx, "options must be an object");
      return FALSE;
    }

    if (!apply_launcher_stdio (ctx, opts_val, allow_stdio, &flags,
        out_stdin_bytes != NULL ? &stdin_bytes : NULL))
      return FALSE;
  }

  launcher = g_subprocess_launcher_new (flags);

  if (!JS_IsUndefined (opts_val) && !JS_IsNull (opts_val))
  {
    JSValue cwd_val = JS_GetPropertyStr (ctx, opts_val, "cwd");
    if (JS_IsException (cwd_val))
      goto fail;
    if (!JS_IsUndefined (cwd_val) && !JS_IsNull (cwd_val))
    {
      size_t cwd_len = 0;
      const char * cwd;

      if (!JS_IsString (cwd_val))
      {
        JS_FreeValue (ctx, cwd_val);
        JS_ThrowTypeError (ctx, "options.cwd must be a string");
        goto fail;
      }
      cwd = JS_ToCStringLen (ctx, &cwd_len, cwd_val);
      JS_FreeValue (ctx, cwd_val);
      if (cwd == NULL)
        goto fail;
      if (memchr (cwd, '\0', cwd_len) != NULL)
      {
        JS_FreeCString (ctx, cwd);
        JS_ThrowTypeError (ctx, "options.cwd must not contain NUL bytes");
        goto fail;
      }
      g_subprocess_launcher_set_cwd (launcher, cwd);
      JS_FreeCString (ctx, cwd);
    }
    else
    {
      JS_FreeValue (ctx, cwd_val);
    }

    if (!apply_launcher_env (ctx, opts_val, launcher))
      goto fail;
  }

  *out_launcher = launcher;
  if (out_flags != NULL)
    *out_flags = flags;
  if (out_stdin_bytes != NULL)
    *out_stdin_bytes = stdin_bytes;
  else
    g_clear_pointer (&stdin_bytes, g_bytes_unref);
  return TRUE;

fail:
  g_clear_object (&launcher);
  g_clear_pointer (&stdin_bytes, g_bytes_unref);
  return FALSE;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_spawn)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  JSValue argv_val;
  JSValue opts_val = JS_UNDEFINED;
  gchar ** strv = NULL;
  GSubprocessLauncher * launcher = NULL;
  GSubprocessFlags flags = G_SUBPROCESS_FLAGS_NONE;
  GError * error = NULL;
  GSubprocess * proc;
  JSValue wrapper;

  if (!_gum_quick_args_parse (args, "A|O?", &argv_val, &opts_val))
    return JS_EXCEPTION;

  if (!_gum_quick_js_array_to_strv (ctx, argv_val, core, FALSE,
      "expected non-empty argv array", &strv, NULL))
    return JS_EXCEPTION;

  if (!build_subprocess_launcher (ctx, opts_val, G_SUBPROCESS_FLAGS_NONE, TRUE,
      &launcher, &flags, NULL))
  {
    g_strfreev (strv);
    return JS_EXCEPTION;
  }

  proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) strv,
      &error);
  g_object_unref (launcher);
  g_strfreev (strv);
  if (proc == NULL)
    return _gum_quick_throw_error (ctx, &error);

  g_object_set_data (G_OBJECT (proc), "gum-stdio-flags",
      GUINT_TO_POINTER ((guint) flags));

  wrapper = JS_NewObjectClass (ctx, parent->subprocess_class);
  if (JS_IsException (wrapper))
  {
    g_subprocess_force_exit (proc);
    g_object_unref (proc);
    return JS_EXCEPTION;
  }
  _gum_quick_object_manager_add (&parent->objects, ctx, wrapper, proc);
  return wrapper;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_exec)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  JSValue argv_val, opts_val, callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  gchar ** strv = NULL;
  GSubprocessLauncher * launcher = NULL;
  GBytes * stdin_bytes = NULL;
  gboolean binary = FALSE;
  GError * error = NULL;
  GSubprocess * proc;
  GumQuickExecOperation * op;

  if (!_gum_quick_args_parse (args, "AO?F|V?", &argv_val, &opts_val, &callback,
      &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  {
    gchar * enc = NULL;
    if (!_gum_quick_opt_string (ctx, opts_val, "encoding", &enc))
      return JS_EXCEPTION;
    if (enc != NULL)
    {
      if (g_ascii_strcasecmp (enc, "binary") == 0)
      {
        binary = TRUE;
      }
      else if (g_ascii_strcasecmp (enc, "utf8") != 0 &&
          g_ascii_strcasecmp (enc, "utf-8") != 0)
      {
        JS_ThrowTypeError (ctx,
            "invalid options.encoding '%s' (expected 'utf8' or 'binary')", enc);
        g_free (enc);
        return JS_EXCEPTION;
      }
      g_free (enc);
    }
  }

  if (!_gum_quick_js_array_to_strv (ctx, argv_val, core, FALSE,
      "expected non-empty argv array", &strv, NULL))
    return JS_EXCEPTION;

  if (!build_subprocess_launcher (ctx, opts_val,
      G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
      FALSE, &launcher, NULL, &stdin_bytes))
  {
    g_strfreev (strv);
    return JS_EXCEPTION;
  }

  proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) strv,
      &error);
  g_object_unref (launcher);
  g_strfreev (strv);
  if (proc == NULL)
  {
    g_clear_pointer (&stdin_bytes, g_bytes_unref);
    return _gum_quick_throw_error (ctx, &error);
  }

  op = _gum_quick_module_operation_new (GumQuickExecOperation, parent, callback,
      gum_quick_exec_op_start, gum_quick_exec_op_dispose);
  _gum_quick_module_operation_set_cancellable (GUM_QUICK_MODULE_OPERATION (op),
      user_cancellable);
  op->proc = proc;
  op->stdin_bytes = stdin_bytes;
  op->binary = binary;
  _gum_quick_module_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_exec_op_dispose (GumQuickExecOperation * self)
{
  if (self->proc != NULL)
    g_subprocess_force_exit (self->proc);
  g_clear_object (&self->proc);
  g_clear_pointer (&self->stdin_bytes, g_bytes_unref);
}

static void
gum_quick_exec_op_start (GumQuickExecOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);

  g_subprocess_communicate_async (self->proc, self->stdin_bytes,
      op->cancellable, (GAsyncReadyCallback) gum_quick_exec_op_finish, self);
}

static void
gum_quick_exec_op_finish (GObject * source,
                          GAsyncResult * result,
                          GumQuickExecOperation * self)
{
  GumQuickModuleOperation * op = GUM_QUICK_MODULE_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GBytes * out_bytes = NULL, * err_bytes = NULL;
  GError * error = NULL;
  gboolean ok;
  GumQuickScope scope;
  JSValue argv[2];

  ok = g_subprocess_communicate_finish (G_SUBPROCESS (source), result,
      &out_bytes, &err_bytes, &error);

  _gum_quick_scope_enter (&scope, core);

  if (ok)
  {
    gsize out_len = 0, err_len = 0;
    const char * out_str = out_bytes
        ? (const char *) g_bytes_get_data (out_bytes, &out_len) : "";
    const char * err_str = err_bytes
        ? (const char *) g_bytes_get_data (err_bytes, &err_len) : "";
    JSValue obj = JS_NewObject (ctx);
    JSValue out_val = JS_UNDEFINED;
    JSValue err_val = JS_UNDEFINED;
    gboolean built = !JS_IsException (obj);

    if (built)
    {
      if (self->binary)
      {
        out_val = (out_bytes != NULL)
            ? gum_quick_bytes_to_js (ctx, out_bytes)
            : JS_NewArrayBufferCopy (ctx, NULL, 0);
        err_val = (err_bytes != NULL)
            ? gum_quick_bytes_to_js (ctx, err_bytes)
            : JS_NewArrayBufferCopy (ctx, NULL, 0);
      }
      else
      {
        out_val = JS_NewStringLen (ctx, out_str ? out_str : "", out_len);
        err_val = JS_NewStringLen (ctx, err_str ? err_str : "", err_len);
      }
      built = !JS_IsException (out_val) && !JS_IsException (err_val) &&
          JS_DefinePropertyValueStr (ctx, obj, "status",
              JS_NewInt32 (ctx, subprocess_exit_code (G_SUBPROCESS (source))),
              JS_PROP_C_W_E) >= 0 &&
          JS_DefinePropertyValueStr (ctx, obj, "stdout", out_val,
              JS_PROP_C_W_E) >= 0 &&
          JS_DefinePropertyValueStr (ctx, obj, "stderr", err_val,
              JS_PROP_C_W_E) >= 0;
      if (built)
      {
        out_val = JS_UNDEFINED;
        err_val = JS_UNDEFINED;
      }
    }

    if (built)
    {
      argv[0] = JS_NULL;
      argv[1] = obj;
    }
    else
    {
      JS_FreeValue (ctx, out_val);
      JS_FreeValue (ctx, err_val);
      JS_FreeValue (ctx, obj);
      argv[0] = JS_GetException (ctx);
      argv[1] = JS_NULL;
    }
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  g_clear_pointer (&out_bytes, g_bytes_unref);
  g_clear_pointer (&err_bytes, g_bytes_unref);

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_module_operation_finish (op);
}

static JSValue
gum_subprocess_attach_owner (JSContext * ctx,
                             GumQuickSubprocess * parent,
                             JSValueConst subprocess_val,
                             JSValue stream_val)
{
  if (JS_IsObject (stream_val) && parent->owner_atom != JS_ATOM_NULL)
  {
    int exists = JS_GetOwnProperty (ctx, NULL, stream_val, parent->owner_atom);
    if (exists == 0)
    {
      /* Retain parent Subprocess JS wrapper while stdio stream lives to avoid GC SIGKILL. */
      if (JS_DefinePropertyValue (ctx, stream_val, parent->owner_atom,
          JS_DupValue (ctx, subprocess_val), 0) < 0)
        JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }
  return stream_val;
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_pid)
{
  GumQuickObject * self;
  const gchar * id;
  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  id = g_subprocess_get_identifier (G_SUBPROCESS (self->handle));
  return (id != NULL) ? JS_NewString (ctx, id) : JS_NULL;
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stdin)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  GSubprocessFlags flags;

  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  flags = (GSubprocessFlags) GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (self->handle), "gum-stdio-flags"));
  if ((flags & G_SUBPROCESS_FLAGS_STDIN_PIPE) == 0)
    return JS_NULL;
  return gum_subprocess_attach_owner (ctx, parent, this_val,
      _gum_quick_stream_wrap_output (core,
          g_subprocess_get_stdin_pipe (G_SUBPROCESS (self->handle))));
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stdout)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  GSubprocessFlags flags;

  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  flags = (GSubprocessFlags) GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (self->handle), "gum-stdio-flags"));
  if ((flags & G_SUBPROCESS_FLAGS_STDOUT_PIPE) == 0)
    return JS_NULL;
  return gum_subprocess_attach_owner (ctx, parent, this_val,
      _gum_quick_stream_wrap_input (core,
          g_subprocess_get_stdout_pipe (G_SUBPROCESS (self->handle))));
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stderr)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  GumQuickObject * self;
  GSubprocessFlags flags;

  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  flags = (GSubprocessFlags) GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (self->handle), "gum-stdio-flags"));
  if ((flags & G_SUBPROCESS_FLAGS_STDERR_PIPE) == 0)
    return JS_NULL;
  return gum_subprocess_attach_owner (ctx, parent, this_val,
      _gum_quick_stream_wrap_input (core,
          g_subprocess_get_stderr_pipe (G_SUBPROCESS (self->handle))));
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_force_exit)
{
  GumQuickObject * self;
  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  g_subprocess_force_exit (G_SUBPROCESS (self->handle));
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_send_signal)
{
#ifdef G_OS_UNIX
  GumQuickObject * self;
  gint sig;
  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "i", &sig))
    return JS_EXCEPTION;
  if (sig <= 0 || sig >= NSIG)
    return _gum_quick_throw_literal (ctx, "invalid signal number");
  g_subprocess_send_signal (G_SUBPROCESS (self->handle), sig);
  return JS_UNDEFINED;
#else
  return _gum_quick_throw_literal (ctx, "sendSignal requires UNIX");
#endif
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_wait)
{
  GumQuickObject * self;
  JSValue callback;
  JSValue cancel_val = JS_NULL;
  GCancellable * user_cancellable = NULL;
  GumQuickWaitOperation * op;

  if (!gum_subprocess_object_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "F|V?", &callback, &cancel_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancellable_unwrap (ctx, cancel_val, core, &user_cancellable))
    return JS_EXCEPTION;

  op = _gum_quick_object_operation_new (GumQuickWaitOperation, self, callback,
      gum_quick_wait_op_start, NULL);
  _gum_quick_object_operation_set_cancellable (GUM_QUICK_OBJECT_OPERATION (op),
      user_cancellable);
  _gum_quick_object_operation_schedule (op);

  return JS_UNDEFINED;
}

static void
gum_quick_wait_op_start (GumQuickWaitOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);

  g_subprocess_wait_async (G_SUBPROCESS (op->object->handle),
      op->cancellable,
      (GAsyncReadyCallback) gum_quick_wait_op_finish, self);
}

static void
gum_quick_wait_op_finish (GObject * source,
                          GAsyncResult * result,
                          GumQuickWaitOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickCore * core = op->core;
  JSContext * ctx = core->ctx;
  GError * error = NULL;
  gboolean ok;
  GumQuickScope scope;
  JSValue argv[2];

  ok = g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error);

  _gum_quick_scope_enter (&scope, core);

  if (ok)
  {
    argv[0] = JS_NULL;
    argv[1] = JS_NewInt32 (ctx,
        subprocess_exit_code (G_SUBPROCESS (source)));
  }
  else
  {
    argv[0] = _gum_quick_error_new_take_error (ctx, &error, core);
    argv[1] = JS_NULL;
  }

  _gum_quick_scope_call_void (&scope, op->callback, JS_UNDEFINED,
      G_N_ELEMENTS (argv), argv);

  JS_FreeValue (ctx, argv[1]);
  JS_FreeValue (ctx, argv[0]);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_shell_quote)
{
  const gchar * raw;
  gchar * quoted;
  JSValue res;

  if (!_gum_quick_args_parse (args, "s", &raw))
    return JS_EXCEPTION;

  quoted = g_shell_quote (raw);
  res = JS_NewString (ctx, quoted);
  g_free (quoted);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_parse_argv)
{
  const gchar * cmd;
  gint argcp = 0;
  gchar ** argvp = NULL;
  GError * error = NULL;
  JSValue arr;

  if (!_gum_quick_args_parse (args, "s", &cmd))
    return JS_EXCEPTION;

  if (!g_shell_parse_argv (cmd, &argcp, &argvp, &error))
    return _gum_quick_throw_error (ctx, &error);

  arr = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) argvp, argcp);
  g_strfreev (argvp);
  return arr;
}
