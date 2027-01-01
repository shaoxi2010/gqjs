/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — Event loop, microtask pump, JS timers & managed GSource layer
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickloop.h"

#include "gumquickmacros.h"
#include "gumquickvm-priv.h"

#include <math.h>

typedef struct _GumQuickScheduledCallback GumQuickScheduledCallback;

struct _GumQuickScheduledCallback
{
  guint id;
  gboolean repeat;
  gboolean keep_alive;
  gboolean pinned;
  JSValue func;
  GSource * source;
  GumQuickCore * core;
};

struct _GumQuickSource
{
  gint ref_count;                    /* atomic: 1 (GClosure) + caller refs */
  GumQuickVmAnchor * vm_anchor;      /* thread-safe VM weak ref */
  GumQuickCore * core;               /* JS thread fast path */
  GList link;                        /* intrusive node in loop->active_sources */
  gboolean tracked;                  /* linked in loop->active_sources */
  gboolean detached;                 /* JS thread: idempotent detach guard */
  gboolean holds_keepalive;          /* JS thread: holds +1 core->keepalive_count */
  GSource * gsource;                 /* owned while attached */
  GSource * cancel_source;           /* optional dynamic-priority GCancellableSource */
  GumQuickSourceFunc callback;
  GumQuickSourceCancelFunc on_cancel;
  gpointer user_data;
  GDestroyNotify destroy;
};

static void gum_quick_loop_clear_deferred_jobs (GumQuickLoopState * self);
static gboolean gum_quick_loop_drain_deferred_jobs (GumQuickCore * core);
static void gum_quick_source_detach_internal (GumQuickSource * self,
    gboolean destroy_gsource);

GUMJS_DECLARE_FUNCTION (gumjs_set_timeout)
GUMJS_DECLARE_FUNCTION (gumjs_set_interval)
GUMJS_DECLARE_FUNCTION (gumjs_clear_timer)
GUMJS_DECLARE_FUNCTION (gumjs_set_timer_keep_alive)

static JSValue gum_quick_loop_schedule_callback (GumQuickCore * core,
    GumQuickArgs * args, gboolean repeat);
static GumQuickScheduledCallback * gum_quick_loop_try_steal_callback (
    GumQuickCore * core, guint id);
static GumQuickScheduledCallback * gum_scheduled_callback_new (guint id,
    JSValueConst func, gboolean repeat, gboolean keep_alive, GSource * source,
    GumQuickCore * core);
static void gum_scheduled_callback_free (GumQuickScheduledCallback * callback);
static gboolean gum_scheduled_callback_invoke (
    GumQuickScheduledCallback * self);

static const JSCFunctionListEntry gumjs_loop_root_entries[] =
{
  JS_CFUNC_DEF ("clearTimeout", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("clearInterval", 1, gumjs_clear_timer),
};

static const JSCFunctionListEntry gumjs_loop_prim_entries[] =
{
  JS_CFUNC_DEF ("setTimeout", 0, gumjs_set_timeout),
  JS_CFUNC_DEF ("setInterval", 0, gumjs_set_interval),
  JS_CFUNC_DEF ("clearTimer", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("setTimerKeepAlive", 2, gumjs_set_timer_keep_alive),
};

/* ── Loop Lifecycle ──────────────────────────────────────────────────────── */

void
_gum_quick_loop_init (GumQuickLoopState * self,
                      GumQuickCore * core,
                      JSContext * ctx,
                      JSValue global_obj)
{
  self->core = core;
  self->scheduled_callbacks = g_hash_table_new (NULL, NULL);
  self->next_callback_id = 1;
  self->pending_jobs_source = NULL;
  g_queue_init (&self->deferred_sources);
  g_queue_init (&self->active_sources);

  core->drain_io_hook = _gum_quick_loop_drain_io;

  JS_SetPropertyFunctionList (ctx, global_obj, gumjs_loop_root_entries,
      G_N_ELEMENTS (gumjs_loop_root_entries));
}

void
_gum_quick_loop_populate_bootstrap (GumQuickLoopState * self,
                                    JSContext * ctx,
                                    JSValue prim)
{
  (void) self;
  JS_SetPropertyFunctionList (ctx, prim, gumjs_loop_prim_entries,
      G_N_ELEMENTS (gumjs_loop_prim_entries));
}

void
_gum_quick_loop_flush (GumQuickLoopState * self)
{
  GumQuickCore * core = self->core;
  GHashTableIter iter;
  GumQuickScheduledCallback * callback;
  GSource * source;

  /* Stop deferred microtask pump; keep core->drain_io_hook until dispose
   * so an enclosing deferred_close scope still drains safely on unwind. */
  gum_quick_loop_clear_deferred_jobs (self);

  /* Destroy all active public GumQuickSource watchers synchronously. */
  while (!g_queue_is_empty (&self->active_sources))
  {
    GumQuickSource * s = g_queue_peek_head (&self->active_sources);
    gum_quick_source_ref (s);
    gum_quick_source_detach_internal (s, TRUE);
    gum_quick_source_unref (s);
  }

  /* Cancel all JS timers BEFORE dropping unattached deferred_sources so
   * g_source_unref on an unattached source cannot free callback mid-iteration
   * or underflow core->usage_count. */
  if (self->scheduled_callbacks != NULL)
  {
    g_hash_table_iter_init (&iter, self->scheduled_callbacks);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &callback))
    {
      g_hash_table_iter_remove (&iter);
      if (callback->keep_alive)
      {
        callback->keep_alive = FALSE;
        _gum_quick_core_keepalive_dec (core);
      }
      if (!callback->pinned)
      {
        callback->pinned = TRUE;
        _gum_quick_core_pin (core);
      }
      g_source_destroy (callback->source);
    }
  }

  /* Now drop any not-yet-attached deferred timer sources safely. */
  while ((source = g_queue_pop_head (&self->deferred_sources)) != NULL)
  {
    if (!g_source_is_destroyed (source))
      g_source_destroy (source);
    g_source_unref (source);
  }
}

void
_gum_quick_loop_dispose (GumQuickLoopState * self)
{
  GSource * source;

  if (self->core != NULL)
    self->core->drain_io_hook = NULL;

  gum_quick_loop_clear_deferred_jobs (self);

  while ((source = g_queue_pop_head (&self->deferred_sources)) != NULL)
  {
    if (!g_source_is_destroyed (source))
      g_source_destroy (source);
    g_source_unref (source);
  }

  while (!g_queue_is_empty (&self->active_sources))
  {
    GumQuickSource * s = g_queue_peek_head (&self->active_sources);
    gum_quick_source_ref (s);
    gum_quick_source_detach_internal (s, TRUE);
    gum_quick_source_unref (s);
  }
}

void
_gum_quick_loop_finalize (GumQuickLoopState * self)
{
  g_clear_pointer (&self->scheduled_callbacks, g_hash_table_unref);
  self->core = NULL;
}

/* ── Microtask Pump & Deferred Source Attachment ─────────────────────────── */

static void
gum_quick_loop_clear_deferred_jobs (GumQuickLoopState * self)
{
  if (self->pending_jobs_source != NULL)
  {
    g_source_destroy (self->pending_jobs_source);
    g_clear_pointer (&self->pending_jobs_source, g_source_unref);
  }
}

static gboolean
gum_quick_loop_drain_deferred_jobs (GumQuickCore * core)
{
  GumQuickScope scope;
  GumQuickLoopState * loop = core->loop;

  _gum_quick_scope_enter (&scope, core);
  if (loop != NULL && loop->pending_jobs_source == g_main_current_source ())
    g_clear_pointer (&loop->pending_jobs_source, g_source_unref);
  _gum_quick_scope_leave (&scope);

  return G_SOURCE_REMOVE;
}

void
_gum_quick_loop_drain_io (GumQuickCore * core)
{
  GumQuickLoopState * loop = core->loop;
  GumQuickScope * scope = core->current_scope;
  guint jobs_run = 0;
  gboolean io_performed;
  gboolean hit_limit = FALSE;

  if (loop == NULL)
    return;

  do
  {
    JSContext * pctx;
    GSource * source;

    io_performed = FALSE;

    do
    {
      int res = JS_ExecutePendingJob (core->rt, &pctx);
      if (res == -1 && scope != NULL)
        _gum_quick_scope_catch_and_emit (scope);
      if (pctx != NULL && ++jobs_run >= GUM_QUICK_MAX_JOBS_PER_TURN)
      {
        hit_limit = TRUE;
        break;
      }
    }
    while (pctx != NULL);

    while ((source = g_queue_pop_head (&loop->deferred_sources)) != NULL)
    {
      if (!g_source_is_destroyed (source))
      {
        if (core->flushing)
          g_source_destroy (source);
        else
          g_source_attach (source, core->js_context);
      }

      g_source_unref (source);
      io_performed = TRUE;
    }

    /* Emit unhandled rejections ONLY when microtasks are completely drained
     * (never while JS_IsJobPending is still true after hitting the turn cap). */
    if (!io_performed && !hit_limit && !JS_IsJobPending (core->rt))
    {
      if (_gum_quick_core_flush_unhandled_rejections (core))
      {
        if (!g_queue_is_empty (&loop->deferred_sources) ||
            JS_IsJobPending (core->rt))
          io_performed = TRUE;
      }
    }
  }
  while (io_performed && !hit_limit);

  if (hit_limit && !core->flushing)
  {
    if (JS_IsJobPending (core->rt) && loop->pending_jobs_source == NULL)
    {
      GSource * src = g_idle_source_new ();
      g_source_set_priority (src, G_PRIORITY_LOW);
      g_source_set_callback (src,
          G_SOURCE_FUNC (gum_quick_loop_drain_deferred_jobs), core, NULL);
      g_source_attach (src, core->js_context);
      loop->pending_jobs_source = src;
    }
  }
  else if (loop->pending_jobs_source != NULL && !JS_IsJobPending (core->rt))
  {
    gum_quick_loop_clear_deferred_jobs (loop);
  }
}

/* ── JS Timers (setTimeout / setInterval / clearTimer / setTimerKeepAlive) ─ */

static gboolean
gum_quick_parse_timer_id (JSContext * ctx,
                          JSValueConst val,
                          guint * out_id)
{
  double d = 0.0;

  if (!JS_IsNumber (val) || JS_ToFloat64 (ctx, &d, val) != 0)
    return FALSE;
  if (!isfinite (d) || floor (d) != d || d < 1.0 || d > (double) G_MAXUINT32)
    return FALSE;

  *out_id = (guint) d;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timeout)
{
  return gum_quick_loop_schedule_callback (core, args, FALSE);
}

GUMJS_DEFINE_FUNCTION (gumjs_set_interval)
{
  return gum_quick_loop_schedule_callback (core, args, TRUE);
}

GUMJS_DEFINE_FUNCTION (gumjs_clear_timer)
{
  guint id = 0;
  GumQuickScheduledCallback * callback;

  if (args->count == 0 || !gum_quick_parse_timer_id (ctx, args->elements[0], &id))
    return JS_UNDEFINED;

  callback = gum_quick_loop_try_steal_callback (core, id);
  if (callback != NULL)
  {
    if (!callback->pinned)
    {
      callback->pinned = TRUE;
      _gum_quick_core_pin (core);
    }
    g_source_destroy (callback->source);
  }

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timer_keep_alive)
{
  GumQuickLoopState * loop = core->loop;
  guint id = 0;
  gboolean keep_alive;
  GumQuickScheduledCallback * callback;

  if (args->count < 2 || !gum_quick_parse_timer_id (ctx, args->elements[0], &id))
    return JS_NewBool (ctx, FALSE);
  if (!_gum_quick_boolean_get (ctx, args->elements[1], &keep_alive))
    return JS_EXCEPTION;

  callback = g_hash_table_lookup (loop->scheduled_callbacks,
      GUINT_TO_POINTER (id));
  if (callback == NULL)
    return JS_NewBool (ctx, FALSE);

  if (callback->keep_alive != keep_alive)
  {
    callback->keep_alive = keep_alive;
    if (keep_alive)
      _gum_quick_core_keepalive_inc (core);
    else
      _gum_quick_core_keepalive_dec (core);
  }

  return JS_NewBool (ctx, TRUE);
}

static JSValue
gum_quick_loop_schedule_callback (GumQuickCore * core,
                                  GumQuickArgs * args,
                                  gboolean repeat)
{
  GumQuickLoopState * loop = core->loop;
  JSValue func;
  gsize delay;
  gboolean keep_alive = TRUE;
  guint id;
  GSource * source;
  GumQuickScheduledCallback * callback;

  if (repeat)
  {
    if (!_gum_quick_args_parse (args, "FZ", &func, &delay))
      return JS_EXCEPTION;
  }
  else
  {
    delay = 0;
    if (!_gum_quick_args_parse (args, "F|Zt", &func, &delay, &keep_alive))
      return JS_EXCEPTION;
  }

  if (core->flushing)
    return JS_NewUint32 (core->ctx, 0);

  do
  {
    id = loop->next_callback_id++;
    if (id == 0)
      id = loop->next_callback_id++;
  }
  while (g_hash_table_contains (loop->scheduled_callbacks,
      GUINT_TO_POINTER (id)));

  if (repeat && delay == 0)
    delay = 1;

  source = g_timeout_source_new (delay > G_MAXUINT ? G_MAXUINT : (guint) delay);

  callback = gum_scheduled_callback_new (id, func, repeat, keep_alive, source,
      core);
  g_source_set_callback (source, (GSourceFunc) gum_scheduled_callback_invoke,
      callback, (GDestroyNotify) gum_scheduled_callback_free);

  g_hash_table_insert (loop->scheduled_callbacks, GUINT_TO_POINTER (id),
      callback);
  if (keep_alive)
    _gum_quick_core_keepalive_inc (core);
  g_queue_push_tail (&loop->deferred_sources, source);

  return JS_NewUint32 (core->ctx, id);
}

static GumQuickScheduledCallback *
gum_quick_loop_try_steal_callback (GumQuickCore * core,
                                   guint id)
{
  GumQuickLoopState * loop = core->loop;
  GumQuickScheduledCallback * callback;
  gpointer raw_id = GUINT_TO_POINTER (id);

  callback = g_hash_table_lookup (loop->scheduled_callbacks, raw_id);
  if (callback == NULL)
    return NULL;

  g_hash_table_remove (loop->scheduled_callbacks, raw_id);
  if (callback->keep_alive)
  {
    callback->keep_alive = FALSE;
    _gum_quick_core_keepalive_dec (core);
  }

  return callback;
}

static GumQuickScheduledCallback *
gum_scheduled_callback_new (guint id,
                            JSValueConst func,
                            gboolean repeat,
                            gboolean keep_alive,
                            GSource * source,
                            GumQuickCore * core)
{
  GumQuickScheduledCallback * cb;

  cb = g_slice_new (GumQuickScheduledCallback);
  cb->id = id;
  cb->func = JS_DupValue (core->ctx, func);
  cb->repeat = repeat;
  cb->keep_alive = keep_alive;
  cb->pinned = FALSE;
  cb->source = source;
  cb->core = core;

  return cb;
}

static void
gum_scheduled_callback_free (GumQuickScheduledCallback * callback)
{
  GumQuickCore * core = callback->core;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, core);
  /* Guard unattached sources destroyed directly via deferred_sources/dispose. */
  if (core->loop != NULL && core->loop->scheduled_callbacks != NULL)
    gum_quick_loop_try_steal_callback (core, callback->id);
  if (callback->pinned)
    _gum_quick_core_unpin (core);
  JS_FreeValue (core->ctx, callback->func);
  _gum_quick_scope_leave (&scope);

  g_slice_free (GumQuickScheduledCallback, callback);
}

static gboolean
gum_scheduled_callback_invoke (GumQuickScheduledCallback * self)
{
  GumQuickCore * core = self->core;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, core);

  _gum_quick_scope_call_void (&scope, self->func, JS_UNDEFINED, 0, NULL);

  if (!self->repeat)
  {
    if (gum_quick_loop_try_steal_callback (core, self->id) != NULL)
    {
      if (!self->pinned)
      {
        self->pinned = TRUE;
        _gum_quick_core_pin (core);
      }
    }
  }

  _gum_quick_scope_leave (&scope);

  return self->repeat;
}

/* ── Managed GSource Abstraction (GumQuickSource) ────────────────────────── */

static void
gum_quick_source_detach_internal (GumQuickSource * self,
                                  gboolean destroy_gsource)
{
  GSource * gs;
  GSource * cs;

  if (self->detached)
    return;
  self->detached = TRUE;

  if (self->tracked && self->core != NULL && self->core->loop != NULL)
  {
    g_queue_unlink (&self->core->loop->active_sources, &self->link);
    self->tracked = FALSE;
  }

  if (self->holds_keepalive && self->core != NULL)
  {
    self->holds_keepalive = FALSE;
    _gum_quick_core_keepalive_dec (self->core);
  }

  /* Clear core immediately on detach so gum_quick_source_get_vm() never
   * dereferences a freed GumQuickVm if an external GSource ref outlives close. */
  self->core = NULL;

  cs = g_steal_pointer (&self->cancel_source);
  if (cs != NULL)
  {
    g_source_destroy (cs);
    g_source_unref (cs);
  }

  /* Steal gsource immediately to break the GumQuickSource -> GSource ->
   * GClosure -> GumQuickSource ref-cycle. user_data destruction happens in
   * gum_quick_source_closure_finalize so self-destroying mid-callback is safe. */
  gs = g_steal_pointer (&self->gsource);
  if (gs != NULL)
  {
    if (destroy_gsource)
      g_source_destroy (gs);
    g_source_unref (gs);
  }
}

static void
gum_quick_source_marshal (GClosure * closure,
                          GValue * return_value,
                          guint n_param_values,
                          const GValue * param_values,
                          gpointer invocation_hint,
                          gpointer marshal_data)
{
  GumQuickSource * self = closure->data;
  GumQuickCore * core = self->core;
  gboolean keep = G_SOURCE_REMOVE;

  (void) n_param_values;
  (void) param_values;
  (void) invocation_hint;
  (void) marshal_data;

  gum_quick_source_ref (self);

  if (!self->detached && core != NULL && core->ctx != NULL && !core->flushing)
  {
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);
    if (!self->detached && !core->flushing)
    {
      keep = self->callback (self, core->ctx, self->user_data);
      if (JS_HasException (core->ctx))
        _gum_quick_scope_catch_and_emit (&scope);
    }
    _gum_quick_scope_leave (&scope);
  }

  if (keep == G_SOURCE_REMOVE && !self->detached)
    gum_quick_source_detach_internal (self, FALSE);

  gum_quick_source_unref (self);

  if (return_value != NULL && G_VALUE_HOLDS_BOOLEAN (return_value))
    g_value_set_boolean (return_value, keep);
}

static void
gum_quick_source_closure_finalize (gpointer notify_data,
                                   GClosure * closure)
{
  GumQuickSource * self = notify_data;
  GDestroyNotify destroy;
  gpointer ud;

  (void) closure;

  destroy = g_steal_pointer (&self->destroy);
  ud = g_steal_pointer (&self->user_data);
  if (destroy != NULL)
    destroy (ud);
  self->core = NULL;

  gum_quick_source_unref (self);
}

static gboolean
gum_quick_source_on_cancel (GCancellable * cancellable,
                            gpointer user_data)
{
  GumQuickSource * self = user_data;

  (void) cancellable;
  gum_quick_source_ref (self);

  if (!self->detached)
  {
    GumQuickSourceCancelFunc on_cancel = self->on_cancel;
    gpointer cb_ud = self->user_data;

    /* Run on_cancel BEFORE destroying gsource / finalizing GClosure so
     * watch_source can settle G_IO_ERROR_CANCELLED before user_ref drops. */
    if (on_cancel != NULL)
      on_cancel (self, cb_ud);

    gum_quick_source_detach_internal (self, TRUE);
  }

  gum_quick_source_unref (self);
  return G_SOURCE_REMOVE;
}

static void
gum_quick_source_destroy_job (GumQuickVm * vm,
                              gpointer data)
{
  GumQuickSource * self = data;
  (void) vm;
  gum_quick_source_detach_internal (self, TRUE);
}

GumQuickSource *
_gum_quick_source_attach_internal (GumQuickVm * vm,
                                   GSource * source,
                                   GCancellable * cancellable,
                                   gboolean track_in_loop,
                                   gboolean keep_alive,
                                   GumQuickSourceFunc callback,
                                   GumQuickSourceCancelFunc on_cancel,
                                   gpointer user_data,
                                   GDestroyNotify destroy)
{
  GumQuickCore * core;
  GumQuickLoopState * loop;
  GumQuickSource * self;
  GClosure * closure;
  GMainContext * js_ctx;

  if (!GUM_IS_QUICK_VM (vm) || source == NULL || callback == NULL ||
      !_gum_quick_vm_is_on_js_thread (vm) || !_gum_quick_vm_is_live (vm) ||
      vm->core.flushing || vm->js_context == NULL)
  {
    if (source != NULL)
    {
      g_source_destroy (source);
      g_source_unref (source);
    }
    if (destroy != NULL)
      destroy (user_data);
    return NULL;
  }

  core = &vm->core;
  loop = core->loop;
  js_ctx = vm->js_context;

  self = g_slice_new0 (GumQuickSource);
  self->ref_count = 2; /* 1 for GClosure + 1 returned to caller */
  self->vm_anchor = _gum_quick_vm_anchor_ref (vm->anchor);
  self->core = core;
  self->link.data = self;
  self->callback = callback;
  self->on_cancel = on_cancel;
  self->user_data = user_data;
  self->destroy = destroy;
  self->gsource = source; /* takes caller's ref (transfer full) */

  if (track_in_loop)
  {
    g_queue_push_tail_link (&loop->active_sources, &self->link);
    self->tracked = TRUE;
  }

  if (keep_alive)
  {
    self->holds_keepalive = TRUE;
    _gum_quick_core_keepalive_inc (core);
  }

  closure = g_closure_new_simple (sizeof (GClosure), self);
  g_closure_set_marshal (closure, gum_quick_source_marshal);
  g_closure_add_finalize_notifier (closure, self,
      gum_quick_source_closure_finalize);
  /* g_source_set_closure() sinks the floating ref returned by g_closure_new_simple(). */
  g_source_set_closure (source, closure);

  if (cancellable != NULL)
  {
    gint prio = g_source_get_priority (source);
    gint cancel_prio = (prio <= G_PRIORITY_HIGH)
        ? ((prio == G_MININT) ? G_MININT : prio - 1)
        : G_PRIORITY_HIGH;

    self->cancel_source = g_cancellable_source_new (cancellable);
    g_source_set_priority (self->cancel_source, cancel_prio);
    g_source_set_callback (self->cancel_source,
        G_SOURCE_FUNC (gum_quick_source_on_cancel), self, NULL);
  }

  g_source_attach (source, js_ctx);
  if (self->cancel_source != NULL)
    g_source_attach (self->cancel_source, js_ctx);

  return self;
}

GumQuickSource *
gum_quick_source_attach (GumQuickVm * vm,
                         GSource * take_source,
                         GCancellable * cancellable,
                         GumQuickSourceFunc callback,
                         gpointer user_data,
                         GDestroyNotify destroy)
{
  return _gum_quick_source_attach_internal (vm, take_source, cancellable,
      TRUE, TRUE, callback, NULL, user_data, destroy);
}

gboolean
gum_quick_vm_watch_source (GumQuickVm * self,
                           GSource * take_source,
                           GCancellable * cancellable,
                           GumQuickSourceFunc callback,
                           gpointer user_data,
                           GDestroyNotify destroy)
{
  GumQuickSource * src = gum_quick_source_attach (self, take_source,
      cancellable, callback, user_data, destroy);
  if (src == NULL)
    return FALSE;

  gum_quick_source_unref (src);
  return TRUE;
}

GumQuickSource *
gum_quick_source_ref (GumQuickSource * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->ref_count);
  return self;
}

void
gum_quick_source_unref (GumQuickSource * self)
{
  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->ref_count))
    return;

  g_assert (self->gsource == NULL && self->cancel_source == NULL);
  g_clear_pointer (&self->vm_anchor, _gum_quick_vm_anchor_unref);
  g_slice_free (GumQuickSource, self);
}

GumQuickVm *
gum_quick_source_get_vm (const GumQuickSource * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return (self->core != NULL) ? self->core->vm : NULL;
}

void
gum_quick_source_set_keep_alive (GumQuickSource * self,
                                 gboolean keep_alive)
{
  GumQuickVm * vm;

  g_return_if_fail (self != NULL);

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL)
    return;

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    if (!self->detached && self->core != NULL &&
        self->holds_keepalive != keep_alive)
    {
      self->holds_keepalive = keep_alive;
      if (keep_alive)
        _gum_quick_core_keepalive_inc (self->core);
      else
        _gum_quick_core_keepalive_dec (self->core);
    }
  }
  gum_quick_vm_unref (vm);
}

void
gum_quick_source_destroy (GumQuickSource * self)
{
  GumQuickVm * vm;

  if (self == NULL)
    return;

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL)
    return;

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    gum_quick_source_detach_internal (self, TRUE);
  }
  else
  {
    _gum_quick_vm_post_job (vm, gum_quick_source_destroy_job,
        gum_quick_source_ref (self),
        (GDestroyNotify) gum_quick_source_unref);
  }

  gum_quick_vm_unref (vm);
}
