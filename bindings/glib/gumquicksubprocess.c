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

typedef struct _GumQuickExecData GumQuickExecData;

struct _GumQuickExecData
{
  GSubprocess * proc;
  gboolean binary;
};

GUMJS_DECLARE_CONSTRUCTOR (gumjs_subprocess_construct)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_spawn)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_exec)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_shell_quote)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_parse_argv)
static void gum_quick_exec_data_free (gpointer ptr);
static void gum_quick_exec_finish (GObject * source, GAsyncResult * result,
    GumQuickPromise * promise);

GUMJS_DECLARE_GETTER (gumjs_subprocess_get_pid)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdin)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdout)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stderr)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_force_exit)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_send_signal)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_wait)
static void gum_quick_wait_finish (GObject * source, GAsyncResult * result,
    GumQuickPromise * promise);

static void gum_quick_subprocess_kill_and_unref (GSubprocess * proc);

static const GumQuickResourceOps gum_subprocess_resource_ops =
{
  .on_cancel = (void (*) (gpointer)) g_subprocess_force_exit,
  .destroy = (GDestroyNotify) gum_quick_subprocess_kill_and_unref,
};

static const JSClassDef gumjs_subprocess_def =
{
  .class_name = "Subprocess",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_subprocess_static_entries[] =
{
  JS_CFUNC_DEF ("spawn", 1, gumjs_subprocess_spawn),
  JS_CFUNC_DEF ("exec", 1, gumjs_subprocess_exec),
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
  JS_CFUNC_DEF ("wait", 0, gumjs_subprocess_wait),
};

static JSAtom
gum_subprocess_make_sym_atom (JSContext * ctx,
                              const gchar * desc)
{
  JSAtom atom = JS_ATOM_NULL;
  JSValue sym = JS_NewSymbol (ctx, desc, false);
  if (!JS_IsException (sym))
    atom = JS_ValueToAtom (ctx, sym);
  else
    JS_FreeValue (ctx, JS_GetException (ctx));
  JS_FreeValue (ctx, sym);
  return atom;
}

void
_gum_quick_subprocess_init (GumQuickSubprocess * self,
                            JSValue ns,
                            GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;
  self->cached_stdin_atom = gum_subprocess_make_sym_atom (ctx, "gumqjs.subprocess.stdin");
  self->cached_stdout_atom = gum_subprocess_make_sym_atom (ctx, "gumqjs.subprocess.stdout");
  self->cached_stderr_atom = gum_subprocess_make_sym_atom (ctx, "gumqjs.subprocess.stderr");
  _gum_quick_core_store_module_data (core, "subprocess", self);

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
  (void) self;
}

void
_gum_quick_subprocess_dispose (GumQuickSubprocess * self)
{
  JSContext * ctx = self->core->ctx;
  if (self->cached_stdin_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->cached_stdin_atom);
    self->cached_stdin_atom = JS_ATOM_NULL;
  }
  if (self->cached_stdout_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->cached_stdout_atom);
    self->cached_stdout_atom = JS_ATOM_NULL;
  }
  if (self->cached_stderr_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->cached_stderr_atom);
    self->cached_stderr_atom = JS_ATOM_NULL;
  }
}

void
_gum_quick_subprocess_finalize (GumQuickSubprocess * self)
{
  (void) self;
}

static GumQuickSubprocess *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "subprocess");
}

static gboolean
gum_subprocess_resource_get (JSContext * ctx,
                             JSValueConst val,
                             GumQuickCore * core,
                             GumQuickResource ** resource)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->subprocess_class, core,
      (gpointer *) resource);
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
    if (!JS_IsObject (opts_val) || JS_IsFunction (ctx, opts_val))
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

  if (core->flushing)
  {
    g_object_unref (launcher);
    g_strfreev (strv);
    return _gum_quick_throw_literal (ctx, "VM is unloading");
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
  _gum_quick_resource_new (core, wrapper, proc, &gum_subprocess_resource_ops,
      NULL, GUM_QUICK_RESOURCE_FLAG_NONE);
  return wrapper;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_subprocess_exec)
{
  JSValue argv_val;
  JSValue opts_val = JS_UNDEFINED;
  JSValueConst plain_opts;
  GumQuickAsyncCancel cancel;
  gchar ** strv = NULL;
  GSubprocessLauncher * launcher = NULL;
  GBytes * stdin_bytes = NULL;
  gboolean binary = FALSE;
  GError * error = NULL;
  GSubprocess * proc;
  GumQuickPromise * p;
  GumQuickExecData * data;
  JSValue promise;

  if (!_gum_quick_args_parse (args, "A|v", &argv_val, &opts_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, opts_val, core, &cancel))
    return JS_EXCEPTION;

  plain_opts = _gum_quick_cancel_options_plain_object (ctx, opts_val, &cancel);

  {
    gchar * enc = NULL;
    if (!_gum_quick_opt_string (ctx, plain_opts, "encoding", &enc))
    {
      _gum_quick_cancel_options_clear (ctx, core, &cancel);
      return JS_EXCEPTION;
    }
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
        _gum_quick_cancel_options_clear (ctx, core, &cancel);
        return JS_EXCEPTION;
      }
      g_free (enc);
    }
  }

  if (!_gum_quick_js_array_to_strv (ctx, argv_val, core, FALSE,
      "expected non-empty argv array", &strv, NULL))
  {
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  if (!build_subprocess_launcher (ctx, plain_opts,
      G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
      FALSE, &launcher, NULL, &stdin_bytes))
  {
    g_strfreev (strv);
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return JS_EXCEPTION;
  }

  if (core->flushing)
  {
    g_object_unref (launcher);
    g_strfreev (strv);
    g_clear_pointer (&stdin_bytes, g_bytes_unref);
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_literal (ctx, "VM is unloading");
  }

  proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) strv,
      &error);
  g_object_unref (launcher);
  g_strfreev (strv);
  if (proc == NULL)
  {
    g_clear_pointer (&stdin_bytes, g_bytes_unref);
    _gum_quick_cancel_options_clear (ctx, core, &cancel);
    return _gum_quick_throw_error (ctx, &error);
  }

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
  {
    g_subprocess_force_exit (proc);
    g_object_unref (proc);
    g_clear_pointer (&stdin_bytes, g_bytes_unref);
    return JS_EXCEPTION;
  }

  data = g_slice_new (GumQuickExecData);
  data->proc = proc;
  data->binary = binary;
  gum_quick_promise_set_user_data (p, data, gum_quick_exec_data_free);

  g_subprocess_communicate_async (proc, stdin_bytes,
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_exec_finish, p);
  g_clear_pointer (&stdin_bytes, g_bytes_unref);

  return promise;
}

static void
gum_quick_exec_data_free (gpointer ptr)
{
  GumQuickExecData * data = ptr;

  if (data->proc != NULL)
    g_subprocess_force_exit (data->proc);
  g_clear_object (&data->proc);
  g_slice_free (GumQuickExecData, data);
}

static void
gum_quick_exec_finish (GObject * source,
                       GAsyncResult * result,
                       GumQuickPromise * p)
{
  GumQuickCore * core = p->core;
  JSContext * ctx = (core != NULL) ? core->ctx : NULL;
  GumQuickExecData * data = gum_quick_promise_get_user_data (p);
  GBytes * out_bytes = NULL, * err_bytes = NULL;
  GError * error = NULL;
  gboolean ok;
  GumQuickScope scope;

  ok = g_subprocess_communicate_finish (G_SUBPROCESS (source), result,
      &out_bytes, &err_bytes, &error);

  if (!ok)
  {
    g_subprocess_force_exit (G_SUBPROCESS (source));
    g_clear_pointer (&out_bytes, g_bytes_unref);
    g_clear_pointer (&err_bytes, g_bytes_unref);
    _gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_unref (p);
    return;
  }

  if (ctx == NULL)
  {
    g_clear_pointer (&out_bytes, g_bytes_unref);
    g_clear_pointer (&err_bytes, g_bytes_unref);
    gum_quick_promise_unref (p);
    return;
  }

  _gum_quick_scope_enter (&scope, core);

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
      if (data->binary)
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
              JS_PROP_C_W_E) >= 0;
      if (built)
      {
        JSValue v = out_val;
        out_val = JS_UNDEFINED;
        built = JS_DefinePropertyValueStr (ctx, obj, "stdout", v,
            JS_PROP_C_W_E) >= 0;
      }
      if (built)
      {
        JSValue v = err_val;
        err_val = JS_UNDEFINED;
        built = JS_DefinePropertyValueStr (ctx, obj, "stderr", v,
            JS_PROP_C_W_E) >= 0;
      }
    }

    g_clear_pointer (&out_bytes, g_bytes_unref);
    g_clear_pointer (&err_bytes, g_bytes_unref);

    if (built)
    {
      _gum_quick_scope_leave (&scope);
      gum_quick_promise_resolve_js (p, obj);
    }
    else
    {
      JSValue exc = JS_GetException (ctx);
      JS_FreeValue (ctx, out_val);
      JS_FreeValue (ctx, err_val);
      JS_FreeValue (ctx, obj);
      _gum_quick_scope_leave (&scope);
      gum_quick_promise_reject_js (p, exc);
    }
    gum_quick_promise_unref (p);
  }
}

static JSValue
gum_subprocess_get_cached_pipe (JSContext * ctx,
                                JSValueConst this_val,
                                GumQuickCore * core,
                                GSubprocessFlags required_flag,
                                JSAtom cache_atom,
                                gboolean is_output,
                                gboolean is_stderr)
{
  GumQuickResource * self;
  GSubprocessFlags flags;
  JSValue wrapper;

  if (!gum_subprocess_resource_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  flags = (GSubprocessFlags) GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (self->handle), "gum-stdio-flags"));
  if ((flags & required_flag) == 0)
    return JS_NULL;

  if (cache_atom != JS_ATOM_NULL)
  {
    wrapper = JS_GetProperty (ctx, this_val, cache_atom);
    if (JS_IsException (wrapper) || !JS_IsUndefined (wrapper))
      return wrapper;
  }

  /* Child stream holds a C ref on @self via parent, keeping the child process
   * alive even if JS drops the Subprocess wrapper (zero JS reference cycle). */
  if (is_output)
  {
    wrapper = _gum_quick_stream_wrap_output (core,
        g_subprocess_get_stdin_pipe (G_SUBPROCESS (self->handle)), self);
  }
  else
  {
    GInputStream * pipe = is_stderr
        ? g_subprocess_get_stderr_pipe (G_SUBPROCESS (self->handle))
        : g_subprocess_get_stdout_pipe (G_SUBPROCESS (self->handle));
    wrapper = _gum_quick_stream_wrap_input (core, pipe, self);
  }

  if (JS_IsException (wrapper) || JS_IsNull (wrapper))
    return wrapper;

  if (cache_atom != JS_ATOM_NULL)
  {
    if (JS_DefinePropertyValue (ctx, this_val, cache_atom,
        JS_DupValue (ctx, wrapper), 0) < 0)
    {
      JS_FreeValue (ctx, wrapper);
      return JS_EXCEPTION;
    }
  }

  return wrapper;
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_pid)
{
  GumQuickResource * self;
  const gchar * id;
  if (!gum_subprocess_resource_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  id = g_subprocess_get_identifier (G_SUBPROCESS (self->handle));
  return (id != NULL) ? JS_NewString (ctx, id) : JS_NULL;
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stdin)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  return gum_subprocess_get_cached_pipe (ctx, this_val, core,
      G_SUBPROCESS_FLAGS_STDIN_PIPE, parent->cached_stdin_atom, TRUE, FALSE);
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stdout)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  return gum_subprocess_get_cached_pipe (ctx, this_val, core,
      G_SUBPROCESS_FLAGS_STDOUT_PIPE, parent->cached_stdout_atom, FALSE, FALSE);
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_stderr)
{
  GumQuickSubprocess * parent = gumjs_get_parent_module (core);
  return gum_subprocess_get_cached_pipe (ctx, this_val, core,
      G_SUBPROCESS_FLAGS_STDERR_PIPE, parent->cached_stderr_atom, FALSE, TRUE);
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_force_exit)
{
  GumQuickResource * self;
  if (!gum_subprocess_resource_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  g_subprocess_force_exit (G_SUBPROCESS (self->handle));
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_send_signal)
{
#ifdef G_OS_UNIX
  GumQuickResource * self;
  gint sig;
  if (!gum_subprocess_resource_get (ctx, this_val, core, &self))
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

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_subprocess_wait)
{
  GumQuickResource * self;
  JSValue opts_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  JSValue promise;

  if (!gum_subprocess_resource_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|v", &opts_val))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, opts_val, core, &cancel))
    return JS_EXCEPTION;

  p = _gum_quick_promise_new (core, self, &cancel,
      GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH, &promise);
  if (p == NULL)
    return JS_EXCEPTION;

  g_subprocess_wait_async (G_SUBPROCESS (self->handle),
      gum_quick_promise_get_cancellable (p),
      (GAsyncReadyCallback) gum_quick_wait_finish, p);
  return promise;
}

static void
gum_quick_wait_finish (GObject * source,
                       GAsyncResult * result,
                       GumQuickPromise * p)
{
  GError * error = NULL;
  gboolean ok;

  ok = g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error);

  if (ok)
  {
    if (p->core != NULL && p->core->ctx != NULL)
    {
      gum_quick_promise_resolve_js (p,
          JS_NewInt32 (p->core->ctx,
              subprocess_exit_code (G_SUBPROCESS (source))));
    }
  }
  else
  {
    _gum_quick_promise_reject_take_error (p, &error);
  }
  gum_quick_promise_unref (p);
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
