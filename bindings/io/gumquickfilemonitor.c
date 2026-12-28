/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickfilemonitor.h"

#include "gumquickmacros.h"

#include <gio/gio.h>

typedef struct _GumQuickFileMonitor GumQuickFileMonitor;

struct _GumQuickFileMonitor
{
  gint ref_count;
  GumQuickFileMonitorModule * parent;
  GFileMonitor * monitor;
  gulong handler_id;
  JSValue callback;
  gint cancelled;
};

GUMJS_DECLARE_FUNCTION (gumjs_watch_file)
GUMJS_DECLARE_FINALIZER (gumjs_file_monitor_finalize)
GUMJS_DECLARE_GETTER (gumjs_file_monitor_get_is_cancelled)
GUMJS_DECLARE_FUNCTION (gumjs_file_monitor_cancel)
GUMJS_DECLARE_FUNCTION (gumjs_file_monitor_set_rate_limit)

static GumQuickFileMonitor * gum_quick_file_monitor_ref (
    GumQuickFileMonitor * mon);
static void gum_quick_file_monitor_unref (GumQuickFileMonitor * mon);
static void gum_quick_file_monitor_unref_closure (gpointer data,
    GClosure * closure);
static void gum_quick_file_monitor_cancel_internal (GumQuickFileMonitor * mon);

static const JSClassDef gumjs_file_monitor_def =
{
  .class_name = "FileMonitor",
  .finalizer = gumjs_file_monitor_finalize,
};

static const JSCFunctionListEntry gumjs_file_monitor_entries[] =
{
  JS_CGETSET_DEF ("isCancelled", gumjs_file_monitor_get_is_cancelled, NULL),
  JS_CFUNC_DEF ("cancel", 0, gumjs_file_monitor_cancel),
  JS_CFUNC_DEF ("setRateLimit", 1, gumjs_file_monitor_set_rate_limit),
};

void
_gum_quick_file_monitor_init (GumQuickFileMonitorModule * self,
                              JSValue ns,
                              GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue fs_obj, proto;

  self->core = core;
  self->monitors = g_hash_table_new (NULL, NULL);
  _gum_quick_core_store_module_data (core, "file_monitor", self);

  _gum_quick_create_class (ctx, &gumjs_file_monitor_def, core,
      &self->monitor_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_file_monitor_entries,
      G_N_ELEMENTS (gumjs_file_monitor_entries));

  fs_obj = JS_GetPropertyStr (ctx, ns, "Fs");
  g_assert (JS_IsObject (fs_obj));
  JS_DefinePropertyValueStr (ctx, fs_obj, "watch",
      JS_NewCFunction (ctx, gumjs_watch_file, "watch", 2), JS_PROP_C_W_E);
  JS_FreeValue (ctx, fs_obj);
}

void
_gum_quick_file_monitor_flush (GumQuickFileMonitorModule * self)
{
  if (self->monitors == NULL)
    return;

  GList * list = g_hash_table_get_values (self->monitors);
  for (GList * cur = list; cur != NULL; cur = cur->next)
    gum_quick_file_monitor_cancel_internal ((GumQuickFileMonitor *) cur->data);
  g_list_free (list);
}

void
_gum_quick_file_monitor_dispose (GumQuickFileMonitorModule * self)
{
  _gum_quick_file_monitor_flush (self);
}

void
_gum_quick_file_monitor_finalize (GumQuickFileMonitorModule * self)
{
  g_clear_pointer (&self->monitors, g_hash_table_unref);
}

gboolean
_gum_quick_file_monitor_has_pending_activity (GumQuickFileMonitorModule * self)
{
  return self->monitors != NULL && g_hash_table_size (self->monitors) > 0;
}

static GumQuickFileMonitorModule *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "file_monitor");
}

static const gchar *
file_monitor_event_name (GFileMonitorEvent ev)
{
  switch (ev)
  {
    case G_FILE_MONITOR_EVENT_CHANGED:           return "changed";
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT: return "changes-done-hint";
    case G_FILE_MONITOR_EVENT_DELETED:           return "deleted";
    case G_FILE_MONITOR_EVENT_CREATED:           return "created";
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED: return "attribute-changed";
    case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:       return "pre-unmount";
    case G_FILE_MONITOR_EVENT_UNMOUNTED:         return "unmounted";
    case G_FILE_MONITOR_EVENT_MOVED:             return "moved";
    case G_FILE_MONITOR_EVENT_RENAMED:           return "renamed";
    case G_FILE_MONITOR_EVENT_MOVED_IN:          return "moved-in";
    case G_FILE_MONITOR_EVENT_MOVED_OUT:         return "moved-out";
    default:                                     return "unknown";
  }
}

static GumQuickFileMonitor *
gum_quick_file_monitor_ref (GumQuickFileMonitor * mon)
{
  g_atomic_int_inc (&mon->ref_count);
  return mon;
}

static void
gum_quick_file_monitor_unref (GumQuickFileMonitor * mon)
{
  if (!g_atomic_int_dec_and_test (&mon->ref_count))
    return;
  g_clear_object (&mon->monitor);
  g_free (mon);
}

static void
gum_quick_file_monitor_unref_closure (gpointer data,
                                      GClosure * closure)
{
  (void) closure;
  gum_quick_file_monitor_unref ((GumQuickFileMonitor *) data);
}

static void
gum_quick_file_monitor_cancel_internal (GumQuickFileMonitor * mon)
{
  GumQuickFileMonitorModule * parent;
  JSContext * ctx;

  gum_quick_file_monitor_ref (mon);

  if (!g_atomic_int_compare_and_exchange (&mon->cancelled, FALSE, TRUE))
  {
    gum_quick_file_monitor_unref (mon);
    return;
  }

  parent = mon->parent;
  ctx = parent->core->ctx;

  if (mon->handler_id != 0 && mon->monitor != NULL)
  {
    g_signal_handler_disconnect (mon->monitor, mon->handler_id);
    mon->handler_id = 0;
  }
  if (mon->monitor != NULL)
  {
    g_file_monitor_cancel (mon->monitor);
    g_clear_object (&mon->monitor);
  }

  if (!JS_IsNull (mon->callback))
  {
    JS_FreeValue (ctx, mon->callback);
    mon->callback = JS_NULL;
  }

  if (parent->monitors != NULL && g_hash_table_remove (parent->monitors, mon))
    gum_quick_file_monitor_unref (mon);

  gum_quick_file_monitor_unref (mon);
}

static void
on_file_monitor_changed (GFileMonitor * monitor,
                         GFile * file,
                         GFile * other_file,
                         GFileMonitorEvent event_type,
                         gpointer user_data)
{
  GumQuickFileMonitor * mon = gum_quick_file_monitor_ref (user_data);
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickScope scope;
  gchar * path, * other_path;
  JSValue argv[3];

  (void) monitor;
  if (g_atomic_int_get (&mon->cancelled))
  {
    gum_quick_file_monitor_unref (mon);
    return;
  }

  core = mon->parent->core;
  ctx = core->ctx;

  _gum_quick_scope_enter (&scope, core);

  if (!g_atomic_int_get (&mon->cancelled) && !JS_IsNull (mon->callback))
  {
    JSValue cb = JS_DupValue (ctx, mon->callback);
    path = (file != NULL) ? g_file_get_path (file) : NULL;
    other_path = (other_file != NULL) ? g_file_get_path (other_file) : NULL;

    argv[0] = JS_NewString (ctx, file_monitor_event_name (event_type));
    argv[1] = (path != NULL) ? JS_NewString (ctx, path) : JS_NULL;
    argv[2] = (other_path != NULL) ? JS_NewString (ctx, other_path) : JS_NULL;

    g_free (path);
    g_free (other_path);

    _gum_quick_scope_call_void (&scope, cb, JS_UNDEFINED, 3, argv);

    JS_FreeValue (ctx, argv[2]);
    JS_FreeValue (ctx, argv[1]);
    JS_FreeValue (ctx, argv[0]);
    JS_FreeValue (ctx, cb);
  }

  _gum_quick_scope_leave (&scope);
  gum_quick_file_monitor_unref (mon);
}

GUMJS_DEFINE_FUNCTION (gumjs_watch_file)
{
  GumQuickFileMonitorModule * parent = gumjs_get_parent_module (core);
  const gchar * path;
  JSValue callback;
  JSValue opts_val = JS_NULL;
  GFileMonitorFlags mon_flags = G_FILE_MONITOR_NONE;
  gboolean watch_moves = TRUE;
  gboolean watch_hard_links = FALSE;
  gboolean watch_mounts = FALSE;
  gboolean has_rate_limit = FALSE;
  gint rate_limit = 0;
  GMainContext * js_ctx;
  GFile * file;
  GFileMonitor * monitor;
  GError * error = NULL;
  GumQuickFileMonitor * mon;
  JSValue wrapper;

  if (!_gum_quick_args_parse (args, "sF|O?", &path, &callback, &opts_val))
    return JS_EXCEPTION;

  if (!_gum_quick_opt_bool (ctx, opts_val, "watchMoves", &watch_moves) ||
      !_gum_quick_opt_bool (ctx, opts_val, "watchHardLinks",
          &watch_hard_links) ||
      !_gum_quick_opt_bool (ctx, opts_val, "watchMounts", &watch_mounts) ||
      !_gum_quick_opt_int (ctx, opts_val, "rateLimit", &rate_limit,
          &has_rate_limit))
    return JS_EXCEPTION;

  if (has_rate_limit && rate_limit < 0)
    return _gum_quick_throw_literal (ctx,
        "options.rateLimit must be non-negative");

  if (watch_moves)
    mon_flags |= G_FILE_MONITOR_WATCH_MOVES;
  if (watch_hard_links)
    mon_flags |= G_FILE_MONITOR_WATCH_HARD_LINKS;
  if (watch_mounts)
    mon_flags |= G_FILE_MONITOR_WATCH_MOUNTS;

  js_ctx = core->js_context;
  g_main_context_push_thread_default (js_ctx);
  file = g_file_new_for_path (path);
  monitor = g_file_monitor (file, mon_flags, NULL, &error);
  g_object_unref (file);
  g_main_context_pop_thread_default (js_ctx);

  if (monitor == NULL)
    return _gum_quick_throw_error (ctx, &error);

  if (has_rate_limit)
    g_file_monitor_set_rate_limit (monitor, rate_limit);

  wrapper = JS_NewObjectClass (ctx, parent->monitor_class);
  if (JS_IsException (wrapper))
  {
    g_file_monitor_cancel (monitor);
    g_object_unref (monitor);
    return JS_EXCEPTION;
  }

  /* Refs: parent->monitors, JS wrapper, and the GLib signal closure. */
  mon = g_new0 (GumQuickFileMonitor, 1);
  mon->ref_count = 2;
  mon->parent = parent;
  mon->monitor = monitor;
  mon->callback = JS_DupValue (ctx, callback);
  mon->cancelled = FALSE;
  mon->handler_id = g_signal_connect_data (monitor, "changed",
      G_CALLBACK (on_file_monitor_changed), gum_quick_file_monitor_ref (mon),
      gum_quick_file_monitor_unref_closure, 0);

  g_hash_table_insert (parent->monitors, mon, mon);

  JS_SetOpaque (wrapper, mon);
  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_file_monitor_finalize)
{
  GumQuickFileMonitor * mon = JS_GetOpaque (val,
      gumjs_get_parent_module (core)->monitor_class);
  if (mon != NULL)
    gum_quick_file_monitor_unref (mon);
}

GUMJS_DEFINE_GETTER (gumjs_file_monitor_get_is_cancelled)
{
  GumQuickFileMonitor * mon;
  if (!_gum_quick_unwrap (ctx, this_val,
      gumjs_get_parent_module (core)->monitor_class, core,
      (gpointer *) &mon))
    return JS_EXCEPTION;
  return JS_NewBool (ctx, g_atomic_int_get (&mon->cancelled));
}

GUMJS_DEFINE_FUNCTION (gumjs_file_monitor_cancel)
{
  GumQuickFileMonitor * mon;
  if (!_gum_quick_unwrap (ctx, this_val,
      gumjs_get_parent_module (core)->monitor_class, core,
      (gpointer *) &mon))
    return JS_EXCEPTION;
  gum_quick_file_monitor_cancel_internal (mon);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_file_monitor_set_rate_limit)
{
  GumQuickFileMonitor * mon;
  gint limit_ms;

  if (!_gum_quick_unwrap (ctx, this_val,
      gumjs_get_parent_module (core)->monitor_class, core,
      (gpointer *) &mon))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "i", &limit_ms))
    return JS_EXCEPTION;
  if (limit_ms < 0)
    return _gum_quick_throw_literal (ctx, "rateLimit must be non-negative");
  if (!g_atomic_int_get (&mon->cancelled) && mon->monitor != NULL)
    g_file_monitor_set_rate_limit (mon->monitor, limit_ms);
  return JS_UNDEFINED;
}
