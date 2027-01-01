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
#include "gumquickvm-priv.h"

#include <stdlib.h>
#include <string.h>

#define GUM_SUBPROCESS_DEFAULT_MAX_BUFFER (16U * 1024U * 1024U)
#define GUM_SUBPROCESS_READ_CHUNK         16384U

typedef struct _GumSubprocessHandle GumSubprocessHandle;
typedef struct _GumQuickExecData GumQuickExecData;
typedef struct _GumQuickExecPipe GumQuickExecPipe;

struct _GumSubprocessHandle
{
  GSubprocess * proc;
  GSubprocessFlags flags;
  gint pid;
  gboolean kill_on_drop;
};

struct _GumQuickExecPipe
{
  GumQuickPromise * promise;
  GInputStream * stream;
  GByteArray * buf;
  guint8 chunk[GUM_SUBPROCESS_READ_CHUNK];
  gboolean done;
};

struct _GumQuickExecData
{
  GSubprocess * proc;
  gboolean binary;
  gsize max_buffer;
  gboolean overflow;
  gboolean settled;
  gboolean wait_done;
  gboolean stdin_done;
  GError * first_error;
  GBytes * stdin_bytes;
  GOutputStream * stdin_stream;
  GumQuickExecPipe out_pipe;
  GumQuickExecPipe err_pipe;
};

GUMJS_DECLARE_CONSTRUCTOR (gumjs_subprocess_construct)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_spawn)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_exec)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_shell_quote)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_parse_argv)
static void gum_quick_exec_data_free (gpointer ptr);
static void gum_quick_exec_check_done (GumQuickPromise * p);

GUMJS_DECLARE_GETTER (gumjs_subprocess_get_pid)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdin)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stdout)
GUMJS_DECLARE_GETTER (gumjs_subprocess_get_stderr)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_force_exit)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_close)
GUMJS_DECLARE_FUNCTION (gumjs_subprocess_wait)
static JSValue gum_quick_wait_finish (GumQuickPromise * promise,
    JSContext * ctx, GObject * source, GAsyncResult * result, gpointer op_data);

static void gum_subprocess_handle_kill (GumSubprocessHandle * h);
static void gum_subprocess_handle_on_cancel (gpointer handle);
static gboolean gum_subprocess_handle_close_sync (gpointer handle,
    GError ** error);
static void gum_subprocess_handle_destroy (gpointer handle);

static const GumQuickResourceOps gum_subprocess_resource_ops =
{
  .on_cancel = gum_subprocess_handle_on_cancel,
  .close_sync = gum_subprocess_handle_close_sync,
  .destroy = gum_subprocess_handle_destroy,
};

static const JSClassDef gumjs_subprocess_def =
{
  .class_name = "Subprocess",
  .finalizer = _gum_quick_resource_finalizer,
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
  JS_CFUNC_DEF ("close", 0, gumjs_subprocess_close),
  JS_ALIAS_DEF ("[Symbol.dispose]", "close"),
  JS_CFUNC_DEF ("wait", 0, gumjs_subprocess_wait),
};

static JSAtom
gum_subprocess_make_sym_atom (JSContext * ctx,
                              const gchar * desc)
{
  JSAtom atom = JS_ATOM_NULL;
  JSValue sym = JS_NewPrivateSymbol (ctx, desc);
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
  _gum_quick_core_set_module_data (core, "subprocess", self);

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

static gint
gum_subprocess_parse_pid (GSubprocess * proc)
{
  const gchar * id = g_subprocess_get_identifier (proc);
  if (id == NULL || id[0] == '\0')
    return -1;
  return (gint) g_ascii_strtoll (id, NULL, 10);
}

static void
gum_subprocess_kill_proc (GSubprocess * proc)
{
  if (proc != NULL && g_subprocess_get_identifier (proc) != NULL)
    g_subprocess_force_exit (proc);
}

static void
gum_subprocess_handle_kill (GumSubprocessHandle * h)
{
  if (h == NULL || h->proc == NULL)
    return;
  gum_subprocess_kill_proc (h->proc);
}

static void
gum_subprocess_handle_on_cancel (gpointer handle)
{
  GumSubprocessHandle * h = handle;
  if (h != NULL)
    gum_subprocess_handle_kill (h);
}

static gboolean
gum_subprocess_handle_close_sync (gpointer handle,
                                  GError ** error)
{
  GumSubprocessHandle * h = handle;
  (void) error;
  if (h != NULL)
    gum_subprocess_handle_kill (h);
  return TRUE;
}

static void
gum_subprocess_handle_destroy (gpointer handle)
{
  GumSubprocessHandle * h = handle;
  if (h == NULL)
    return;
  if (h->kill_on_drop)
    gum_subprocess_handle_kill (h);
  g_clear_object (&h->proc);
  g_slice_free (GumSubprocessHandle, h);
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
  return _gum_quick_core_get_module_data (core, "subprocess");
}

static gboolean
gum_subprocess_resource_get (JSContext * ctx,
                             JSValueConst val,
                             GumQuickCore * core,
                             gboolean require_open,
                             GumQuickResource ** resource,
                             GumSubprocessHandle ** out_handle)
{
  return _gum_quick_resource_unwrap (ctx, val,
      gumjs_get_parent_module (core)->subprocess_class, core, require_open,
      resource, (gpointer *) out_handle);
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
      else
      {
        GumQuickBufferSpan span;
        if (_gum_quick_buffer_span_get (ctx, in_val, JS_GetContextOpaque (ctx),
            &span))
        {
          *out_stdin_bytes = (span.data != NULL && span.size > 0)
              ? g_bytes_new (span.data, span.size)
              : g_bytes_new (NULL, 0);
          _gum_quick_buffer_span_release (ctx, &span);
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
                    GumQuickCore * core,
                    JSValueConst opts_val,
                    GSubprocessLauncher * launcher)
{
  JSValue clear_val, env_val;
  JSPropertyEnum * props = NULL;
  uint32_t prop_count = 0;
  gboolean cleared = FALSE;

  clear_val = JS_GetPropertyStr (ctx, opts_val, "clearEnv");
  if (JS_IsException (clear_val))
    return FALSE;
  if (JS_ToBool (ctx, clear_val) > 0)
  {
    gchar * empty_env[] = { NULL };
    g_subprocess_launcher_set_environ (launcher, empty_env);
    cleared = TRUE;
  }
  JS_FreeValue (ctx, clear_val);

  /* Overlay thread-safe per-VM env overrides unless clearEnv was requested. */
  if (!cleared && core != NULL && core->vm != NULL)
    _gum_quick_vm_apply_env_overrides (core->vm, launcher);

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
                           GumQuickCore * core,
                           const gchar * const * argv,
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

    if (!apply_launcher_env (ctx, core, opts_val, launcher))
      goto fail;
  }
  else if (core != NULL && core->vm != NULL)
  {
    _gum_quick_vm_apply_env_overrides (core->vm, launcher);
  }

  if (core != NULL && core->flushing)
  {
    _gum_quick_throw_literal (ctx, "VM is unloading");
    goto fail;
  }

  if (core != NULL && core->vm != NULL)
  {
    GError * hook_error = NULL;
    if (!_gum_quick_vm_invoke_subprocess_hook (core->vm, launcher, argv,
        &hook_error))
    {
      gum_quick_throw_error (ctx, &hook_error);
      goto fail;
    }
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
  gboolean kill_on_drop = FALSE;
  gchar ** strv = NULL;
  GSubprocessLauncher * launcher = NULL;
  GSubprocessFlags flags = G_SUBPROCESS_FLAGS_NONE;
  GError * error = NULL;
  GSubprocess * proc;
  GumSubprocessHandle * handle;
  JSValue wrapper;

  GUMJS_MAKE_CALL (call);

  if (!_gum_quick_args_parse (args, "A|O?", &argv_val, &opts_val))
    return JS_EXCEPTION;

  if (!JS_IsUndefined (opts_val) && !JS_IsNull (opts_val))
  {
    if (!gum_quick_call_opt_bool (call, opts_val, "killOnDrop", &kill_on_drop))
      return JS_EXCEPTION;
  }

  if (!_gum_quick_js_array_to_strv (ctx, argv_val, core, FALSE,
      "expected non-empty argv array", &strv, NULL))
    return JS_EXCEPTION;

  if (!build_subprocess_launcher (ctx, core, (const gchar * const *) strv,
      opts_val, G_SUBPROCESS_FLAGS_NONE, TRUE, &launcher, &flags, NULL))
  {
    g_strfreev (strv);
    return JS_EXCEPTION;
  }

  proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) strv,
      &error);
  g_object_unref (launcher);
  g_strfreev (strv);
  if (proc == NULL)
    return gum_quick_throw_error (ctx, &error);

  wrapper = JS_NewObjectClass (ctx, parent->subprocess_class);
  if (JS_IsException (wrapper))
  {
    g_subprocess_force_exit (proc);
    g_object_unref (proc);
    return JS_EXCEPTION;
  }

  handle = g_slice_new0 (GumSubprocessHandle);
  handle->proc = proc;
  handle->flags = flags;
  handle->pid = gum_subprocess_parse_pid (proc);
  handle->kill_on_drop = kill_on_drop;

  _gum_quick_resource_new (core, wrapper, handle, &gum_subprocess_resource_ops,
      NULL, GUM_QUICK_RESOURCE_FLAG_NONE);
  return wrapper;
}

/* WHATWG lossy UTF-8 decode for Subprocess.exec text stdout/stderr (invalid
 * byte sequences are replaced with U+FFFD instead of raw corrupted bytes). */
static JSValue
gum_subprocess_decode_utf8_lossy (JSContext * ctx,
                                  const guint8 * data,
                                  gsize len)
{
  GString * out;
  gsize i = 0;
  JSValue res;

  if (len == 0)
    return JS_NewStringLen (ctx, "", 0);

  if (_gum_quick_utf8_validate (data, len, GUM_UTF8_VALIDATE_DEFAULT, NULL))
    return JS_NewStringLen (ctx, (const char *) data, len);

  out = g_string_sized_new (len + 16);
  while (i < len)
  {
    guint8 b0 = data[i];
    if (b0 < 0x80)
    {
      g_string_append_c (out, (gchar) b0);
      i++;
    }
    else if (b0 >= 0xC2 && b0 <= 0xDF && i + 1 < len &&
        (data[i + 1] & 0xC0) == 0x80)
    {
      g_string_append_len (out, (const gchar *) (data + i), 2);
      i += 2;
    }
    else if (b0 >= 0xE0 && b0 <= 0xEF && i + 2 < len &&
        (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80 &&
        !(b0 == 0xE0 && data[i + 1] < 0xA0) &&
        !(b0 == 0xED && data[i + 1] >= 0xA0))
    {
      g_string_append_len (out, (const gchar *) (data + i), 3);
      i += 3;
    }
    else if (b0 >= 0xF0 && b0 <= 0xF4 && i + 3 < len &&
        (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80 &&
        (data[i + 3] & 0xC0) == 0x80 &&
        !(b0 == 0xF0 && data[i + 1] < 0x90) &&
        !(b0 == 0xF4 && data[i + 1] > 0x8F))
    {
      g_string_append_len (out, (const gchar *) (data + i), 4);
      i += 4;
    }
    else
    {
      g_string_append_len (out, "\xEF\xBF\xBD", 3);
      i++;
    }
  }

  res = JS_NewStringLen (ctx, out->str, out->len);
  g_string_free (out, TRUE);
  return res;
}

static JSValue
gum_quick_exec_build (JSContext * ctx,
                      GumQuickCore * core,
                      gpointer user_data)
{
  GumQuickExecData * data = user_data;
  JSValue obj = JS_NewObject (ctx);
  JSValue out_val = JS_UNDEFINED;
  JSValue err_val = JS_UNDEFINED;
  const guint8 * out_ptr = (data->out_pipe.buf != NULL)
      ? data->out_pipe.buf->data : NULL;
  gsize out_len = (data->out_pipe.buf != NULL) ? data->out_pipe.buf->len : 0;
  const guint8 * err_ptr = (data->err_pipe.buf != NULL)
      ? data->err_pipe.buf->data : NULL;
  gsize err_len = (data->err_pipe.buf != NULL) ? data->err_pipe.buf->len : 0;

  (void) core;
  if (JS_IsException (obj))
    return JS_EXCEPTION;

  if (data->binary)
  {
    out_val = JS_NewArrayBufferCopy (ctx, out_ptr, out_len);
    err_val = JS_NewArrayBufferCopy (ctx, err_ptr, err_len);
  }
  else
  {
    out_val = gum_subprocess_decode_utf8_lossy (ctx, out_ptr, out_len);
    err_val = gum_subprocess_decode_utf8_lossy (ctx, err_ptr, err_len);
  }

  if (JS_IsException (out_val) || JS_IsException (err_val) ||
      JS_DefinePropertyValueStr (ctx, obj, "status",
          JS_NewInt32 (ctx, subprocess_exit_code (data->proc)),
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, out_val);
    JS_FreeValue (ctx, err_val);
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }

  if (JS_DefinePropertyValueStr (ctx, obj, "stdout", out_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err_val);
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }
  if (JS_DefinePropertyValueStr (ctx, obj, "stderr", err_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, obj);
    return JS_EXCEPTION;
  }

  return obj;
}

static void
gum_quick_exec_check_done (GumQuickPromise * p)
{
  GumQuickExecData * data = gum_quick_promise_get_user_data (p);

  if (data->settled)
    return;

  if (data->overflow || data->first_error != NULL)
  {
    GError * err = g_steal_pointer (&data->first_error);
    data->settled = TRUE;
    gum_subprocess_kill_proc (data->proc);
    if (err == NULL)
    {
      g_set_error (&err, G_IO_ERROR, G_IO_ERROR_FAILED,
          "subprocess output exceeded maxBuffer (%" G_GSIZE_FORMAT " bytes)",
          data->max_buffer);
    }
    gum_quick_promise_reject_take_error (p, &err);
    return;
  }

  if (!data->wait_done || !data->stdin_done ||
      !data->out_pipe.done || !data->err_pipe.done)
    return;

  data->settled = TRUE;
  {
    GumQuickVm * vm = gum_quick_promise_get_vm (p);
    if (vm != NULL)
    {
      g_autoptr (GumQuickScope) scope = gum_quick_scope_enter (vm);
      if (scope != NULL)
      {
        JSContext * ctx = gum_quick_vm_get_js_context (vm);
        GumQuickCore * core = JS_GetContextOpaque (ctx);
        JSValue val = gum_quick_exec_build (ctx, core, data);
        if (JS_IsException (val))
          gum_quick_promise_reject_js (p, JS_GetException (ctx));
        else
          gum_quick_promise_resolve_js (p, val);
      }
    }
  }
}

static void
gum_quick_exec_on_pipe_read (GObject * source,
                             GAsyncResult * result,
                             gpointer user_data)
{
  GumQuickExecPipe * pipe = user_data;
  GumQuickPromise * p = pipe->promise;
  GumQuickExecData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;
  gssize n = g_input_stream_read_finish (G_INPUT_STREAM (source), result,
      &error);

  if (n < 0)
  {
    if (!data->settled && data->first_error == NULL)
      data->first_error = error;
    else
      g_clear_error (&error);
    pipe->done = TRUE;
    gum_quick_exec_check_done (p);
    gum_quick_promise_unref (p);
    return;
  }

  if (n == 0)
  {
    pipe->done = TRUE;
    gum_quick_exec_check_done (p);
    gum_quick_promise_unref (p);
    return;
  }

  if ((gsize) pipe->buf->len + (gsize) n > data->max_buffer)
  {
    data->overflow = TRUE;
    pipe->done = TRUE;
    g_cancellable_cancel (gum_quick_promise_get_cancellable (p));
    gum_quick_exec_check_done (p);
    gum_quick_promise_unref (p);
    return;
  }

  g_byte_array_append (pipe->buf, pipe->chunk, (guint) n);

  if (data->settled)
  {
    pipe->done = TRUE;
    gum_quick_promise_unref (p);
    return;
  }

  g_input_stream_read_async (pipe->stream, pipe->chunk, sizeof (pipe->chunk),
      G_PRIORITY_DEFAULT, gum_quick_promise_get_cancellable (p),
      gum_quick_exec_on_pipe_read, pipe);
}

static void
gum_quick_exec_on_stdin_written (GObject * source,
                                 GAsyncResult * result,
                                 gpointer user_data)
{
  GumQuickPromise * p = user_data;
  GumQuickExecData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;

  g_output_stream_write_all_finish (G_OUTPUT_STREAM (source), result, NULL,
      &error);
  /* EPIPE / broken pipe is normal if child exited before consuming all stdin. */
  if (error != NULL &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE) &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CLOSED))
  {
    if (!data->settled && data->first_error == NULL)
      data->first_error = error;
    else
      g_clear_error (&error);
  }
  else
  {
    g_clear_error (&error);
  }

  g_output_stream_close (G_OUTPUT_STREAM (source), NULL, NULL);
  data->stdin_done = TRUE;
  gum_quick_exec_check_done (p);
  gum_quick_promise_unref (p);
}

static void
gum_quick_exec_on_wait (GObject * source,
                        GAsyncResult * result,
                        gpointer user_data)
{
  GumQuickPromise * p = user_data;
  GumQuickExecData * data = gum_quick_promise_get_user_data (p);
  GError * error = NULL;

  if (!g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error))
  {
    if (!data->settled && data->first_error == NULL)
      data->first_error = error;
    else
      g_clear_error (&error);
  }

  data->wait_done = TRUE;
  gum_quick_exec_check_done (p);
  gum_quick_promise_unref (p);
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_subprocess_exec)
{
  JSValue argv_val;
  JSValue opts_val = JS_UNDEFINED;
  JSValueConst plain_opts = JS_UNDEFINED;
  gchar ** strv = NULL;
  GSubprocessLauncher * launcher = NULL;
  GBytes * stdin_bytes = NULL;
  gboolean binary = FALSE;
  gsize max_buffer = GUM_SUBPROCESS_DEFAULT_MAX_BUFFER;
  GError * error = NULL;
  GSubprocess * proc;
  GumQuickPromise * p = NULL;
  GumQuickExecData * data;
  JSValue promise;

  GUMJS_MAKE_CALL (call);

  if (!_gum_quick_args_parse (args, "A|v", &argv_val, &opts_val))
    return JS_EXCEPTION;
  if (!gum_quick_call_parse_options (call, opts_val, &plain_opts))
    return JS_EXCEPTION;

  {
    const gchar * enc = NULL;
    if (!gum_quick_call_opt_string (call, plain_opts, "encoding", &enc))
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
        return JS_EXCEPTION;
      }
    }
  }

  if (!JS_IsUndefined (plain_opts) && !JS_IsNull (plain_opts))
  {
    JSValue mb_val = JS_GetPropertyStr (ctx, plain_opts, "maxBuffer");
    if (JS_IsException (mb_val))
      return JS_EXCEPTION;
    if (!JS_IsUndefined (mb_val) && !JS_IsNull (mb_val))
    {
      gsize parsed_mb = 0;
      if (!_gum_quick_size_get (ctx, mb_val, &parsed_mb))
      {
        JS_FreeValue (ctx, mb_val);
        return JS_EXCEPTION;
      }
      max_buffer = parsed_mb;
    }
    JS_FreeValue (ctx, mb_val);
  }

  if (!_gum_quick_js_array_to_strv (ctx, argv_val, core, FALSE,
      "expected non-empty argv array", &strv, NULL))
    return JS_EXCEPTION;

  if (!build_subprocess_launcher (ctx, core, (const gchar * const *) strv,
      plain_opts,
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
    return gum_quick_throw_error (ctx, &error);
  }

  {
    const GumQuickPromiseOptions popts = {
      .flags = GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH,
    };
    promise = gum_quick_call_new_promise (call, &popts, &p);
    if (p == NULL)
    {
      g_subprocess_force_exit (proc);
      g_object_unref (proc);
      g_clear_pointer (&stdin_bytes, g_bytes_unref);
      return promise;
    }
  }

  data = g_slice_new0 (GumQuickExecData);
  data->proc = proc;
  data->binary = binary;
  data->max_buffer = max_buffer;
  data->stdin_bytes = stdin_bytes;
  data->out_pipe.promise = p;
  data->out_pipe.stream = g_subprocess_get_stdout_pipe (proc);
  data->out_pipe.buf = g_byte_array_new ();
  data->err_pipe.promise = p;
  data->err_pipe.stream = g_subprocess_get_stderr_pipe (proc);
  data->err_pipe.buf = g_byte_array_new ();
  gum_quick_promise_set_user_data (p, data, gum_quick_exec_data_free);

  {
    GCancellable * c = gum_quick_promise_get_cancellable (p);

    /* Each active async sub-op holds its own ref on @p; release initial ref after. */
    gum_quick_promise_ref (p);
    g_subprocess_wait_async (proc, c, gum_quick_exec_on_wait, p);

    gum_quick_promise_ref (p);
    g_input_stream_read_async (data->out_pipe.stream, data->out_pipe.chunk,
        sizeof (data->out_pipe.chunk), G_PRIORITY_DEFAULT, c,
        gum_quick_exec_on_pipe_read, &data->out_pipe);

    gum_quick_promise_ref (p);
    g_input_stream_read_async (data->err_pipe.stream, data->err_pipe.chunk,
        sizeof (data->err_pipe.chunk), G_PRIORITY_DEFAULT, c,
        gum_quick_exec_on_pipe_read, &data->err_pipe);

    if (stdin_bytes != NULL)
    {
      gsize in_len = 0;
      gconstpointer in_ptr = g_bytes_get_data (stdin_bytes, &in_len);
      data->stdin_stream = g_subprocess_get_stdin_pipe (proc);
      gum_quick_promise_ref (p);
      g_output_stream_write_all_async (data->stdin_stream,
          in_ptr != NULL ? in_ptr : "", in_len, G_PRIORITY_DEFAULT, c,
          gum_quick_exec_on_stdin_written, p);
    }
    else
    {
      data->stdin_done = TRUE;
    }

    gum_quick_promise_unref (p);
  }

  return promise;
}

static void
gum_quick_exec_data_free (gpointer ptr)
{
  GumQuickExecData * data = ptr;

  if (data->proc != NULL)
    gum_subprocess_kill_proc (data->proc);
  g_clear_error (&data->first_error);
  g_clear_pointer (&data->stdin_bytes, g_bytes_unref);
  g_clear_pointer (&data->out_pipe.buf, g_byte_array_unref);
  g_clear_pointer (&data->err_pipe.buf, g_byte_array_unref);
  g_clear_object (&data->proc);
  g_slice_free (GumQuickExecData, data);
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
  GumQuickResource * self = NULL;
  GumSubprocessHandle * h = NULL;
  JSValue wrapper;

  if (!gum_subprocess_resource_get (ctx, this_val, core, TRUE, &self, &h))
    return JS_EXCEPTION;

  if ((h->flags & required_flag) == 0)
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
        g_subprocess_get_stdin_pipe (h->proc), self);
  }
  else
  {
    GInputStream * pipe = is_stderr
        ? g_subprocess_get_stderr_pipe (h->proc)
        : g_subprocess_get_stdout_pipe (h->proc);
    wrapper = _gum_quick_stream_wrap_input (core, pipe, self);
  }

  if (JS_IsException (wrapper) || JS_IsNull (wrapper))
    return wrapper;

  /* On frozen/non-extensible @this_val, skip caching instead of closing the pipe. */
  if (cache_atom != JS_ATOM_NULL)
  {
    int rc = JS_DefinePropertyValue (ctx, this_val, cache_atom,
        JS_DupValue (ctx, wrapper), 0);
    if (rc < 0 && JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
  }

  return wrapper;
}

GUMJS_DEFINE_GETTER (gumjs_subprocess_get_pid)
{
  GumSubprocessHandle * h = NULL;
  if (!gum_subprocess_resource_get (ctx, this_val, core, FALSE, NULL, &h))
    return JS_EXCEPTION;
  return (h->pid > 0) ? JS_NewInt32 (ctx, h->pid) : JS_NULL;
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
  GumSubprocessHandle * h = NULL;
  if (!gum_subprocess_resource_get (ctx, this_val, core, FALSE, NULL, &h))
    return JS_EXCEPTION;
  gum_subprocess_handle_kill (h);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_subprocess_close)
{
  GumQuickResource * self = NULL;
  if (!gum_subprocess_resource_get (ctx, this_val, core, FALSE, &self, NULL))
    return JS_EXCEPTION;
  gum_quick_resource_close_sync (self, NULL);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_subprocess_wait)
{
  GumQuickResource * self = NULL;
  GumSubprocessHandle * h = NULL;
  JSValue opts_val = JS_UNDEFINED;
  GCancellable * cancellable = NULL;
  gpointer gio_data = NULL;
  JSValue promise;

  GUMJS_MAKE_CALL (call);

  if (!gum_subprocess_resource_get (ctx, this_val, core, TRUE, &self, &h))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "|v", &opts_val))
    return JS_EXCEPTION;

  {
    const GumQuickPromiseOptions popts = {
      .resource = self,
      .js_options = &opts_val,
    };
    promise = gum_quick_call_new_gio_promise (call, &popts,
        gum_quick_wait_finish, NULL, NULL, NULL, &cancellable, &gio_data);
    if (gio_data == NULL)
      return promise;
  }

  g_subprocess_wait_async (h->proc, cancellable,
      gum_quick_promise_gio_callback, gio_data);
  return promise;
}

static JSValue
gum_quick_wait_finish (GumQuickPromise * promise,
                       JSContext * ctx,
                       GObject * source,
                       GAsyncResult * result,
                       gpointer op_data)
{
  GError * error = NULL;

  (void) promise;
  (void) op_data;
  if (!g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error))
    return gum_quick_throw_error (ctx, &error);

  return JS_NewInt32 (ctx, subprocess_exit_code (G_SUBPROCESS (source)));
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
    return gum_quick_throw_error (ctx, &error);

  arr = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) argvp, argcp);
  g_strfreev (argvp);
  return arr;
}
