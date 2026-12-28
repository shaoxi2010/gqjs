/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — Unix signal watcher bindings (Os.Unix.onSignal)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickos.h"

#include "gumquickmacros.h"

#include <math.h>
#include <string.h>

#ifdef G_OS_UNIX
# include <glib-unix.h>
# include <signal.h>
#endif

typedef struct _GumQuickSignalWatcher GumQuickSignalWatcher;

struct _GumQuickSignalSlot
{
  GumQuickOs * parent;
  gint index;
  gint signum;
  GSource * source;
  GPtrArray * watchers;
};

struct _GumQuickSignalWatcher
{
  gint ref_count;
  GumQuickOs * parent;
  gint slot_index;
  JSValue callback;
  gint cancelled;
};

GUMJS_DECLARE_FUNCTION (gumjs_unix_on_signal)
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

static gint
gum_quick_signal_to_slot_index (gint signum)
{
#ifdef G_OS_UNIX
  switch (signum)
  {
    case SIGHUP:   return 0;
    case SIGINT:   return 1;
    case SIGTERM:  return 2;
    case SIGUSR1:  return 3;
    case SIGUSR2:  return 4;
# ifdef SIGWINCH
    case SIGWINCH: return 5;
# endif
    default:       return -1;
  }
#else
  (void) signum;
  return -1;
#endif
}

static GumQuickOs *
gumjs_get_os_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "os");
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
gum_quick_signal_slot_detach_source (GumQuickSignalSlot * slot)
{
  if (slot->source != NULL)
  {
    GSource * s = g_steal_pointer (&slot->source);
    g_source_destroy (s);
    g_source_unref (s);
  }
}

static void
gum_quick_signal_watcher_cancel_internal (GumQuickSignalWatcher * w)
{
  GumQuickOs * parent;
  gint idx;

  if (!g_atomic_int_compare_and_exchange (&w->cancelled, FALSE, TRUE))
    return;

  gum_quick_signal_watcher_ref (w);
  parent = w->parent;
  idx = w->slot_index;
  w->parent = NULL;

  if (parent != NULL)
  {
    JSContext * ctx = parent->core->ctx;
    if (!JS_IsNull (w->callback))
    {
      JS_FreeValue (ctx, w->callback);
      w->callback = JS_NULL;
    }

    if (parent->signal_slots != NULL &&
        idx >= 0 && idx < GUM_QUICK_SIGNAL_SLOT_COUNT)
    {
      GumQuickSignalSlot * slot = &parent->signal_slots[idx];
      if (slot->watchers != NULL && g_ptr_array_remove (slot->watchers, w))
      {
        g_atomic_int_set (&parent->signal_active_counts[idx],
            (gint) slot->watchers->len);
        if (slot->watchers->len == 0)
          gum_quick_signal_slot_detach_source (slot);
        gum_quick_signal_watcher_unref (w);
      }
    }
  }

  gum_quick_signal_watcher_unref (w);
}

void
_gum_quick_unix_signal_init (GumQuickOs * self,
                             JSValue unix_obj,
                             GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto;

  self->signal_slots = g_new0 (GumQuickSignalSlot, GUM_QUICK_SIGNAL_SLOT_COUNT);
  for (gint i = 0; i < GUM_QUICK_SIGNAL_SLOT_COUNT; i++)
  {
    self->signal_slots[i].parent = self;
    self->signal_slots[i].index = i;
    self->signal_slots[i].watchers = g_ptr_array_new ();
  }

  _gum_quick_create_class (ctx, &gumjs_signal_watcher_def, core,
      &self->signal_watcher_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_signal_watcher_entries,
      G_N_ELEMENTS (gumjs_signal_watcher_entries));

  JS_DefinePropertyValueStr (ctx, unix_obj, "onSignal",
      JS_NewCFunction (ctx, gumjs_unix_on_signal, "onSignal", 2),
      JS_PROP_C_W_E);
}

void
_gum_quick_unix_signal_flush (GumQuickOs * self)
{
  if (self->signal_slots == NULL)
    return;

  for (gint i = 0; i < GUM_QUICK_SIGNAL_SLOT_COUNT; i++)
  {
    GumQuickSignalSlot * slot = &self->signal_slots[i];
    if (slot->watchers == NULL || slot->watchers->len == 0)
    {
      gum_quick_signal_slot_detach_source (slot);
      continue;
    }

    GPtrArray * copy = g_ptr_array_sized_new (slot->watchers->len);
    for (guint j = 0; j < slot->watchers->len; j++)
      g_ptr_array_add (copy,
          gum_quick_signal_watcher_ref (g_ptr_array_index (slot->watchers, j)));

    for (guint j = 0; j < copy->len; j++)
    {
      GumQuickSignalWatcher * w = g_ptr_array_index (copy, j);
      gum_quick_signal_watcher_cancel_internal (w);
      gum_quick_signal_watcher_unref (w);
    }
    g_ptr_array_unref (copy);
    gum_quick_signal_slot_detach_source (slot);
  }
}

void
_gum_quick_unix_signal_finalize (GumQuickOs * self)
{
  if (self->signal_slots == NULL)
    return;

  for (gint i = 0; i < GUM_QUICK_SIGNAL_SLOT_COUNT; i++)
  {
    GumQuickSignalSlot * slot = &self->signal_slots[i];
    gum_quick_signal_slot_detach_source (slot);
    g_clear_pointer (&slot->watchers, g_ptr_array_unref);
  }
  g_clear_pointer (&self->signal_slots, g_free);
}

gboolean
_gum_quick_unix_signal_has_pending_activity (GumQuickOs * self)
{
  for (gint i = 0; i < GUM_QUICK_SIGNAL_SLOT_COUNT; i++)
  {
    if (g_atomic_int_get (&self->signal_active_counts[i]) > 0)
      return TRUE;
  }
  return FALSE;
}

gboolean
_gum_quick_unix_signal_has_handler (GumQuickOs * self,
                                    gint signum,
                                    guint * out_dispatch_count)
{
  gint idx = gum_quick_signal_to_slot_index (signum);
  if (self == NULL || idx < 0)
  {
    if (out_dispatch_count != NULL)
      *out_dispatch_count = 0;
    return FALSE;
  }

  /* Read dispatch count after active check so callers never miss a just-dispatched turn. */
  gboolean active = g_atomic_int_get (&self->signal_active_counts[idx]) > 0;
  if (out_dispatch_count != NULL)
    *out_dispatch_count = (guint) g_atomic_int_get (
        &self->signal_dispatch_counts[idx]);
  return active;
}

gint
_gum_quick_unix_signal_slot_index (gint signum)
{
  return gum_quick_signal_to_slot_index (signum);
}

void
_gum_quick_unix_signal_set_external (GumQuickOs * self,
                                     gint signum,
                                     gboolean external)
{
  gint idx = gum_quick_signal_to_slot_index (signum);
  if (self == NULL || idx < 0)
    return;

  g_atomic_int_set (&self->signal_external[idx], external ? 1 : 0);
}

static gboolean
gum_quick_signal_dispatch_slot (GumQuickSignalSlot * slot)
{
  GumQuickOs * parent = slot->parent;
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickScope scope;
  GPtrArray * snapshot;
  gboolean dispatched_any = FALSE;

  if (parent == NULL || parent->signal_slots == NULL ||
      slot->watchers == NULL || slot->watchers->len == 0)
    return FALSE;

  /* Increment before running JS callbacks so callers querying dispatch counts
   * observe this delivery even if a callback immediately cancels itself. */
  g_atomic_int_inc (&parent->signal_dispatch_counts[slot->index]);

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;

  snapshot = g_ptr_array_sized_new (slot->watchers->len);
  for (guint i = 0; i < slot->watchers->len; i++)
    g_ptr_array_add (snapshot,
        gum_quick_signal_watcher_ref (g_ptr_array_index (slot->watchers, i)));

  for (guint i = 0; i < snapshot->len; i++)
  {
    GumQuickSignalWatcher * w = g_ptr_array_index (snapshot, i);
    JSValue cb, res;
    gboolean keep = TRUE;

    if (g_atomic_int_get (&w->cancelled) || w->parent == NULL ||
        JS_IsNull (w->callback))
    {
      gum_quick_signal_watcher_unref (w);
      continue;
    }

    dispatched_any = TRUE;
    cb = JS_DupValue (ctx, w->callback);
    res = _gum_quick_scope_call (&scope, cb, JS_UNDEFINED, 0, NULL);
    JS_FreeValue (ctx, cb);

    if (!JS_IsException (res))
    {
      if (JS_IsBool (res) && !JS_ToBool (ctx, res))
        keep = FALSE;
      JS_FreeValue (ctx, res);
    }

    if (!keep && !g_atomic_int_get (&w->cancelled))
      gum_quick_signal_watcher_cancel_internal (w);

    gum_quick_signal_watcher_unref (w);

    if (core->vm != NULL && _gum_quick_vm_is_exit_requested (core->vm))
    {
      for (guint j = i + 1; j < snapshot->len; j++)
        gum_quick_signal_watcher_unref (g_ptr_array_index (snapshot, j));
      break;
    }
  }
  g_ptr_array_unref (snapshot);

  if (slot->source != NULL &&
      (slot->watchers == NULL || slot->watchers->len == 0))
    gum_quick_signal_slot_detach_source (slot);

  _gum_quick_scope_leave (&scope);
  return dispatched_any;
}

gboolean
_gum_quick_unix_signal_dispatch (GumQuickOs * self,
                                 gint signum)
{
  gint idx = gum_quick_signal_to_slot_index (signum);
  if (self == NULL || self->signal_slots == NULL || idx < 0)
    return FALSE;

  return gum_quick_signal_dispatch_slot (&self->signal_slots[idx]);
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
    size_t name_len = 0;
    const char * name = JS_ToCStringLen (ctx, &name_len, val);
    if (name == NULL)
      return FALSE;

    if (memchr (name, '\0', name_len) == NULL)
    {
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
    }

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

  if (gum_quick_signal_to_slot_index (signum) < 0)
  {
    _gum_quick_throw_literal (ctx, "unsupported signal");
    return FALSE;
  }

  *out_signum = signum;
  return TRUE;
}

static gboolean
on_unix_signal_dispatch (gpointer user_data)
{
  GumQuickSignalSlot * slot = user_data;
  GumQuickOs * parent = slot->parent;

  if (parent == NULL || parent->signal_slots == NULL || slot->source == NULL)
    return G_SOURCE_REMOVE;

  gum_quick_signal_dispatch_slot (slot);
  return (slot->source != NULL && slot->watchers != NULL &&
      slot->watchers->len > 0) ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static gboolean
gum_quick_signal_slot_ensure_source (GumQuickSignalSlot * slot,
                                     gint signum)
{
  GSource * source;

  if (slot->source != NULL)
    return TRUE;

  source = g_unix_signal_source_new (signum);
  if (source == NULL)
    return FALSE;

  slot->signum = signum;
  slot->source = source;
  g_source_set_callback (source, on_unix_signal_dispatch, slot, NULL);
  g_source_attach (source, slot->parent->core->js_context);
  return TRUE;
}
#endif

void
_gum_quick_unix_signal_sync_source (GumQuickOs * self,
                                    gint signum)
{
#ifdef G_OS_UNIX
  gint idx = gum_quick_signal_to_slot_index (signum);
  GumQuickSignalSlot * slot;

  if (self == NULL || self->signal_slots == NULL || idx < 0)
    return;

  slot = &self->signal_slots[idx];
  if (g_atomic_int_get (&self->signal_external[idx]))
  {
    gum_quick_signal_slot_detach_source (slot);
  }
  else if (slot->watchers != NULL && slot->watchers->len > 0)
  {
    gum_quick_signal_slot_ensure_source (slot, signum);
  }
#else
  (void) self;
  (void) signum;
#endif
}

GUMJS_DEFINE_FUNCTION (gumjs_unix_on_signal)
{
#ifdef G_OS_UNIX
  GumQuickOs * parent = gumjs_get_os_module (core);
  JSValue sig_val, callback;
  gint signum = 0;
  gint idx;
  GumQuickSignalSlot * slot;
  GumQuickSignalWatcher * w;
  JSValue wrapper;

  if (!_gum_quick_args_parse (args, "vF", &sig_val, &callback))
    return JS_EXCEPTION;

  if (!parse_unix_signal (ctx, sig_val, &signum))
    return JS_EXCEPTION;

  idx = gum_quick_signal_to_slot_index (signum);
  slot = &parent->signal_slots[idx];

  wrapper = JS_NewObjectClass (ctx, parent->signal_watcher_class);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  if (!g_atomic_int_get (&parent->signal_external[idx]) &&
      !gum_quick_signal_slot_ensure_source (slot, signum))
  {
    JS_FreeValue (ctx, wrapper);
    return _gum_quick_throw_literal (ctx, "unsupported signal");
  }

  w = g_new0 (GumQuickSignalWatcher, 1);
  /* Refs: slot->watchers and JS wrapper. */
  w->ref_count = 2;
  w->parent = parent;
  w->slot_index = idx;
  w->callback = JS_DupValue (ctx, callback);

  g_ptr_array_add (slot->watchers, w);
  g_atomic_int_set (&parent->signal_active_counts[idx],
      (gint) slot->watchers->len);

  JS_SetOpaque (wrapper, w);
  return wrapper;
#else
  return _gum_quick_throw_literal (ctx, "Os.Unix.onSignal requires UNIX");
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
  GumQuickOs * parent = gumjs_get_os_module (core);
  GumQuickSignalWatcher * w;

  if (!_gum_quick_unwrap (ctx, this_val, parent->signal_watcher_class, core,
      (gpointer *) &w))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_atomic_int_get (&w->cancelled));
}

GUMJS_DEFINE_FUNCTION (gumjs_signal_watcher_cancel)
{
  GumQuickOs * parent = gumjs_get_os_module (core);
  GumQuickSignalWatcher * w;

  if (!_gum_quick_unwrap (ctx, this_val, parent->signal_watcher_class, core,
      (gpointer *) &w))
    return JS_EXCEPTION;

  gum_quick_signal_watcher_cancel_internal (w);
  return JS_UNDEFINED;
}
