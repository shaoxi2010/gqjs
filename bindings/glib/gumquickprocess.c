/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <errno.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
# include <sys/syscall.h>
#endif

GUMJS_DECLARE_FUNCTION (gumjs_process_get_pid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_tid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_uid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_euid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_gid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_egid)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_cwd)
GUMJS_DECLARE_FUNCTION (gumjs_process_chdir)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_name)
GUMJS_DECLARE_FUNCTION (gumjs_process_set_name)
GUMJS_DECLARE_FUNCTION (gumjs_process_getenv)
GUMJS_DECLARE_FUNCTION (gumjs_process_setenv)
GUMJS_DECLARE_FUNCTION (gumjs_process_unsetenv)
GUMJS_DECLARE_FUNCTION (gumjs_process_listenv)
GUMJS_DECLARE_FUNCTION (gumjs_process_sd_notify)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_args)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_script_path)
GUMJS_DECLARE_FUNCTION (gumjs_process_exit)
GUMJS_DECLARE_FUNCTION (gumjs_process_set_exit_code)
GUMJS_DECLARE_FUNCTION (gumjs_process_get_exit_code)
GUMJS_DECLARE_FUNCTION (gumjs_process_is_tty)

static const JSCFunctionListEntry gumjs_process_entries[] =
{
  JS_CFUNC_DEF ("getPid", 0, gumjs_process_get_pid),
  JS_CFUNC_DEF ("getTid", 0, gumjs_process_get_tid),
  JS_CFUNC_DEF ("getUid", 0, gumjs_process_get_uid),
  JS_CFUNC_DEF ("getEuid", 0, gumjs_process_get_euid),
  JS_CFUNC_DEF ("getGid", 0, gumjs_process_get_gid),
  JS_CFUNC_DEF ("getEgid", 0, gumjs_process_get_egid),
  JS_CFUNC_DEF ("getCwd", 0, gumjs_process_get_cwd),
  JS_CFUNC_DEF ("chdir", 1, gumjs_process_chdir),
  JS_CFUNC_DEF ("getName", 0, gumjs_process_get_name),
  JS_CFUNC_DEF ("setName", 1, gumjs_process_set_name),
  JS_CFUNC_DEF ("getenv", 1, gumjs_process_getenv),
  JS_CFUNC_DEF ("setenv", 2, gumjs_process_setenv),
  JS_CFUNC_DEF ("unsetenv", 1, gumjs_process_unsetenv),
  JS_CFUNC_DEF ("listenv", 0, gumjs_process_listenv),
  JS_CFUNC_DEF ("sdNotify", 1, gumjs_process_sd_notify),
  JS_CFUNC_DEF ("getArgs", 0, gumjs_process_get_args),
  JS_CFUNC_DEF ("getScriptPath", 0, gumjs_process_get_script_path),
  JS_CFUNC_DEF ("exit", 1, gumjs_process_exit),
  JS_CFUNC_DEF ("setExitCode", 1, gumjs_process_set_exit_code),
  JS_CFUNC_DEF ("getExitCode", 0, gumjs_process_get_exit_code),
  JS_CFUNC_DEF ("isTty", 1, gumjs_process_is_tty),
};

void
_gum_quick_process_init (GumQuickGlib * self,
                         JSValue ns,
                         GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue process_obj = _gum_quick_define_namespace (ctx, ns, "Process",
      gumjs_process_entries, G_N_ELEMENTS (gumjs_process_entries));

  _gum_quick_signal_init (self, process_obj, core);
  JS_FreeValue (ctx, process_obj);
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_pid)
{
  return JS_NewUint32 (ctx, (guint32) getpid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_tid)
{
#ifdef __linux__
  return JS_NewInt64 (ctx, (int64_t) syscall (SYS_gettid));
#else
  return JS_NewInt64 (ctx, (int64_t) (gsize) g_thread_self ());
#endif
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_uid)
{
  return JS_NewUint32 (ctx, (guint32) getuid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_euid)
{
  return JS_NewUint32 (ctx, (guint32) geteuid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_gid)
{
  return JS_NewUint32 (ctx, (guint32) getgid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_egid)
{
  return JS_NewUint32 (ctx, (guint32) getegid ());
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_cwd)
{
  gchar * dir = g_get_current_dir ();
  JSValue res = (dir != NULL) ? JS_NewString (ctx, dir) : JS_NULL;
  g_free (dir);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_chdir)
{
  const gchar * path;
  if (!_gum_quick_args_parse (args, "s", &path))
    return JS_EXCEPTION;
  if (g_chdir (path) != 0)
  {
    int saved = errno;
    return _gum_quick_throw_errno (ctx, saved, "chdir '%s' failed: %s", path,
        g_strerror (saved));
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_name)
{
  const gchar * name = g_get_prgname ();
  return (name != NULL) ? JS_NewString (ctx, name) : JS_NULL;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_set_name)
{
  const gchar * name;
  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;
  g_set_prgname (name);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_getenv)
{
  const gchar * name, * val;
  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;
  val = g_getenv (name);
  return (val != NULL) ? JS_NewString (ctx, val) : JS_NULL;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_setenv)
{
  const gchar * name, * val;
  gboolean overwrite = TRUE;
  if (!_gum_quick_args_parse (args, "ss|t", &name, &val, &overwrite))
    return JS_EXCEPTION;
  if (name[0] == '\0' || strchr (name, '=') != NULL)
    return _gum_quick_throw_literal (ctx, "invalid environment variable name");
  return JS_NewBool (ctx, g_setenv (name, val, overwrite));
}

GUMJS_DEFINE_FUNCTION (gumjs_process_unsetenv)
{
  const gchar * name;
  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;
  if (name[0] == '\0' || strchr (name, '=') != NULL)
    return _gum_quick_throw_literal (ctx, "invalid environment variable name");
  g_unsetenv (name);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_listenv)
{
  gchar ** env = g_listenv ();
  JSValue arr = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) env, -1);
  g_strfreev (env);
  return arr;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_sd_notify)
{
  const gchar * state, * sock_path;
  GSocket * sock;
  GSocketAddress * addr;
  GError * error = NULL;
  gssize sent;

  if (!_gum_quick_args_parse (args, "s", &state))
    return JS_EXCEPTION;

  sock_path = g_getenv ("NOTIFY_SOCKET");
  if (sock_path == NULL || (sock_path[0] != '/' && sock_path[0] != '@') ||
      sock_path[1] == '\0')
    return JS_FALSE;

  sock = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_DATAGRAM,
      G_SOCKET_PROTOCOL_DEFAULT, &error);
  if (sock == NULL)
    return _gum_quick_throw_error (ctx, &error);

  addr = (sock_path[0] == '@')
      ? g_unix_socket_address_new_with_type (sock_path + 1,
          (gint) strlen (sock_path + 1), G_UNIX_SOCKET_ADDRESS_ABSTRACT)
      : g_unix_socket_address_new (sock_path);

  sent = g_socket_send_to (sock, addr, state, strlen (state), NULL, &error);
  g_object_unref (addr);
  g_object_unref (sock);

  if (sent < 0)
    return _gum_quick_throw_error (ctx, &error);

  return JS_TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_args)
{
  gchar ** argv = _gum_quick_vm_dup_args (core->vm);
  JSValue arr = _gum_quick_strv_to_js_array (ctx,
      (const gchar * const *) argv, -1);
  g_strfreev (argv);
  return arr;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_script_path)
{
  gchar * path = _gum_quick_vm_dup_script_path (core->vm);
  JSValue res = (path != NULL) ? JS_NewString (ctx, path) : JS_NULL;
  g_free (path);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_exit)
{
  gint code;
  JSValue err;

  if (args->count == 0 || JS_IsUndefined (args->elements[0]))
  {
    code = gum_quick_vm_get_exit_code (core->vm, NULL);
  }
  else
  {
    if (!_gum_quick_args_parse (args, "i", &code))
      return JS_EXCEPTION;
  }

  /* Host-safe exit: never calls libc exit(); stops only this VM cleanly. */
  _gum_quick_vm_request_exit (core->vm, code);

  err = _gum_quick_error_new (ctx, "process exited", core);
  if (JS_IsException (err))
    return JS_EXCEPTION;
  JS_SetUncatchableError (ctx, err);
  return JS_Throw (ctx, err);
}

GUMJS_DEFINE_FUNCTION (gumjs_process_set_exit_code)
{
  gint code;
  if (!_gum_quick_args_parse (args, "i", &code))
    return JS_EXCEPTION;
  _gum_quick_vm_set_exit_code (core->vm, code);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_process_get_exit_code)
{
  return JS_NewInt32 (ctx, gum_quick_vm_get_exit_code (core->vm, NULL));
}

GUMJS_DEFINE_FUNCTION (gumjs_process_is_tty)
{
  gint fd;
  if (!_gum_quick_args_parse (args, "i", &fd))
    return JS_EXCEPTION;
  if (fd < 0)
    return JS_FALSE;
  return JS_NewBool (ctx, isatty (fd) != 0);
}
