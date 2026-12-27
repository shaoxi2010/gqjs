/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickglib.h"

#include "gumquickmacros.h"

#include <math.h>
#include <string.h>

#ifdef G_OS_UNIX
# include <glib-unix.h>
# include <signal.h>
#endif

typedef struct _GumQuickSignalWatcher GumQuickSignalWatcher;

struct _GumQuickSignalWatcher
{
  gint ref_count;
  GumQuickGlib * parent;
  GSource * source;
  JSValue callback;
  gint cancelled;
};

GUMJS_DECLARE_FUNCTION (gumjs_process_on_signal)
GUMJS_DECLARE_FINALIZER (gumjs_signal_watcher_finalize)
GUMJS_DECLARE_GETTER (gumjs_signal_watcher_get_is_cancelled)
GUMJS_DECLARE_FUNCTION (gumjs_signal_watcher_cancel)

static const JSClassDef gumjs_signal_watcher_def =
{
  .class_name = "SignalWatcher",
  .finalizer = gumjs_signal_watcher_finalize,
};

static const JSCFunctionListEntry gumjs_signal_watcher_entries[] =
{
  JS_CGETSET_DEF ("isCancelled", gumjs_signal_watcher_get_is_cancelled, NULL),
  JS_CFUNC_DEF ("cancel", 0, gumjs_signal_watcher_cancel),
};

static GumQuickGlib *
gumjs_get_glib_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "glib");
}

static GumQuickSignalWatcher *
gum_quick_signal_watcher_ref (GumQuickSignalWatcher * w)
{
  g_atomic_int_inc (&w->ref_count);
  return w;
}

static void
gum_quick_signal_watcher_unref (GumQuickSignalWatcher * w)
{
  if (g_atomic_int_dec_and_test (&w->ref_count))
    g_free (w);
}

static void
gum_quick_signal_watcher_cancel_internal (GumQuickSignalWatcher * w)
{
  GumQuickGlib * parent;
  JSContext * ctx;

  if (!g_atomic_int_compare_and_exchange (&w->cancelled, FALSE, TRUE))
    return;

  gum_quick_signal_watcher_ref (w);
  parent = w->parent;
  w->parent = NULL;

  if (parent != NULL)
  {
    ctx = parent->core->ctx;
    if (!JS_IsNull (w->callback))
    {
      JS_FreeValue (ctx, w->callback);
      w->callback = JS_NULL;
    }
  }

  if (w->source != NULL)
  {
    GSource * s = g_steal_pointer (&w->source);
    g_source_destroy (s);
    g_source_unref (s);
  }

  if (parent != NULL && parent->signal_sources != NULL &&
      g_hash_table_remove (parent->signal_sources, w))
  {
    gum_quick_signal_watcher_unref (w);
  }

  gum_quick_signal_watcher_unref (w);
}

void
_gum_quick_signal_init (GumQuickGlib * self,
                        JSValue process_obj,
                        GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto;

  self->signal_sources = g_hash_table_new (NULL, NULL);

  _gum_quick_create_class (ctx, &gumjs_signal_watcher_def, core,
      &self->signal_watcher_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_signal_watcher_entries,
      G_N_ELEMENTS (gumjs_signal_watcher_entries));

  JS_DefinePropertyValueStr (ctx, process_obj, "onSignal",
      JS_NewCFunction (ctx, gumjs_process_on_signal, "onSignal", 2),
      JS_PROP_C_W_E);
}

void
_gum_quick_signal_flush (GumQuickGlib * self)
{
  if (self->signal_sources == NULL)
    return;

  GList * list = g_hash_table_get_keys (self->signal_sources);
  for (GList * cur = list; cur != NULL; cur = cur->next)
    gum_quick_signal_watcher_cancel_internal (cur->data);
  g_list_free (list);
}

void
_gum_quick_signal_finalize (GumQuickGlib * self)
{
  g_clear_pointer (&self->signal_sources, g_hash_table_unref);
}

gboolean
_gum_quick_signal_has_pending_activity (GumQuickGlib * self)
{
  return self->signal_sources != NULL &&
      g_hash_table_size (self->signal_sources) > 0;
}

#ifdef G_OS_UNIX
static gboolean
parse_unix_signal (JSContext * ctx,
                   JSValueConst val,
                   gint * out_signum)
{
  gint signum = 0;

  if (JS_IsString (val))
  {
    const char * name = JS_ToCString (ctx, val);
    if (name == NULL)
      return FALSE;

    if (strcmp (name, "SIGHUP") == 0)
      signum = SIGHUP;
    else if (strcmp (name, "SIGINT") == 0)
      signum = SIGINT;
    else if (strcmp (name, "SIGTERM") == 0)
      signum = SIGTERM;
    else if (strcmp (name, "SIGUSR1") == 0)
      signum = SIGUSR1;
    else if (strcmp (name, "SIGUSR2") == 0)
      signum = SIGUSR2;
#ifdef SIGWINCH
    else if (strcmp (name, "SIGWINCH") == 0)
      signum = SIGWINCH;
#endif

    JS_FreeCString (ctx, name);
  }
  else if (JS_IsNumber (val))
  {
    double d = 0.0;
    if (JS_ToFloat64 (ctx, &d, val) != 0)
      return FALSE;
    if (!isfinite (d) || floor (d) != d || d < 1.0 || d > (double) G_MAXINT)
    {
      _gum_quick_throw_literal (ctx, "unsupported signal");
      return FALSE;
    }
    signum = (gint) d;
  }
  else
  {
    _gum_quick_throw_literal (ctx, "expected a signal name or number");
    return FALSE;
  }

  switch (signum)
  {
    case SIGHUP:
    case SIGINT:
    case SIGTERM:
    case SIGUSR1:
    case SIGUSR2:
#ifdef SIGWINCH
    case SIGWINCH:
#endif
      *out_signum = signum;
      return TRUE;
    default:
      _gum_quick_throw_literal (ctx, "unsupported signal");
      return FALSE;
  }
}

static gboolean
on_unix_signal_dispatch (gpointer user_data)
{
  GumQuickSignalWatcher * w = gum_quick_signal_watcher_ref (user_data);
  GumQuickGlib * parent;
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickScope scope;
  JSValue cb, res;
  gboolean keep = TRUE;

  if (g_atomic_int_get (&w->cancelled) || (parent = w->parent) == NULL)
  {
    gum_quick_signal_watcher_unref (w);
    return G_SOURCE_REMOVE;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);

  if (g_atomic_int_get (&w->cancelled) || w->parent == NULL ||
      JS_IsNull (w->callback))
  {
    _gum_quick_scope_leave (&scope);
    gum_quick_signal_watcher_unref (w);
    return G_SOURCE_REMOVE;
  }

  ctx = core->ctx;
  cb = JS_DupValue (ctx, w->callback);
  res = _gum_quick_scope_call (&scope, cb, JS_UNDEFINED, 0, NULL);
  JS_FreeValue (ctx, cb);

  if (!JS_IsException (res))
  {
    if (JS_IsBool (res) && !JS_ToBool (ctx, res))
      keep = FALSE;
    JS_FreeValue (ctx, res);
  }

  if (g_atomic_int_get (&w->cancelled))
    keep = FALSE;
  else if (!keep)
    gum_quick_signal_watcher_cancel_internal (w);

  _gum_quick_scope_leave (&scope);
  gum_quick_signal_watcher_unref (w);
  return keep ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}
#endif

GUMJS_DEFINE_FUNCTION (gumjs_process_on_signal)
{
#ifdef G_OS_UNIX
  GumQuickGlib * parent = gumjs_get_glib_module (core);
  JSValue sig_val, callback;
  gint signum = 0;
  GSource * source;
  GumQuickSignalWatcher * w;
  JSValue wrapper;

  if (!_gum_quick_args_parse (args, "vF", &sig_val, &callback))
    return JS_EXCEPTION;

  if (!parse_unix_signal (ctx, sig_val, &signum))
    return JS_EXCEPTION;

  source = g_unix_signal_source_new (signum);
  if (source == NULL)
    return _gum_quick_throw_literal (ctx, "unsupported signal");

  wrapper = JS_NewObjectClass (ctx, parent->signal_watcher_class);
  if (JS_IsException (wrapper))
  {
    g_source_unref (source);
    return JS_EXCEPTION;
  }

  w = g_new0 (GumQuickSignalWatcher, 1);
  /* Refs: parent->signal_sources, JS wrapper, and GSource destroy notify. */
  w->ref_count = 3;
  w->parent = parent;
  w->source = source;
  w->callback = JS_DupValue (ctx, callback);

  g_source_set_callback (source, on_unix_signal_dispatch, w,
      (GDestroyNotify) gum_quick_signal_watcher_unref);
  g_source_attach (source,
      core->js_context);

  g_hash_table_add (parent->signal_sources, w);
  JS_SetOpaque (wrapper, w);
  return wrapper;
#else
  return _gum_quick_throw_literal (ctx, "Process.onSignal requires UNIX");
#endif
}

GUMJS_DEFINE_FINALIZER (gumjs_signal_watcher_finalize)
{
  GumQuickSignalWatcher * w = JS_GetOpaque (val, JS_GetClassID (val));
  if (w != NULL)
    gum_quick_signal_watcher_unref (w);
}

GUMJS_DEFINE_GETTER (gumjs_signal_watcher_get_is_cancelled)
{
  GumQuickGlib * parent = gumjs_get_glib_module (core);
  GumQuickSignalWatcher * w;

  if (!_gum_quick_unwrap (ctx, this_val, parent->signal_watcher_class, core,
      (gpointer *) &w))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_atomic_int_get (&w->cancelled));
}

GUMJS_DEFINE_FUNCTION (gumjs_signal_watcher_cancel)
{
  GumQuickGlib * parent = gumjs_get_glib_module (core);
  GumQuickSignalWatcher * w;

  if (!_gum_quick_unwrap (ctx, this_val, parent->signal_watcher_class, core,
      (gpointer *) &w))
    return JS_EXCEPTION;

  gum_quick_signal_watcher_cancel_internal (w);
  return JS_UNDEFINED;
}
