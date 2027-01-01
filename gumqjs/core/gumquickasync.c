/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickasync.h"

#include "gumquickmacros.h"
#include "gumquickvariant.h"
#include "gumquickvm-priv.h"

#include <math.h>
#include <stdarg.h>
#include <string.h>

/* ── Internal Structs ────────────────────────────────────────────────────── */

typedef struct
{
  GCancellable * cancellable;
  gboolean aborted;
} GumQuickAbortSignalNative;

/* Pure value specification stashed in GumQuickArgs.aux_inline by
 * gum_quick_call_parse_options() (zero heap allocation, zero timers). */
typedef struct
{
  JSValue signal;
  JSValue source;
  GCancellable * user_cancellable;
  gboolean has_timeout;
  guint32 timeout_ms;
} GumQuickCancelSpec;

G_STATIC_ASSERT (sizeof (GumQuickCancelSpec) <=
    sizeof (((GumQuickArgs *) 0)->aux_inline));

typedef struct
{
  GumQuickPromise * promise;
  GumQuickPromiseSourceFunc func;
  gpointer user_data;
  GDestroyNotify user_data_destroy;
} GumQuickPromiseWatchData;

struct _GumQuickGioOp
{
  GumQuickGioStartFunc start_fn;
  GumQuickGioFinishFunc finish_fn;
  GumQuickGioAbortFunc abort_fn;
};

typedef struct
{
  GumQuickPromise * promise;
  gboolean is_resolve;
  gboolean has_js_value;
  gboolean skip_cancel_attribution;
  JSValue js_value;
  GVariant * value;
  GBytes * bytes;
  GError * error;
  gchar * error_message;
} GumPromiseSettleJob;

typedef struct
{
  GumQuickPromise * promise;
  GumQuickResource * resource;
  GumQuickAsyncStartFunc start_fn;
  GList queue_link;
  gboolean in_serial_queue;
  GSource * cancel_source;
} GumQuickSerialOp;

typedef struct
{
  GumQuickPromise * promise;
  GumQuickResource * resource;
  gpointer task_data;
  GDestroyNotify task_data_destroy;
  GumQuickAsyncWorkFunc work_fn;
  GumQuickAsyncFinishFunc finish_fn;
} GumQuickThreadJob;

typedef struct
{
  GumQuickPromiseSettledFunc on_settled;
  GumQuickPromiseAbandonedFunc on_abandoned;
  gpointer user_data;
  gboolean done;
} GumQuickAwaitState;

/* ── Forward Declarations ────────────────────────────────────────────────── */

static void gum_quick_promise_mem_unref (GumQuickPromise * self);
static void gum_quick_promise_source_watch_clear (GumQuickPromise * self);
static void gum_quick_promise_cancel_detach (GumQuickPromise * self,
    JSContext * ctx);
static void gum_quick_promise_js_detach (GumQuickPromise * self,
    GumQuickCore * core);
static void gum_quick_promise_abandon_job_free (gpointer data);
static void gum_quick_promise_do_abandon (GumQuickVm * vm, gpointer data);
static void gum_quick_promise_settle_job_free (gpointer data);
static void gum_quick_promise_schedule_settle (GumQuickPromise * self,
    gboolean is_resolve, GVariant * value, GBytes * bytes, gboolean take_bytes,
    const GError * error, const gchar * error_message);
static void gum_quick_promise_settle_js_sync (GumQuickPromise * self,
    gboolean is_resolve, JSValue value, GError ** error,
    gboolean skip_cancel_attribution);

static void gum_quick_resource_cancel_serial_queue (GumQuickResource * self);
static void gum_quick_resource_advance_serial_queue (GumQuickResource * res);
static void gum_quick_promise_dispatch_async (GumQuickPromise * p,
    GMainContext * js_ctx, GumQuickAsyncStartFunc start_fn);

static JSValue gumjs_abort_base_ctor (JSContext * ctx, JSValueConst new_target,
    int argc, JSValueConst * argv);
GUMJS_DECLARE_FINALIZER (gumjs_abort_signal_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_mark_abort_native)
GUMJS_DECLARE_FUNCTION (gumjs_register_abort_signal)
GUMJS_DECLARE_FUNCTION (gumjs_sleep)

static const JSClassDef gumjs_abort_signal_def =
{
  .class_name = "AbortSignal",
  .finalizer = gumjs_abort_signal_finalize,
};

static const JSCFunctionListEntry gumjs_async_root_entries[] =
{
  JS_CFUNC_DEF ("sleep", 1, gumjs_sleep),
};

static const JSCFunctionListEntry gumjs_async_prim_entries[] =
{
  JS_CFUNC_DEF ("markAbortNative", 1, gumjs_mark_abort_native),
  JS_CFUNC_DEF ("registerAbortSignal", 2, gumjs_register_abort_signal),
};

/* ── AbortSignal Native Base & Cancel/Timeout Helpers ────────────────────── */

static JSValue
gum_quick_timeout_error_new (JSContext * ctx)
{
  JSValue err = _gum_quick_error_new (ctx, "The operation timed out");
  JSValue name_val, code_val;

  if (JS_IsException (err))
    return JS_EXCEPTION;

  name_val = JS_NewString (ctx, "TimeoutError");
  if (JS_IsException (name_val) ||
      JS_DefinePropertyValueStr (ctx, err, "name", name_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  code_val = JS_NewString (ctx, "TIMEOUT_ERR");
  if (JS_IsException (code_val) ||
      JS_DefinePropertyValueStr (ctx, err, "code", code_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  return err;
}

static JSValue
gum_quick_abort_error_new (JSContext * ctx,
                           JSValueConst cause)
{
  JSValue err = _gum_quick_error_new (ctx, "The operation was aborted");
  JSValue name_val, code_val;

  if (JS_IsException (err))
    return JS_EXCEPTION;

  name_val = JS_NewString (ctx, "AbortError");
  if (JS_IsException (name_val) ||
      JS_DefinePropertyValueStr (ctx, err, "name", name_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  code_val = JS_NewString (ctx, "ABORT_ERR");
  if (JS_IsException (code_val) ||
      JS_DefinePropertyValueStr (ctx, err, "code", code_val,
          JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  if (JS_DefinePropertyValueStr (ctx, err, "cause",
          JS_DupValue (ctx, cause), JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  return err;
}

static gboolean
gum_quick_signal_get_abort_reason (JSContext * ctx,
                                   GumQuickCore * core,
                                   JSValueConst signal_val,
                                   JSValue * out_reason)
{
  GumQuickAsyncState * async = (core != NULL) ? core->async : NULL;
  GumQuickAbortSignalNative * nat;
  JSValue reason;

  if (async == NULL || JS_IsUndefined (signal_val) || JS_IsNull (signal_val))
    return FALSE;

  nat = JS_GetOpaque (signal_val, async->abort_signal_class);
  if (nat == NULL || !nat->aborted)
    return FALSE;

  reason = JS_GetProperty (ctx, signal_val, async->atom_reason);
  if (JS_IsException (reason))
  {
    reason = JS_GetException (ctx);
    if (JS_IsUninitialized (reason))
      reason = JS_UNDEFINED;
  }

  *out_reason = reason;
  return TRUE;
}

static void
gum_quick_cancel_spec_clear (JSContext * ctx,
                             GumQuickCancelSpec * spec)
{
  if (spec == NULL)
    return;

  if (ctx != NULL)
  {
    JS_FreeValue (ctx, spec->signal);
    JS_FreeValue (ctx, spec->source);
  }
  spec->signal = JS_UNDEFINED;
  spec->source = JS_UNDEFINED;
  g_clear_object (&spec->user_cancellable);
  spec->has_timeout = FALSE;
  spec->timeout_ms = 0;
}

static void
gum_quick_cancel_spec_aux_clear (JSContext * ctx,
                                 GumQuickCore * core,
                                 gpointer aux)
{
  (void) core;
  gum_quick_cancel_spec_clear (ctx, aux);
}

static gboolean
gum_quick_cancel_spec_parse (JSContext * ctx,
                             JSValueConst options_val,
                             GumQuickCore * core,
                             GumQuickCancelSpec * out_spec,
                             JSValueConst * out_plain_opts)
{
  GumQuickAsyncState * async = (core != NULL) ? core->async : NULL;
  JSValue signal_val = JS_UNDEFINED;
  gboolean has_timeout = FALSE;
  double timeout_ms = 0.0;
  JSValueConst plain_opts = JS_UNDEFINED;
  GumQuickAbortSignalNative * nat;

  out_spec->signal = JS_UNDEFINED;
  out_spec->source = JS_UNDEFINED;
  out_spec->user_cancellable = NULL;
  out_spec->has_timeout = FALSE;
  out_spec->timeout_ms = 0;
  if (out_plain_opts != NULL)
    *out_plain_opts = JS_UNDEFINED;

  if (JS_IsUndefined (options_val) || JS_IsNull (options_val))
    return TRUE;

  if (async == NULL)
  {
    _gum_quick_throw_literal (ctx, "async subsystem is not initialized");
    return FALSE;
  }

  nat = JS_GetOpaque (options_val, async->abort_signal_class);
  if (nat != NULL)
  {
    signal_val = JS_DupValue (ctx, options_val);
  }
  else if (!JS_IsObject (options_val) || JS_IsFunction (ctx, options_val))
  {
    gum_quick_throw_type (ctx, "options must be an object or AbortSignal");
    return FALSE;
  }
  else
  {
    JSValue raw_sig, raw_timeout;

    plain_opts = options_val;

    raw_sig = JS_GetProperty (ctx, options_val, async->atom_signal);
    if (JS_IsException (raw_sig))
      return FALSE;

    if (!JS_IsUndefined (raw_sig) && !JS_IsNull (raw_sig))
    {
      if (JS_GetOpaque (raw_sig, async->abort_signal_class) == NULL)
      {
        JS_FreeValue (ctx, raw_sig);
        gum_quick_throw_type (ctx, "options.signal must be an AbortSignal");
        return FALSE;
      }
      signal_val = raw_sig;
    }
    else
    {
      JS_FreeValue (ctx, raw_sig);
    }

    raw_timeout = JS_GetProperty (ctx, options_val, async->atom_timeout);
    if (JS_IsException (raw_timeout))
    {
      JS_FreeValue (ctx, signal_val);
      return FALSE;
    }

    if (!JS_IsUndefined (raw_timeout) && !JS_IsNull (raw_timeout))
    {
      if (JS_ToFloat64 (ctx, &timeout_ms, raw_timeout) != 0)
      {
        JS_FreeValue (ctx, raw_timeout);
        JS_FreeValue (ctx, signal_val);
        return FALSE;
      }
      JS_FreeValue (ctx, raw_timeout);

      if (!isfinite (timeout_ms) || timeout_ms < 0.0)
      {
        JS_FreeValue (ctx, signal_val);
        gum_quick_throw_range (ctx,
            "options.timeout must be a non-negative finite number");
        return FALSE;
      }
      has_timeout = TRUE;
    }
    else
    {
      JS_FreeValue (ctx, raw_timeout);
    }
  }

  /* Short-circuit already-aborted user signal before starting any timeout. */
  if (!JS_IsUndefined (signal_val))
  {
    JSValue reason = JS_UNDEFINED;
    if (gum_quick_signal_get_abort_reason (ctx, core, signal_val, &reason))
    {
      JS_FreeValue (ctx, signal_val);
      JS_Throw (ctx, reason);
      return FALSE;
    }
    if (JS_HasException (ctx))
    {
      JS_FreeValue (ctx, signal_val);
      return FALSE;
    }

    nat = JS_GetOpaque (signal_val, async->abort_signal_class);
    if (nat == NULL)
    {
      JS_FreeValue (ctx, signal_val);
      _gum_quick_throw_literal (ctx, "failed to bind AbortSignal cancellable");
      return FALSE;
    }

    if (nat->cancellable == NULL)
    {
      nat->cancellable = g_cancellable_new ();
      if (nat->aborted)
        g_cancellable_cancel (nat->cancellable);
    }

    out_spec->user_cancellable = g_object_ref (nat->cancellable);
    out_spec->signal = signal_val;
  }

  if (has_timeout)
  {
    out_spec->has_timeout = TRUE;
    out_spec->timeout_ms = (timeout_ms >= (double) G_MAXINT32)
        ? (guint32) G_MAXINT32
        : (guint32) trunc (timeout_ms);
  }

  if (out_plain_opts != NULL)
    *out_plain_opts = plain_opts;
  return TRUE;
}

gboolean
gum_quick_call_parse_options (GumQuickCall * call,
                              JSValueConst options_val,
                              JSValueConst * out_plain_opts)
{
  GumQuickArgs * qargs;
  GumQuickCancelSpec spec;

  if (out_plain_opts != NULL)
    *out_plain_opts = JS_UNDEFINED;

  qargs = _gum_quick_call_get_args (call);
  g_return_val_if_fail (call != NULL && qargs != NULL && call->vm != NULL,
      FALSE);

  if (qargs->has_aux)
  {
    if (qargs->aux_clear != NULL)
      qargs->aux_clear (call->ctx, qargs->core, qargs->aux_inline);
    qargs->aux_clear = NULL;
    qargs->has_aux = FALSE;
  }

  if (!gum_quick_cancel_spec_parse (call->ctx, options_val, &call->vm->core,
      &spec, out_plain_opts))
    return FALSE;

  spec.source = JS_DupValue (call->ctx, options_val);
  memcpy (qargs->aux_inline, &spec, sizeof (spec));
  qargs->aux_clear = gum_quick_cancel_spec_aux_clear;
  qargs->has_aux = TRUE;
  return TRUE;
}

static JSValue
gumjs_abort_base_ctor (JSContext * ctx,
                       JSValueConst new_target,
                       int argc,
                       JSValueConst * argv)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickAsyncState * async = (core != NULL) ? core->async : NULL;
  JSValue obj;
  GumQuickAbortSignalNative * nat;

  if (async == NULL || argc < 1 ||
      JS_IsUndefined (new_target) ||
      JS_IsUndefined (async->abort_signal_ctor) ||
      JS_IsUndefined (async->abort_internal_token) ||
      !JS_IsSameValue (ctx, new_target, async->abort_signal_ctor) ||
      !JS_IsSameValue (ctx, argv[0], async->abort_internal_token))
    return gum_quick_throw_type (ctx, "Illegal constructor");

  obj = _gum_quick_create_instance (ctx, new_target, async->abort_signal_class,
      core);
  if (JS_IsException (obj))
    return JS_EXCEPTION;

  nat = g_slice_new0 (GumQuickAbortSignalNative);
  JS_SetOpaque (obj, nat);
  return obj;
}

GUMJS_DEFINE_FINALIZER (gumjs_abort_signal_finalize)
{
  GumQuickAsyncState * async = (core != NULL) ? core->async : NULL;
  GumQuickAbortSignalNative * nat;

  if (async == NULL || async->abort_signal_class == 0)
    return;

  nat = JS_GetOpaque (val, async->abort_signal_class);
  if (nat != NULL)
  {
    g_clear_object (&nat->cancellable);
    g_slice_free (GumQuickAbortSignalNative, nat);
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_mark_abort_native)
{
  GumQuickAsyncState * async = core->async;
  GumQuickAbortSignalNative * nat;

  if (async == NULL || args->count < 1)
    return JS_UNDEFINED;

  nat = JS_GetOpaque (args->elements[0], async->abort_signal_class);
  if (nat != NULL)
  {
    nat->aborted = TRUE;
    if (nat->cancellable != NULL)
      g_cancellable_cancel (nat->cancellable);
  }
  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_register_abort_signal)
{
  GumQuickAsyncState * async = core->async;

  if (async == NULL || !JS_IsUndefined (async->abort_signal_ctor) ||
      args->count < 2)
    return JS_UNDEFINED;

  async->abort_signal_ctor = JS_DupValue (ctx, args->elements[0]);
  async->abort_internal_token = JS_DupValue (ctx, args->elements[1]);
  return JS_UNDEFINED;
}

static gboolean
gum_quick_sleep_on_timeout (GumQuickPromise * p,
                            JSContext * ctx,
                            gpointer user_data)
{
  (void) ctx;
  (void) user_data;
  gum_quick_promise_resolve_js (p, JS_UNDEFINED);
  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_sleep)
{
  double ms = 0.0;
  JSValueConst options_val = JS_UNDEFINED;
  GumQuickPromiseOptions popts = { 0 };
  guint delay;

  GUMJS_MAKE_CALL (call);

  if (args->count == 0)
    return gum_quick_throw_range (ctx,
        "sleep duration must be a non-negative finite number");

  if (JS_ToFloat64 (ctx, &ms, args->elements[0]) != 0)
    return JS_EXCEPTION;

  if (!isfinite (ms) || ms < 0.0)
    return gum_quick_throw_range (ctx,
        "sleep duration must be a non-negative finite number");

  if (args->count > 1)
    options_val = args->elements[1];

  popts.js_options = &options_val;
  delay = (ms >= (double) G_MAXINT32) ? (guint) G_MAXINT32 : (guint) trunc (ms);
  return gum_quick_call_watch_source (call, &popts, g_timeout_source_new (delay),
      gum_quick_sleep_on_timeout, NULL, NULL);
}

/* ── Async Subsystem Lifecycle ───────────────────────────────────────────── */

void
_gum_quick_async_init (GumQuickAsyncState * self,
                       GumQuickCore * core,
                       JSContext * ctx,
                       JSValue global_obj)
{
  JSRuntime * rt = JS_GetRuntime (ctx);

  g_queue_init (&self->active_promises);

  self->abort_signal_class = 0;
  JS_NewClassID (rt, &self->abort_signal_class);
  JS_NewClass (rt, self->abort_signal_class, &gumjs_abort_signal_def);

  self->abort_signal_ctor = JS_UNDEFINED;
  self->abort_internal_token = JS_UNDEFINED;

  self->atom_reason = JS_NewAtom (ctx, "reason");
  self->atom_signal = JS_NewAtom (ctx, "signal");
  self->atom_timeout = JS_NewAtom (ctx, "timeout");

  JS_SetPropertyFunctionList (ctx, global_obj, gumjs_async_root_entries,
      G_N_ELEMENTS (gumjs_async_root_entries));

  if (core->resources != NULL)
  {
    _gum_quick_resources_set_serial_cancel_hook (core->resources,
        gum_quick_resource_cancel_serial_queue);
  }
}

void
_gum_quick_async_populate_bootstrap (GumQuickAsyncState * self,
                                     JSContext * ctx,
                                     JSValue prim)
{
  JSValue abort_base, obj_proto;

  (void) self;

  JS_SetPropertyFunctionList (ctx, prim, gumjs_async_prim_entries,
      G_N_ELEMENTS (gumjs_async_prim_entries));

  /* Internal 16B pure-C opaque base for `class AbortSignal extends _AbortBase`.
   * Pointing _AbortBase.prototype directly at %Object.prototype% avoids adding
   * an extra hop on AbortSignal.prototype's prototype chain. */
  abort_base = JS_NewCFunction2 (ctx, gumjs_abort_base_ctor,
      "_AbortBase", 0, JS_CFUNC_constructor, 0);
  if (JS_IsException (abort_base))
    return;

  obj_proto = JS_GetPrototype (ctx, prim);
  if (JS_IsException (obj_proto))
  {
    JS_FreeValue (ctx, abort_base);
    return;
  }

  if (JS_DefinePropertyValueStr (ctx, abort_base, "prototype", obj_proto, 0) < 0)
  {
    JS_FreeValue (ctx, abort_base);
    return;
  }

  JS_DefinePropertyValueStr (ctx, prim, "AbortBase", abort_base,
      JS_PROP_C_W_E);
}

void
_gum_quick_async_flush (GumQuickCore * core)
{
  GumQuickAsyncState * async = core->async;
  guint total;
  GumQuickPromise * stack_refs[16];
  GumQuickPromise ** refs = stack_refs;
  guint n = 0;

  if (async == NULL)
    return;

  total = async->active_promises.length;
  if (total == 0)
    return;

  if (total > G_N_ELEMENTS (stack_refs))
    refs = g_new (GumQuickPromise *, total);

  for (GList * cur = async->active_promises.head; cur != NULL; cur = cur->next)
  {
    GumQuickPromise * p = cur->data;
    g_atomic_int_inc (&p->mem_refs);
    refs[n++] = p;
  }

  for (guint i = 0; i < n; i++)
  {
    GumQuickPromise * p = refs[i];
    gboolean had_source_watch = FALSE;
    gboolean drain;

    if (p->js_detached)
    {
      gum_quick_promise_mem_unref (p);
      continue;
    }

    had_source_watch = (p->source_watch != NULL);
    drain = ((p->flags & GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH) != 0) &&
        !had_source_watch;

    if (!drain)
    {
      /* Claim DETACHED BEFORE destroying source_watch so source's GClosure
       * finalize (gum_quick_promise_unref) sees state != PENDING and never
       * fires ABANDONED. */
      g_atomic_int_compare_and_exchange (&p->state,
          GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED);
    }

    if (had_source_watch)
      gum_quick_promise_source_watch_clear (p);

    if (p->cancellable != NULL)
    {
      GCancellable * c = g_object_ref (p->cancellable);
      g_cancellable_cancel (c);
      g_object_unref (c);
    }

    if (!drain)
    {
      if (p->serial_slot_held)
      {
        p->serial_slot_held = FALSE;
        if (p->resource != NULL &&
            (p->resource->serial_queue == NULL ||
             g_queue_is_empty (p->resource->serial_queue)))
          p->resource->priv_flags &= ~GUM_RES_PRIV_SERIAL_BUSY;
      }
      if (had_source_watch && p->user_data_destroy != NULL)
      {
        GDestroyNotify destroy = p->user_data_destroy;
        gpointer data = p->user_data;
        p->user_data_destroy = NULL;
        p->user_data = NULL;
        destroy (data);
      }
      gum_quick_promise_js_detach (p, core);
    }

    gum_quick_promise_mem_unref (p);
  }

  if (refs != stack_refs)
    g_free (refs);
}

void
_gum_quick_async_dispose (GumQuickCore * core)
{
  GumQuickAsyncState * async = core->async;
  JSContext * ctx = core->ctx;

  if (async == NULL)
    return;

  while (async->active_promises.head != NULL)
  {
    GumQuickPromise * p = async->active_promises.head->data;
    g_atomic_int_compare_and_exchange (&p->state,
        GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED);
    if (p->serial_slot_held)
    {
      p->serial_slot_held = FALSE;
      if (p->resource != NULL)
        p->resource->priv_flags &= ~GUM_RES_PRIV_SERIAL_BUSY;
    }
    gum_quick_promise_source_watch_clear (p);
    gum_quick_promise_js_detach (p, core);
  }

  JS_FreeValue (ctx, async->abort_signal_ctor);
  async->abort_signal_ctor = JS_UNDEFINED;
  JS_FreeValue (ctx, async->abort_internal_token);
  async->abort_internal_token = JS_UNDEFINED;

  if (async->atom_reason != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, async->atom_reason);
    async->atom_reason = JS_ATOM_NULL;
  }
  if (async->atom_signal != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, async->atom_signal);
    async->atom_signal = JS_ATOM_NULL;
  }
  if (async->atom_timeout != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, async->atom_timeout);
    async->atom_timeout = JS_ATOM_NULL;
  }
}

void
_gum_quick_async_finalize (GumQuickAsyncState * self)
{
  (void) self;
}

/* ── Promise Native Cancellation & Deadline ──────────────────────────────── */

static void
gum_quick_cancel_propagate (GCancellable * source,
                            gpointer user_data)
{
  (void) source;
  g_cancellable_cancel (G_CANCELLABLE (user_data));
}

static gboolean
gum_quick_promise_on_timeout (gpointer user_data)
{
  GumQuickPromise * self = user_data;
  GCancellable * c;

  g_clear_pointer (&self->timeout_source, g_source_unref);

  /* Timeout only wins first-cause attribution if Promise is still pending and
   * neither parent/resource close nor user AbortSignal already cancelled it. */
  if (g_atomic_int_get (&self->state) != GUM_PROMISE_PENDING)
    return G_SOURCE_REMOVE;

  if (self->cancellable == NULL ||
      g_cancellable_is_cancelled (self->cancellable) ||
      (self->user_cancellable != NULL &&
       g_cancellable_is_cancelled (self->user_cancellable)))
    return G_SOURCE_REMOVE;

  self->cancel_cause = GUM_CANCEL_CAUSE_TIMEOUT;
  c = g_object_ref (self->cancellable);
  g_cancellable_cancel (c);
  g_object_unref (c);
  return G_SOURCE_REMOVE;
}

static void
gum_quick_promise_cancel_detach (GumQuickPromise * self,
                                 JSContext * ctx)
{
  if (self->timeout_source != NULL)
  {
    g_source_destroy (self->timeout_source);
    g_clear_pointer (&self->timeout_source, g_source_unref);
  }
  self->cancel_cause = GUM_CANCEL_CAUSE_NONE;

  if (self->parent_handler_id != 0)
  {
    g_cancellable_disconnect (self->parent_cancellable, self->parent_handler_id);
    self->parent_handler_id = 0;
  }
  if (self->user_handler_id != 0)
  {
    g_cancellable_disconnect (self->user_cancellable, self->user_handler_id);
    self->user_handler_id = 0;
  }
  if (!JS_IsUndefined (self->user_signal))
  {
    if (ctx != NULL)
      JS_FreeValue (ctx, self->user_signal);
    self->user_signal = JS_UNDEFINED;
  }
  g_clear_object (&self->parent_cancellable);
  g_clear_object (&self->user_cancellable);
  g_clear_object (&self->cancellable);
}

static JSValue
gum_quick_promise_resolve_cancel_error (GumQuickPromise * self,
                                        JSContext * ctx,
                                        GumQuickCore * core,
                                        JSValue orig_err)
{
  JSValue reason = JS_UNDEFINED;

  if (self->cancel_cause == GUM_CANCEL_CAUSE_TIMEOUT)
  {
    JSValue terr = gum_quick_timeout_error_new (ctx);
    if (!JS_IsException (terr))
    {
      JS_FreeValue (ctx, orig_err);
      return terr;
    }
    JS_FreeValue (ctx, JS_GetException (ctx));
  }

  if (!JS_IsUndefined (self->user_signal))
  {
    if (gum_quick_signal_get_abort_reason (ctx, core, self->user_signal,
        &reason))
    {
      JS_FreeValue (ctx, orig_err);
      return reason;
    }
    if (JS_HasException (ctx))
    {
      JS_FreeValue (ctx, orig_err);
      return JS_EXCEPTION;
    }
  }

  return orig_err;
}

gboolean
_gum_quick_promise_has_user_cancel (const GumQuickPromise * self)
{
  return self != NULL && self->has_user_cancel;
}

/* ── Unified GumQuickPromise Implementation ──────────────────────────────── */

static void
gum_quick_promise_mem_unref (GumQuickPromise * self)
{
  if (!g_atomic_int_dec_and_test (&self->mem_refs))
    return;

  if (self->user_data_destroy != NULL)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer data = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (data);
  }

  if (self->gio_op != NULL)
  {
    g_slice_free (GumQuickGioOp, self->gio_op);
    self->gio_op = NULL;
  }

  g_clear_pointer (&self->source_watch, gum_quick_source_unref);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->resource, gum_quick_resource_unref);
  g_clear_pointer (&self->vm_anchor, _gum_quick_vm_anchor_unref);
  g_slice_free (GumQuickPromise, self);
}

static GumQuickResource *
gum_quick_promise_take_serial_slot (GumQuickPromise * self)
{
  if (self == NULL || !self->serial_slot_held)
    return NULL;

  self->serial_slot_held = FALSE;
  return (self->resource != NULL)
      ? gum_quick_resource_ref (self->resource)
      : NULL;
}

static void
gum_quick_promise_advance_serial_slot (GumQuickVm * vm,
                                       GumQuickResource * serial_res)
{
  if (serial_res == NULL)
    return;

  if (vm != NULL)
    g_rec_mutex_lock (&vm->scope_mutex);
  gum_quick_resource_advance_serial_queue (serial_res);
  if (vm != NULL)
    g_rec_mutex_unlock (&vm->scope_mutex);
  gum_quick_resource_unref (serial_res);
}

static void
gum_quick_promise_source_watch_clear (GumQuickPromise * self)
{
  GumQuickSource * sw = g_steal_pointer (&self->source_watch);
  if (sw != NULL)
  {
    gum_quick_source_destroy (sw);
    gum_quick_source_unref (sw);
  }
}

static void
gum_quick_promise_js_detach (GumQuickPromise * self,
                             GumQuickCore * core)
{
  JSContext * ctx;
  GumQuickResource * resource;

  if (self->js_detached)
    return;

  self->js_detached = TRUE;
  ctx = (core != NULL) ? core->ctx : NULL;

  if (core != NULL && core->async != NULL)
    g_queue_unlink (&core->async->active_promises, &self->link);

  gum_quick_promise_cancel_detach (self, ctx);

  if (ctx != NULL)
  {
    if (!JS_IsUndefined (self->resolve_fn))
    {
      JS_FreeValue (ctx, self->resolve_fn);
      self->resolve_fn = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (self->reject_fn))
    {
      JS_FreeValue (ctx, self->reject_fn);
      self->reject_fn = JS_UNDEFINED;
    }
  }

  resource = self->resource;
  if (resource != NULL)
    _gum_quick_resource_release_pending (resource);

  if (self->holds_core_pin)
  {
    self->holds_core_pin = FALSE;
    if (core != NULL)
      _gum_quick_core_unpin (core);
  }

  self->core = NULL;
  /* Drop active_promises queue's mem_ref. */
  gum_quick_promise_mem_unref (self);
}

static GumQuickPromise *
gum_quick_promise_alloc (GumQuickCore * core,
                         GumQuickResource * resource,
                         GumQuickCancelSpec * spec,
                         gboolean has_user_cancel,
                         guint32 flags,
                         JSValue * out_promise)
{
  JSContext * ctx = core->ctx;
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue js_promise;
  GCancellable * parent_cancellable = NULL;
  GumQuickPromise * self;
  gboolean need_cancellable;

  if (resource != NULL)
  {
    if (!gum_quick_resource_is_open (resource))
    {
      gum_quick_cancel_spec_clear (ctx, spec);
      _gum_quick_throw_literal (ctx, "resource is closed");
      return NULL;
    }
    flags |= GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH;
    parent_cancellable = gum_quick_resource_get_cancellable (resource);
  }
  else if (core->flushing)
  {
    gum_quick_cancel_spec_clear (ctx, spec);
    _gum_quick_throw_literal (ctx, "VM is unloading");
    return NULL;
  }

  js_promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (js_promise))
  {
    gum_quick_cancel_spec_clear (ctx, spec);
    return NULL;
  }

  self = g_slice_new0 (GumQuickPromise);
  self->user_refs = 1;
  self->mem_refs = 2; /* 1 for user_refs token + 1 for async->active_promises */
  self->state = GUM_PROMISE_PENDING;
  self->flags = (guint16) flags;
  self->js_detached = FALSE;
  self->holds_core_pin = TRUE;
  self->user_signal = JS_UNDEFINED;
  self->has_user_cancel = has_user_cancel;

  self->vm_anchor = _gum_quick_vm_anchor_ref (core->vm_anchor);
  self->core = core;
  self->link.data = self;

  self->resolve_fn = funcs[0];
  self->reject_fn = funcs[1];

  need_cancellable = (parent_cancellable != NULL) ||
      (spec != NULL && (spec->user_cancellable != NULL || spec->has_timeout));
  if (need_cancellable)
  {
    self->cancellable = g_cancellable_new ();
    if (parent_cancellable != NULL)
    {
      self->parent_cancellable = g_object_ref (parent_cancellable);
      self->parent_handler_id = g_cancellable_connect (parent_cancellable,
          G_CALLBACK (gum_quick_cancel_propagate),
          g_object_ref (self->cancellable), g_object_unref);
    }
    if (spec != NULL && spec->user_cancellable != NULL)
    {
      self->user_cancellable = g_steal_pointer (&spec->user_cancellable);
      self->user_signal = spec->signal;
      spec->signal = JS_UNDEFINED;
      self->user_handler_id = g_cancellable_connect (self->user_cancellable,
          G_CALLBACK (gum_quick_cancel_propagate),
          g_object_ref (self->cancellable), g_object_unref);
    }
    if (spec != NULL && spec->has_timeout)
    {
      GSource * tsrc = g_timeout_source_new (spec->timeout_ms);
      g_source_set_callback (tsrc, gum_quick_promise_on_timeout, self, NULL);
      g_source_attach (tsrc, core->js_context);
      self->timeout_source = tsrc;
      spec->has_timeout = FALSE;
      spec->timeout_ms = 0;
    }
  }
  gum_quick_cancel_spec_clear (ctx, spec);

  if (resource != NULL)
  {
    self->resource = gum_quick_resource_ref (resource);
    _gum_quick_resource_retain_pending (resource);
  }

  g_queue_push_tail_link (&core->async->active_promises, &self->link);
  _gum_quick_core_pin (core);

  *out_promise = js_promise;
  return self;
}

JSValue
gum_quick_call_new_promise (GumQuickCall * call,
                            const GumQuickPromiseOptions * options,
                            GumQuickPromise ** out_promise)
{
  GumQuickVm * vm;
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickResource * resource;
  const JSValueConst * js_options_ptr;
  JSValueConst js_options;
  guint32 default_timeout_ms;
  guint32 flags;
  GumQuickArgs * qargs;
  GumQuickCancelSpec spec = { JS_UNDEFINED, JS_UNDEFINED, NULL, FALSE, 0 };
  gboolean has_user_cancel = FALSE;
  JSValue js_promise;
  GumQuickPromise * p;

  if (out_promise != NULL)
    *out_promise = NULL;

  g_return_val_if_fail (call != NULL && call->vm != NULL && out_promise != NULL,
      JS_EXCEPTION);

  vm = call->vm;
  ctx = call->ctx;
  if (!_gum_quick_vm_is_live (vm))
  {
    _gum_quick_throw_literal (ctx, "VM is unloading");
    return _gum_quick_promise_reject_current_exception (ctx);
  }
  core = &vm->core;

  resource = (options != NULL) ? options->resource : NULL;
  js_options_ptr = (options != NULL) ? options->js_options : NULL;
  js_options = (js_options_ptr != NULL) ? *js_options_ptr : JS_UNDEFINED;
  default_timeout_ms = (options != NULL) ? options->default_timeout_ms : 0;
  flags = (options != NULL) ? options->flags : GUM_QUICK_PROMISE_FLAG_NONE;
  qargs = _gum_quick_call_get_args (call);

  /* Consume stashed cancel spec from gum_quick_call_parse_options() if present
   * and matching (avoids re-invoking JS option getters). */
  if (qargs != NULL && qargs->has_aux &&
      qargs->aux_clear == gum_quick_cancel_spec_aux_clear)
  {
    GumQuickCancelSpec * stashed = (GumQuickCancelSpec *) qargs->aux_inline;
    if (js_options_ptr == NULL || JS_IsUndefined (js_options) ||
        JS_IsStrictEqual (ctx, js_options, stashed->source))
    {
      spec = *stashed;
      stashed->signal = JS_UNDEFINED;
      stashed->source = JS_UNDEFINED;
      stashed->user_cancellable = NULL;
      stashed->has_timeout = FALSE;
      stashed->timeout_ms = 0;
      qargs->aux_clear = NULL;
      qargs->has_aux = FALSE;
      JS_FreeValue (ctx, spec.source);
      spec.source = JS_UNDEFINED;
    }
    else if (!JS_IsUndefined (js_options) && !JS_IsNull (js_options))
    {
      if (!gum_quick_cancel_spec_parse (ctx, js_options, core, &spec, NULL))
        return _gum_quick_promise_reject_current_exception (ctx);
    }
  }
  else if (!JS_IsUndefined (js_options) && !JS_IsNull (js_options))
  {
    if (!gum_quick_cancel_spec_parse (ctx, js_options, core, &spec, NULL))
      return _gum_quick_promise_reject_current_exception (ctx);
  }

  /* Honor closed resource before pre-aborted signal. */
  if (resource != NULL && !gum_quick_resource_is_open (resource))
  {
    gum_quick_cancel_spec_clear (ctx, &spec);
    _gum_quick_throw_literal (ctx, "resource is closed");
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  /* Catch signals aborted between parse_options() and new_promise(). */
  if (spec.user_cancellable != NULL &&
      g_cancellable_is_cancelled (spec.user_cancellable))
  {
    JSValue reason = JS_UNDEFINED;
    gboolean has_reason = !JS_IsUndefined (spec.signal) &&
        gum_quick_signal_get_abort_reason (ctx, core, spec.signal, &reason);
    gum_quick_cancel_spec_clear (ctx, &spec);
    if (has_reason)
    {
      JSValue rej = JS_NewSettledPromise (ctx, TRUE, reason);
      JS_FreeValue (ctx, reason);
      return rej;
    }
    if (JS_HasException (ctx))
      return _gum_quick_promise_reject_current_exception (ctx);
    _gum_quick_throw_literal (ctx, "operation cancelled");
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  has_user_cancel = (spec.user_cancellable != NULL || spec.has_timeout);

  if (default_timeout_ms > 0 && !spec.has_timeout)
  {
    spec.has_timeout = TRUE;
    spec.timeout_ms = (default_timeout_ms > (guint32) G_MAXINT32)
        ? (guint32) G_MAXINT32
        : default_timeout_ms;
  }

  p = gum_quick_promise_alloc (core, resource, &spec, has_user_cancel, flags,
      &js_promise);
  if (p == NULL)
    return _gum_quick_promise_reject_current_exception (ctx);

  *out_promise = p;
  return js_promise;
}

JSValue
gum_quick_call_reject_exception (GumQuickCall * call)
{
  g_return_val_if_fail (call != NULL && call->ctx != NULL, JS_EXCEPTION);
  return _gum_quick_promise_reject_current_exception (call->ctx);
}

GumQuickPromise *
gum_quick_promise_ref (GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  g_atomic_int_inc (&self->user_refs);
  return self;
}

void
gum_quick_promise_unref (GumQuickPromise * self)
{
  if (self == NULL)
    return;

  if (!g_atomic_int_dec_and_test (&self->user_refs))
    return;

  if (g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_ABANDONED))
  {
    GumQuickVm * vm = _gum_quick_vm_anchor_get (self->vm_anchor);
    if (vm != NULL && !g_atomic_int_get (&vm->closed) &&
        vm->js_context != NULL)
    {
      if (_gum_quick_vm_is_on_js_thread (vm))
      {
        _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_abandon,
            self);
        gum_quick_promise_mem_unref (self);
      }
      else
      {
        _gum_quick_vm_post_job (vm, gum_quick_promise_do_abandon, self,
            gum_quick_promise_abandon_job_free);
      }
      gum_quick_vm_unref (vm);
      return;
    }
    g_clear_pointer (&vm, gum_quick_vm_unref);
  }

  gum_quick_promise_mem_unref (self);
}

GumQuickVm *
gum_quick_promise_get_vm (const GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return (self->core != NULL) ? self->core->vm : NULL;
}

GCancellable *
gum_quick_promise_get_cancellable (GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);

  if (self->cancellable == NULL)
  {
    self->cancellable = g_cancellable_new ();
    if (g_atomic_int_get (&self->state) != GUM_PROMISE_PENDING ||
        self->js_detached ||
        (self->core != NULL && self->core->flushing))
    {
      g_cancellable_cancel (self->cancellable);
    }
  }

  return self->cancellable;
}

GumQuickResource *
gum_quick_promise_get_resource (const GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->resource;
}

void
gum_quick_promise_set_user_data (GumQuickPromise * self,
                                 gpointer user_data,
                                 GDestroyNotify destroy)
{
  g_return_if_fail (self != NULL);
  g_assert (self->user_data_destroy == NULL);
  self->user_data = user_data;
  self->user_data_destroy = destroy;
}

gpointer
gum_quick_promise_get_user_data (const GumQuickPromise * self)
{
  g_return_val_if_fail (self != NULL, NULL);
  return self->user_data;
}

/* ── watch_source Built Directly on GumQuickSource (gumquickloop.c) ──────── */

static gboolean
gum_quick_promise_watch_cb (GumQuickSource * source,
                            JSContext * ctx,
                            gpointer user_data)
{
  GumQuickPromiseWatchData * wd = user_data;
  GumQuickPromise * p = wd->promise;
  gboolean keep = G_SOURCE_REMOVE;

  (void) source;

  if (g_atomic_int_get (&p->state) == GUM_PROMISE_PENDING && !p->js_detached)
    keep = wd->func (p, ctx, wd->user_data);

  if (keep == G_SOURCE_REMOVE)
  {
    /* Release our exclusive handle; GumQuickSource itself detaches immediately
     * when marshal returns G_SOURCE_REMOVE, triggering watch_data_free -> unref. */
    GumQuickSource * sw = g_steal_pointer (&p->source_watch);
    g_clear_pointer (&sw, gum_quick_source_unref);
  }

  return keep;
}

static void
gum_quick_promise_watch_on_cancel (GumQuickSource * source,
                                   gpointer user_data)
{
  GumQuickPromiseWatchData * wd = user_data;
  GumQuickPromise * p = wd->promise;

  (void) source;

  /* Settle G_IO_ERROR_CANCELLED BEFORE GClosure finalizes wd and drops user_ref
   * so parent-resource close / AbortSignal / timeout never misreports ABANDONED. */
  if (p->core != NULL && !p->core->flushing &&
      g_atomic_int_get (&p->state) == GUM_PROMISE_PENDING)
  {
    GError * error = NULL;
    g_atomic_int_inc (&p->mem_refs);
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "operation cancelled");
    gum_quick_promise_reject_take_error (p, &error);
    gum_quick_promise_source_watch_clear (p);
    gum_quick_promise_mem_unref (p);
  }
}

static void
gum_quick_promise_watch_data_free (gpointer data)
{
  GumQuickPromiseWatchData * wd = data;

  if (wd->user_data_destroy != NULL)
    wd->user_data_destroy (wd->user_data);
  gum_quick_promise_unref (wd->promise);
  g_slice_free (GumQuickPromiseWatchData, wd);
}

void
gum_quick_promise_watch_source (GumQuickPromise * self,
                                GSource * take_source,
                                GumQuickPromiseSourceFunc func,
                                gpointer user_data,
                                GDestroyNotify user_data_destroy)
{
  GumQuickPromiseWatchData * wd;
  GumQuickSource * sw;

  if (self == NULL || take_source == NULL || func == NULL ||
      self->source_watch != NULL || self->js_detached ||
      g_atomic_int_get (&self->state) != GUM_PROMISE_PENDING ||
      self->core == NULL || self->core->vm == NULL)
  {
    if (take_source != NULL)
    {
      g_source_destroy (take_source);
      g_source_unref (take_source);
    }
    if (user_data_destroy != NULL)
      user_data_destroy (user_data);
    return;
  }

  wd = g_slice_new0 (GumQuickPromiseWatchData);
  wd->promise = gum_quick_promise_ref (self);
  wd->func = func;
  wd->user_data = user_data;
  wd->user_data_destroy = user_data_destroy;

  /* Exclusively owned by GumQuickPromise (track_in_loop = FALSE) so Async.flush
   * governs teardown cleanly; keep_alive = FALSE since Promise already pins usage_count. */
  sw = _gum_quick_source_attach_internal (self->core->vm, take_source,
      gum_quick_promise_get_cancellable (self), FALSE, FALSE,
      gum_quick_promise_watch_cb, gum_quick_promise_watch_on_cancel,
      wd, gum_quick_promise_watch_data_free);
  if (sw != NULL)
  {
    if (self->js_detached)
    {
      gum_quick_source_destroy (sw);
      gum_quick_source_unref (sw);
    }
    else
    {
      self->source_watch = sw;
    }
  }
}

JSValue
gum_quick_call_watch_source (GumQuickCall * call,
                             const GumQuickPromiseOptions * options,
                             GSource * take_source,
                             GumQuickPromiseSourceFunc func,
                             gpointer user_data,
                             GDestroyNotify user_data_destroy)
{
  g_autoptr (GumQuickPromise) p = NULL;
  JSValue js_promise;

  if (call == NULL || call->vm == NULL || take_source == NULL || func == NULL)
  {
    if (take_source != NULL)
    {
      g_source_destroy (take_source);
      g_source_unref (take_source);
    }
    if (user_data_destroy != NULL)
      user_data_destroy (user_data);
    g_return_val_if_reached (JS_EXCEPTION);
  }

  js_promise = gum_quick_call_new_promise (call, options, &p);
  if (p == NULL)
  {
    g_source_destroy (take_source);
    g_source_unref (take_source);
    if (user_data_destroy != NULL)
      user_data_destroy (user_data);
    return js_promise;
  }

  gum_quick_promise_watch_source (p, take_source, func, user_data,
      user_data_destroy);
  return js_promise;
}

void
gum_quick_promise_discard (GumQuickPromise * self,
                           JSValue take_js_promise)
{
  GumQuickVm * vm;
  GumQuickResource * serial_res = NULL;
  gboolean detached = FALSE;

  g_return_if_fail (self != NULL);

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL)
    return;

  if (!_gum_quick_vm_is_on_js_thread (vm))
  {
    gum_quick_vm_unref (vm);
    g_critical ("gum_quick_promise_discard() must be called on the VM JS thread");
    return;
  }

  detached = g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED);
  if (detached)
  {
    g_atomic_int_inc (&self->mem_refs);
    gum_quick_promise_source_watch_clear (self);
  }

  if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);
    JS_FreeValue (core->ctx, take_js_promise);
    if (detached)
    {
      serial_res = gum_quick_promise_take_serial_slot (self);
      gum_quick_promise_js_detach (self, core);
    }
    _gum_quick_scope_leave (&scope);
  }

  if (detached)
  {
    gum_quick_promise_mem_unref (self);
    gum_quick_promise_advance_serial_slot (vm, serial_res);
  }

  gum_quick_vm_unref (vm);
}

/* ── Settlement & Abandonment ────────────────────────────────────────────── */

static void
gum_quick_promise_abandon_job_free (gpointer data)
{
  gum_quick_promise_mem_unref (data);
}

static void
gum_quick_promise_do_abandon (GumQuickVm * vm,
                              gpointer data)
{
  GumQuickPromise * self = data;
  GumQuickCore * core = &vm->core;
  GumQuickScope scope;

  if (self->js_detached || g_atomic_int_get (&vm->unloaded) || vm->ctx == NULL)
    return;

  g_atomic_int_inc (&self->mem_refs);
  gum_quick_promise_source_watch_clear (self);

  _gum_quick_scope_enter (&scope, core);
  GumQuickResource * serial_res = gum_quick_promise_take_serial_slot (self);

  if (!self->js_detached && !core->flushing && _gum_quick_vm_is_live (vm))
  {
    JSContext * ctx = core->ctx;
    JSValue err = _gum_quick_error_new (ctx,
        "async host function abandoned Promise without resolving");

    if (JS_IsException (err))
    {
      JSValue exc = JS_GetException (ctx);
      if (JS_IsUncatchableError (exc))
      {
        JS_FreeValue (ctx, exc);
        gum_quick_promise_js_detach (self, core);
        goto done;
      }
      err = JS_IsUninitialized (exc) ? JS_UNDEFINED : exc;
    }

    if ((self->user_cancellable != NULL &&
         g_cancellable_is_cancelled (self->user_cancellable)) ||
        self->cancel_cause == GUM_CANCEL_CAUSE_TIMEOUT)
    {
      err = gum_quick_promise_resolve_cancel_error (self, ctx, core, err);
      if (JS_IsException (err))
      {
        JSValue exc = JS_GetException (ctx);
        if (JS_IsUncatchableError (exc))
        {
          JS_FreeValue (ctx, exc);
          gum_quick_promise_js_detach (self, core);
          goto done;
        }
        err = JS_IsUninitialized (exc) ? JS_UNDEFINED : exc;
      }
    }

    _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1, &err);
    JS_FreeValue (ctx, err);
  }

  gum_quick_promise_js_detach (self, core);

done:
  _gum_quick_scope_leave (&scope);
  gum_quick_promise_mem_unref (self);
  gum_quick_promise_advance_serial_slot (vm, serial_res);
}

static void
gum_quick_promise_settle_job_free (gpointer data)
{
  GumPromiseSettleJob * job = data;
  g_clear_pointer (&job->value, g_variant_unref);
  g_clear_pointer (&job->bytes, g_bytes_unref);
  g_clear_error (&job->error);
  g_free (job->error_message);
  gum_quick_promise_mem_unref (job->promise);
  g_slice_free (GumPromiseSettleJob, job);
}

static void
gum_quick_promise_do_settle (GumQuickVm * vm,
                             gpointer data)
{
  GumPromiseSettleJob * job = data;
  GumQuickPromise * self = job->promise;
  GumQuickCore * core = &vm->core;
  GumQuickScope scope;
  JSContext * ctx;

  if (self->js_detached || g_atomic_int_get (&vm->unloaded) || vm->ctx == NULL)
  {
    if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL &&
        job->has_js_value)
    {
      _gum_quick_scope_enter (&scope, core);
      JS_FreeValue (vm->ctx, job->js_value);
      _gum_quick_scope_leave (&scope);
    }
    return;
  }

  g_atomic_int_inc (&self->mem_refs);
  gum_quick_promise_source_watch_clear (self);

  if (self->user_data_destroy != NULL &&
      g_atomic_int_get (&self->user_refs) == 0)
  {
    GDestroyNotify destroy = self->user_data_destroy;
    gpointer ud = self->user_data;
    self->user_data_destroy = NULL;
    self->user_data = NULL;
    destroy (ud);
  }

  _gum_quick_scope_enter (&scope, core);
  ctx = core->ctx;
  GumQuickResource * serial_res = gum_quick_promise_take_serial_slot (self);

  if (!self->js_detached && !core->flushing && _gum_quick_vm_is_live (vm))
  {
    if (job->is_resolve)
    {
      JSValue arg;

      if (job->has_js_value)
        arg = job->js_value;
      else if (job->bytes != NULL)
        arg = gum_quick_bytes_to_js (ctx, job->bytes);
      else if (job->value != NULL)
        arg = gum_quick_variant_to_js (ctx, job->value);
      else
        arg = JS_UNDEFINED;

      if (JS_IsException (arg))
      {
        JSValue exc = JS_GetException (ctx);
        if (JS_IsUncatchableError (exc))
        {
          JS_FreeValue (ctx, exc);
        }
        else
        {
          if (JS_IsUninitialized (exc))
            exc = JS_UNDEFINED;
          _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
              &exc);
          JS_FreeValue (ctx, exc);
        }
      }
      else
      {
        _gum_quick_scope_call_void (&scope, self->resolve_fn, JS_UNDEFINED, 1,
            &arg);
        JS_FreeValue (ctx, arg);
      }
    }
    else
    {
      JSValue err;
      gboolean is_cancel_err = FALSE;

      if (job->has_js_value)
      {
        err = job->js_value;
        is_cancel_err = !job->skip_cancel_attribution &&
            !self->error_attributed &&
            ((self->user_cancellable != NULL &&
              g_cancellable_is_cancelled (self->user_cancellable)) ||
             self->cancel_cause == GUM_CANCEL_CAUSE_TIMEOUT);
      }
      else if (job->error != NULL)
      {
        GError * err_copy = g_error_copy (job->error);
        is_cancel_err = !job->skip_cancel_attribution &&
            !self->error_attributed &&
            g_error_matches (job->error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        err = _gum_quick_error_new_take_error (ctx, &err_copy);
      }
      else
      {
        err = _gum_quick_error_new (ctx,
            job->error_message != NULL ? job->error_message : "operation failed");
        is_cancel_err = !job->skip_cancel_attribution &&
            !self->error_attributed &&
            ((self->user_cancellable != NULL &&
              g_cancellable_is_cancelled (self->user_cancellable)) ||
             self->cancel_cause == GUM_CANCEL_CAUSE_TIMEOUT);
      }

      if (JS_IsException (err))
      {
        JSValue exc = JS_GetException (ctx);
        if (JS_IsUncatchableError (exc))
        {
          JS_FreeValue (ctx, exc);
          gum_quick_promise_js_detach (self, core);
          goto done;
        }
        err = JS_IsUninitialized (exc) ? JS_UNDEFINED : exc;
      }

      if (is_cancel_err)
      {
        err = gum_quick_promise_resolve_cancel_error (self, ctx, core, err);
        if (JS_IsException (err))
        {
          JSValue exc = JS_GetException (ctx);
          if (JS_IsUncatchableError (exc))
          {
            JS_FreeValue (ctx, exc);
            gum_quick_promise_js_detach (self, core);
            goto done;
          }
          err = JS_IsUninitialized (exc) ? JS_UNDEFINED : exc;
        }
      }

      _gum_quick_scope_call_void (&scope, self->reject_fn, JS_UNDEFINED, 1,
          &err);
      JS_FreeValue (ctx, err);
    }

    gum_quick_promise_js_detach (self, core);
  }
  else
  {
    if (job->has_js_value)
      JS_FreeValue (ctx, job->js_value);
    if (!self->js_detached)
      gum_quick_promise_js_detach (self, core);
  }

done:
  _gum_quick_scope_leave (&scope);
  gum_quick_promise_mem_unref (self);
  gum_quick_promise_advance_serial_slot (vm, serial_res);
}

static void
gum_quick_promise_schedule_settle (GumQuickPromise * self,
                                   gboolean is_resolve,
                                   GVariant * value,
                                   GBytes * bytes,
                                   gboolean take_bytes,
                                   const GError * error,
                                   const gchar * error_message)
{
  GumQuickVm * vm;

  if (value != NULL)
    g_variant_ref_sink (value);

  if (self == NULL)
  {
    g_clear_pointer (&value, g_variant_unref);
    if (take_bytes)
      g_clear_pointer (&bytes, g_bytes_unref);
    return;
  }

  if (!g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_SETTLING))
  {
    g_clear_pointer (&value, g_variant_unref);
    if (take_bytes)
      g_clear_pointer (&bytes, g_bytes_unref);
    return;
  }

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL || g_atomic_int_get (&vm->closed) || vm->js_context == NULL)
  {
    g_clear_pointer (&vm, gum_quick_vm_unref);
    g_clear_pointer (&value, g_variant_unref);
    if (take_bytes)
      g_clear_pointer (&bytes, g_bytes_unref);
    return;
  }

  if (_gum_quick_vm_is_on_js_thread (vm))
  {
    GError * err_copy = (error != NULL) ? g_error_copy (error) : NULL;
    gchar * msg_copy = (error == NULL && error_message != NULL)
        ? g_strdup (error_message) : NULL;
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = is_resolve,
      .has_js_value = FALSE,
      .js_value = JS_UNDEFINED,
      .value = value,
      .bytes = bytes,
      .error = err_copy,
      .error_message = msg_copy,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_settle,
        &stack_job);
    g_clear_error (&err_copy);
    g_free (msg_copy);
    g_clear_pointer (&value, g_variant_unref);
    if (take_bytes)
      g_clear_pointer (&bytes, g_bytes_unref);
  }
  else
  {
    GumPromiseSettleJob * job = g_slice_new0 (GumPromiseSettleJob);
    g_atomic_int_inc (&self->mem_refs);
    job->promise = self;
    job->is_resolve = is_resolve;
    job->js_value = JS_UNDEFINED;
    job->value = value;
    job->bytes = (bytes != NULL)
        ? (take_bytes ? bytes : g_bytes_ref (bytes))
        : NULL;
    job->error = (error != NULL) ? g_error_copy (error) : NULL;
    job->error_message = (error == NULL) ? g_strdup (error_message) : NULL;
    _gum_quick_vm_post_job (vm, gum_quick_promise_do_settle, job,
        gum_quick_promise_settle_job_free);
  }

  gum_quick_vm_unref (vm);
}

void
gum_quick_promise_resolve (GumQuickPromise * self,
                           GVariant * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, value, NULL, FALSE, NULL, NULL);
}

void
gum_quick_promise_resolve_va (GumQuickPromise * self,
                              const gchar * format,
                              ...)
{
  GVariant * value = NULL;

  if (format != NULL && format[0] != '\0')
  {
    va_list ap;
    va_start (ap, format);
    value = g_variant_new_va (format, NULL, &ap);
    va_end (ap);
  }

  gum_quick_promise_resolve (self, value);
}

void
gum_quick_promise_resolve_bytes (GumQuickPromise * self,
                                 GBytes * value)
{
  gum_quick_promise_schedule_settle (self, TRUE, NULL, value, FALSE, NULL, NULL);
}

void
gum_quick_promise_resolve_take_bytes (GumQuickPromise * self,
                                      GBytes * take_value)
{
  gum_quick_promise_schedule_settle (self, TRUE, NULL, take_value, TRUE, NULL,
      NULL);
}

static void
gum_quick_promise_settle_js_sync (GumQuickPromise * self,
                                  gboolean is_resolve,
                                  JSValue value,
                                  GError ** error,
                                  gboolean skip_cancel_attribution)
{
  GumQuickVm * vm;

  if (self == NULL)
  {
    if (error != NULL)
      g_clear_error (error);
    return;
  }

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm == NULL)
  {
    if (error != NULL)
      g_clear_error (error);
    return;
  }

  if (!_gum_quick_vm_is_on_js_thread (vm))
  {
    gum_quick_vm_unref (vm);
    if (error != NULL)
      g_clear_error (error);
    g_critical ("gum_quick_promise_*_js() must be called on the VM JS thread");
    return;
  }

  if (!g_atomic_int_compare_and_exchange (&self->state,
      GUM_PROMISE_PENDING, GUM_PROMISE_SETTLING))
  {
    if (!g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL && error == NULL)
    {
      GumQuickScope scope;
      _gum_quick_scope_enter (&scope, &vm->core);
      JS_FreeValue (vm->ctx, value);
      _gum_quick_scope_leave (&scope);
    }
    if (error != NULL)
      g_clear_error (error);
    gum_quick_vm_unref (vm);
    return;
  }

  if (!g_atomic_int_get (&vm->closed) && vm->js_context != NULL)
  {
    GError * taken_err = (error != NULL) ? g_steal_pointer (error) : NULL;
    GumPromiseSettleJob stack_job = {
      .promise = self,
      .is_resolve = is_resolve,
      .has_js_value = (taken_err == NULL),
      .skip_cancel_attribution = skip_cancel_attribution,
      .js_value = value,
      .value = NULL,
      .bytes = NULL,
      .error = taken_err,
      .error_message = NULL,
    };
    _gum_quick_vm_run_on_js_context (vm, gum_quick_promise_do_settle,
        &stack_job);
    g_clear_error (&taken_err);
  }
  else
  {
    if (error != NULL)
      g_clear_error (error);
  }

  gum_quick_vm_unref (vm);
}

void
gum_quick_promise_resolve_js (GumQuickPromise * self,
                              JSValue value)
{
  gum_quick_promise_settle_js_sync (self, TRUE, value, NULL, FALSE);
}

void
gum_quick_promise_reject (GumQuickPromise * self,
                          const GError * error)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL, FALSE, error,
      (error == NULL) ? "operation failed" : NULL);
}

void
gum_quick_promise_reject_literal (GumQuickPromise * self,
                                  const gchar * message)
{
  gum_quick_promise_schedule_settle (self, FALSE, NULL, NULL, FALSE, NULL,
      message);
}

void
gum_quick_promise_reject_js (GumQuickPromise * self,
                             JSValue error)
{
  gum_quick_promise_settle_js_sync (self, FALSE, error, NULL, FALSE);
}

void
gum_quick_promise_reject_take_error (GumQuickPromise * self,
                                     GError ** error)
{
  GError * taken = (error != NULL) ? g_steal_pointer (error) : NULL;
  GumQuickVm * vm;

  if (self == NULL)
  {
    g_clear_error (&taken);
    return;
  }

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);
  if (vm != NULL && _gum_quick_vm_is_on_js_thread (vm))
  {
    gum_quick_vm_unref (vm);
    if (taken != NULL)
      gum_quick_promise_settle_js_sync (self, FALSE, JS_UNDEFINED, &taken, FALSE);
    else
      gum_quick_promise_reject_literal (self, "operation failed");
    return;
  }
  g_clear_pointer (&vm, gum_quick_vm_unref);

  gum_quick_promise_reject (self, taken);
  g_clear_error (&taken);
}

/* ── Layer 0: Generalized FLAG_SERIALIZED Async Scheduler ────────────────── */

static void
gum_quick_serial_op_clear_cancel_source (GumQuickSerialOp * op)
{
  if (op->cancel_source != NULL)
  {
    g_source_destroy (op->cancel_source);
    g_source_unref (op->cancel_source);
    op->cancel_source = NULL;
  }
}

static void
gum_quick_serial_op_cancel_queued (GumQuickSerialOp * op)
{
  GError * err = NULL;

  gum_quick_serial_op_clear_cancel_source (op);

  if (op->in_serial_queue && op->resource != NULL &&
      op->resource->serial_queue != NULL)
  {
    g_queue_unlink (op->resource->serial_queue, &op->queue_link);
    op->in_serial_queue = FALSE;
  }

  g_set_error_literal (&err, G_IO_ERROR, G_IO_ERROR_CANCELLED,
      "operation cancelled");
  gum_quick_promise_reject_take_error (op->promise, &err);
  gum_quick_promise_unref (op->promise);
  g_clear_pointer (&op->resource, gum_quick_resource_unref);
  g_slice_free (GumQuickSerialOp, op);
}

static gboolean
gum_quick_serial_op_on_queued_cancel (GCancellable * cancellable,
                                      gpointer user_data)
{
  GumQuickSerialOp * op = user_data;
  GumQuickVm * vm = _gum_quick_vm_anchor_get (op->promise->vm_anchor);
  (void) cancellable;
  if (vm != NULL)
    g_rec_mutex_lock (&vm->scope_mutex);
  gum_quick_serial_op_cancel_queued (op);
  if (vm != NULL)
  {
    g_rec_mutex_unlock (&vm->scope_mutex);
    gum_quick_vm_unref (vm);
  }
  return G_SOURCE_REMOVE;
}

static void
gum_quick_resource_cancel_serial_queue (GumQuickResource * self)
{
  if (self == NULL || self->serial_queue == NULL)
    return;

  while (self->serial_queue->head != NULL)
  {
    GumQuickSerialOp * op = self->serial_queue->head->data;
    gum_quick_serial_op_cancel_queued (op);
  }
}

static void
gum_quick_resource_advance_serial_queue (GumQuickResource * res)
{
  if (res == NULL)
    return;

  if ((res->priv_flags & GUM_RES_PRIV_SERIAL_ADVANCING) != 0)
  {
    res->priv_flags &= ~GUM_RES_PRIV_SERIAL_BUSY;
    return;
  }

  gum_quick_resource_ref (res);
  res->priv_flags |= GUM_RES_PRIV_SERIAL_ADVANCING;

  for (;;)
  {
    GumQuickSerialOp * next;
    GumQuickPromise * p;
    GumQuickAsyncStartFunc start_fn;
    GumQuickVm * vm;
    GMainContext * js_ctx;
    gboolean pushed = FALSE;

    if (res->serial_queue == NULL || res->serial_queue->head == NULL)
    {
      res->priv_flags &= ~GUM_RES_PRIV_SERIAL_BUSY;
      break;
    }

    next = res->serial_queue->head->data;

    if (!gum_quick_resource_is_open (res) ||
        g_cancellable_is_cancelled (
            gum_quick_promise_get_cancellable (next->promise)))
    {
      gum_quick_serial_op_cancel_queued (next);
      continue;
    }

    gum_quick_serial_op_clear_cancel_source (next);
    g_queue_unlink (res->serial_queue, &next->queue_link);
    next->in_serial_queue = FALSE;

    p = next->promise;
    start_fn = next->start_fn;
    g_clear_pointer (&next->resource, gum_quick_resource_unref);
    g_slice_free (GumQuickSerialOp, next);

    res->priv_flags |= GUM_RES_PRIV_SERIAL_BUSY;
    p->serial_slot_held = TRUE;

    vm = _gum_quick_vm_anchor_get (p->vm_anchor);
    js_ctx = (vm != NULL) ? vm->js_context : NULL;
    if (js_ctx != NULL && g_main_context_get_thread_default () != js_ctx)
    {
      g_main_context_push_thread_default (js_ctx);
      pushed = TRUE;
    }

    start_fn (p, res->handle, p->user_data);

    if (pushed)
      g_main_context_pop_thread_default (js_ctx);
    g_clear_pointer (&vm, gum_quick_vm_unref);

    if ((res->priv_flags & GUM_RES_PRIV_SERIAL_BUSY) != 0)
      break;
  }

  res->priv_flags &= ~GUM_RES_PRIV_SERIAL_ADVANCING;
  gum_quick_resource_unref (res);
}

static void
gum_quick_promise_dispatch_async (GumQuickPromise * p,
                                  GMainContext * js_ctx,
                                  GumQuickAsyncStartFunc start_fn)
{
  GumQuickResource * resource = p->resource;

  if (resource != NULL &&
      (resource->flags & GUM_QUICK_RESOURCE_FLAG_SERIALIZED) != 0)
  {
    if ((resource->priv_flags & GUM_RES_PRIV_SERIAL_BUSY) == 0)
    {
      resource->priv_flags |= GUM_RES_PRIV_SERIAL_BUSY;
      p->serial_slot_held = TRUE;
      start_fn (p, resource->handle, p->user_data);
    }
    else
    {
      GumQuickSerialOp * op = g_slice_new0 (GumQuickSerialOp);
      op->promise = p;
      op->resource = gum_quick_resource_ref (resource);
      op->start_fn = start_fn;
      op->queue_link.data = op;

      if (resource->serial_queue == NULL)
        resource->serial_queue = g_queue_new ();
      g_queue_push_tail_link (resource->serial_queue, &op->queue_link);
      op->in_serial_queue = TRUE;

      op->cancel_source = g_cancellable_source_new (
          gum_quick_promise_get_cancellable (p));
      g_source_set_priority (op->cancel_source, G_PRIORITY_HIGH);
      g_source_set_callback (op->cancel_source,
          G_SOURCE_FUNC (gum_quick_serial_op_on_queued_cancel), op, NULL);
      g_source_attach (op->cancel_source, js_ctx);
    }
  }
  else
  {
    start_fn (p, (resource != NULL) ? resource->handle : NULL, p->user_data);
  }
}

JSValue
gum_quick_call_submit_async (GumQuickCall * call,
                             const GumQuickPromiseOptions * options,
                             gpointer op_data,
                             GDestroyNotify op_data_destroy,
                             GumQuickAsyncStartFunc start_fn)
{
  GumQuickPromise * p = NULL;
  JSValue js_promise;

  if (call == NULL || call->vm == NULL || start_fn == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    g_return_val_if_reached (JS_EXCEPTION);
  }

  js_promise = gum_quick_call_new_promise (call, options, &p);
  if (p == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    return js_promise;
  }

  if (op_data != NULL || op_data_destroy != NULL)
    gum_quick_promise_set_user_data (p, op_data, op_data_destroy);

  gum_quick_promise_dispatch_async (p, call->vm->js_context, start_fn);
  return js_promise;
}

/* ── Layer 1: First-Class GLib / GIO GAsyncReadyCallback Bridge ──────────── */

static gboolean
gum_quick_js_error_is_cancelled (JSContext * ctx,
                                 JSValueConst exc)
{
  JSAtom code_atom, domain_atom;
  JSPropertyDescriptor desc;
  gboolean is_ecanceled = FALSE;
  gboolean is_gio_domain = FALSE;
  int r;

  if (!JS_IsObject (exc))
    return FALSE;

  code_atom = JS_NewAtom (ctx, "code");
  if (code_atom == JS_ATOM_NULL)
  {
    if (JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  r = JS_GetOwnProperty (ctx, &desc, exc, code_atom);
  JS_FreeAtom (ctx, code_atom);
  if (r > 0)
  {
    if ((desc.flags & JS_PROP_GETSET) == 0 && JS_IsString (desc.value))
    {
      const char * s = JS_ToCString (ctx, desc.value);
      if (s != NULL)
      {
        is_ecanceled = (strcmp (s, "ECANCELED") == 0);
        JS_FreeCString (ctx, s);
      }
      else if (JS_HasException (ctx))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
    }
    JS_FreeValue (ctx, desc.value);
    JS_FreeValue (ctx, desc.getter);
    JS_FreeValue (ctx, desc.setter);
  }
  else if (r < 0 && JS_HasException (ctx))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }

  if (!is_ecanceled)
    return FALSE;

  domain_atom = JS_NewAtom (ctx, "domain");
  if (domain_atom == JS_ATOM_NULL)
  {
    if (JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  r = JS_GetOwnProperty (ctx, &desc, exc, domain_atom);
  JS_FreeAtom (ctx, domain_atom);
  if (r > 0)
  {
    if ((desc.flags & JS_PROP_GETSET) == 0 && JS_IsString (desc.value))
    {
      const char * s = JS_ToCString (ctx, desc.value);
      if (s != NULL)
      {
        is_gio_domain = (strcmp (s, "g-io-error-quark") == 0);
        JS_FreeCString (ctx, s);
      }
      else if (JS_HasException (ctx))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
    }
    JS_FreeValue (ctx, desc.value);
    JS_FreeValue (ctx, desc.getter);
    JS_FreeValue (ctx, desc.setter);
  }
  else if (r < 0 && JS_HasException (ctx))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }

  return is_gio_domain;
}

JSValue
gum_quick_promise_throw_error_with_prop (GumQuickPromise * promise,
                                         JSContext * ctx,
                                         GError ** error,
                                         const gchar * prop_name,
                                         JSValue prop_val)
{
  JSValue err;
  gboolean is_cancel = FALSE;

  g_return_val_if_fail (ctx != NULL && prop_name != NULL, JS_EXCEPTION);

  if (JS_IsException (prop_val))
  {
    if (error != NULL)
      g_clear_error (error);
    return JS_EXCEPTION;
  }

  if (error != NULL && *error != NULL)
    is_cancel = g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  if (promise != NULL && is_cancel &&
      promise->cancel_cause == GUM_CANCEL_CAUSE_TIMEOUT)
  {
    g_clear_error (error);
    err = gum_quick_timeout_error_new (ctx);
  }
  else if (promise != NULL && is_cancel &&
      !JS_IsUndefined (promise->user_signal) && promise->core != NULL)
  {
    JSValue reason = JS_UNDEFINED;
    if (gum_quick_signal_get_abort_reason (ctx, promise->core,
        promise->user_signal, &reason))
    {
      g_clear_error (error);
      err = gum_quick_abort_error_new (ctx, reason);
      JS_FreeValue (ctx, reason);
    }
    else if (JS_HasException (ctx))
    {
      g_clear_error (error);
      JS_FreeValue (ctx, prop_val);
      return JS_EXCEPTION;
    }
    else
    {
      err = _gum_quick_error_new_take_error (ctx, error);
    }
  }
  else if (error != NULL && *error != NULL)
  {
    err = _gum_quick_error_new_take_error (ctx, error);
  }
  else
  {
    err = _gum_quick_error_new (ctx, "operation failed");
  }

  if (JS_IsException (err))
  {
    JS_FreeValue (ctx, prop_val);
    return JS_EXCEPTION;
  }

  if (JS_DefinePropertyValueStr (ctx, err, prop_name, prop_val,
      JS_PROP_C_W_E) < 0)
  {
    JS_FreeValue (ctx, err);
    return JS_EXCEPTION;
  }

  if (promise != NULL)
    promise->error_attributed = TRUE;

  return JS_Throw (ctx, err);
}

static void
gum_quick_promise_settle_finish_result (GumQuickPromise * self,
                                        GumQuickCore * core,
                                        JSContext * ctx,
                                        JSValue val,
                                        GumQuickResource ** serial_res_slot)
{
  if (JS_IsException (val))
  {
    JSValue exc = JS_GetException (ctx);
    if (JS_IsUncatchableError (exc))
    {
      JS_FreeValue (ctx, exc);
      if (g_atomic_int_compare_and_exchange (&self->state,
              GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED))
      {
        if (serial_res_slot != NULL && *serial_res_slot == NULL)
          *serial_res_slot = gum_quick_promise_take_serial_slot (self);
        gum_quick_promise_source_watch_clear (self);
        gum_quick_promise_js_detach (self, core);
      }
      return;
    }

    if (JS_IsUninitialized (exc))
      exc = JS_UNDEFINED;

    if (!self->error_attributed && gum_quick_js_error_is_cancelled (ctx, exc))
    {
      exc = gum_quick_promise_resolve_cancel_error (self, ctx, core, exc);
      if (JS_IsException (exc))
      {
        JSValue uncatch = JS_GetException (ctx);
        if (JS_IsUncatchableError (uncatch))
        {
          JS_FreeValue (ctx, uncatch);
          if (g_atomic_int_compare_and_exchange (&self->state,
                  GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED))
          {
            if (serial_res_slot != NULL && *serial_res_slot == NULL)
              *serial_res_slot = gum_quick_promise_take_serial_slot (self);
            gum_quick_promise_source_watch_clear (self);
            gum_quick_promise_js_detach (self, core);
          }
          return;
        }
        exc = JS_IsUninitialized (uncatch) ? JS_UNDEFINED : uncatch;
      }
    }

    if (serial_res_slot != NULL && *serial_res_slot == NULL)
      *serial_res_slot = gum_quick_promise_take_serial_slot (self);
    gum_quick_promise_settle_js_sync (self, FALSE, exc, NULL, TRUE);
  }
  else
  {
    if (serial_res_slot != NULL && *serial_res_slot == NULL)
      *serial_res_slot = gum_quick_promise_take_serial_slot (self);
    gum_quick_promise_resolve_js (self, val);
  }
}

void
gum_quick_promise_gio_callback (GObject * source_object,
                                GAsyncResult * result,
                                gpointer promise)
{
  GumQuickPromise * self = promise;
  GumQuickGioOp * gio;
  GumQuickVm * vm;

  g_return_if_fail (self != NULL && self->gio_op != NULL);
  gio = self->gio_op;

  vm = _gum_quick_vm_anchor_get (self->vm_anchor);

  if (vm != NULL && !g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;
    GumQuickResource * serial_res = NULL;

    _gum_quick_scope_enter (&scope, core);

    if (!core->flushing && _gum_quick_vm_is_live (vm) &&
        !self->js_detached &&
        g_atomic_int_get (&self->state) == GUM_PROMISE_PENDING)
    {
      JSContext * ctx = core->ctx;
      JSValue val;

      self->error_attributed = FALSE;
      val = gio->finish_fn (self, ctx, source_object, result, self->user_data);
      gum_quick_promise_settle_finish_result (self, core, ctx, val,
          &serial_res);
    }
    else
    {
      if (gio->abort_fn != NULL)
        gio->abort_fn (source_object, result, self->user_data);

      if (g_atomic_int_compare_and_exchange (&self->state,
              GUM_PROMISE_PENDING, GUM_PROMISE_DETACHED))
      {
        serial_res = gum_quick_promise_take_serial_slot (self);
        gum_quick_promise_source_watch_clear (self);
        gum_quick_promise_js_detach (self, core);
      }
    }

    gum_quick_promise_unref (self);
    _gum_quick_scope_leave (&scope);
    gum_quick_promise_advance_serial_slot (vm, serial_res);
  }
  else
  {
    if (gio->abort_fn != NULL)
      gio->abort_fn (source_object, result, self->user_data);
    gum_quick_promise_unref (self);
  }

  g_clear_pointer (&vm, gum_quick_vm_unref);
}

static void
gum_quick_gio_submit_trampoline (GumQuickPromise * promise,
                                 gpointer handle,
                                 gpointer op_data)
{
  GumQuickGioOp * gio = promise->gio_op;
  gio->start_fn (promise->resource, handle, op_data,
      gum_quick_promise_get_cancellable (promise),
      gum_quick_promise_gio_callback, promise);
}

JSValue
gum_quick_call_new_gio_promise (GumQuickCall * call,
                                const GumQuickPromiseOptions * options,
                                GumQuickGioFinishFunc finish_fn,
                                GumQuickGioAbortFunc abort_fn,
                                gpointer op_data,
                                GDestroyNotify op_data_destroy,
                                GCancellable ** out_cancellable,
                                gpointer * out_gio_data)
{
  GumQuickPromiseOptions eff = { 0 };
  GumQuickPromise * p = NULL;
  JSValue js_promise;
  GumQuickGioOp * gio;

  if (out_cancellable != NULL)
    *out_cancellable = NULL;
  if (out_gio_data != NULL)
    *out_gio_data = NULL;

  if (call == NULL || call->vm == NULL || finish_fn == NULL ||
      out_gio_data == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    g_return_val_if_reached (JS_EXCEPTION);
  }

  if (options != NULL)
    eff = *options;
  eff.flags |= GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH;

  js_promise = gum_quick_call_new_promise (call, &eff, &p);
  if (p == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    return js_promise;
  }

  if (op_data != NULL || op_data_destroy != NULL)
    gum_quick_promise_set_user_data (p, op_data, op_data_destroy);

  gio = g_slice_new0 (GumQuickGioOp);
  gio->finish_fn = finish_fn;
  gio->abort_fn = abort_fn;
  p->gio_op = gio;

  if (out_cancellable != NULL)
    *out_cancellable = gum_quick_promise_get_cancellable (p);
  *out_gio_data = p;
  return js_promise;
}

JSValue
gum_quick_call_submit_gio (GumQuickCall * call,
                           const GumQuickPromiseOptions * options,
                           GumQuickGioStartFunc start_fn,
                           GumQuickGioFinishFunc finish_fn,
                           GumQuickGioAbortFunc abort_fn,
                           gpointer op_data,
                           GDestroyNotify op_data_destroy)
{
  GumQuickPromiseOptions eff = { 0 };
  GumQuickPromise * p = NULL;
  JSValue js_promise;
  GumQuickGioOp * gio;

  if (call == NULL || call->vm == NULL || start_fn == NULL ||
      finish_fn == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    g_return_val_if_reached (JS_EXCEPTION);
  }

  if (options != NULL)
    eff = *options;
  eff.flags |= GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH;

  js_promise = gum_quick_call_new_promise (call, &eff, &p);
  if (p == NULL)
  {
    if (op_data_destroy != NULL)
      op_data_destroy (op_data);
    return js_promise;
  }

  if (op_data != NULL || op_data_destroy != NULL)
    gum_quick_promise_set_user_data (p, op_data, op_data_destroy);

  gio = g_slice_new0 (GumQuickGioOp);
  gio->start_fn = start_fn;
  gio->finish_fn = finish_fn;
  gio->abort_fn = abort_fn;
  p->gio_op = gio;

  gum_quick_promise_dispatch_async (p, call->vm->js_context,
      gum_quick_gio_submit_trampoline);
  return js_promise;
}

/* ── GLib GTask Thread-Pool Runner (Built on Layer 0) ────────────────────── */

static void
gum_quick_thread_job_destroy_data (GumQuickThreadJob * job)
{
  if (job->task_data_destroy != NULL)
  {
    GDestroyNotify destroy = job->task_data_destroy;
    gpointer data = job->task_data;
    job->task_data_destroy = NULL;
    job->task_data = NULL;
    destroy (data);
  }
}

static void
gum_quick_thread_job_free (gpointer ptr)
{
  GumQuickThreadJob * job = ptr;
  gum_quick_thread_job_destroy_data (job);
  g_clear_pointer (&job->resource, gum_quick_resource_unref);
  g_slice_free (GumQuickThreadJob, job);
}

static void
gum_quick_thread_job_worker (GTask * gtask,
                             gpointer source_object,
                             gpointer task_data,
                             GCancellable * cancellable)
{
  GumQuickThreadJob * job = task_data;
  GError * error = NULL;
  gpointer handle;
  gboolean ok;

  (void) source_object;

  if (g_cancellable_set_error_if_cancelled (cancellable, &error))
  {
    g_task_return_error (gtask, error);
    return;
  }

  handle = (job->resource != NULL) ? job->resource->handle : NULL;
  ok = job->work_fn (handle, job->task_data, cancellable, &error);
  if (!ok)
  {
    if (error == NULL)
    {
      g_set_error_literal (&error, GUM_ERROR, GUM_ERROR_FAILED,
          "async work failed");
    }
    g_task_return_error (gtask, error);
    return;
  }

  g_task_return_boolean (gtask, TRUE);
}

static void
gum_quick_thread_job_on_ready (GObject * source_object,
                               GAsyncResult * result,
                               gpointer user_data)
{
  GumQuickThreadJob * job = user_data;
  GumQuickPromise * p = job->promise;
  GumQuickResource * res = job->resource;
  GumQuickResource * serial_res = NULL;
  GError * error = NULL;
  gboolean ok;
  GumQuickVm * vm;

  (void) source_object;

  ok = g_task_propagate_boolean (G_TASK (result), &error);
  vm = _gum_quick_vm_anchor_get (p->vm_anchor);

  if (vm != NULL && !g_atomic_int_get (&vm->unloaded) && vm->ctx != NULL)
  {
    GumQuickCore * core = &vm->core;
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);
    serial_res = gum_quick_promise_take_serial_slot (p);

    if (ok && !core->flushing && _gum_quick_vm_is_live (vm) &&
        !p->js_detached)
    {
      if (job->finish_fn != NULL)
      {
        JSValue val;
        p->error_attributed = FALSE;
        val = job->finish_fn (p, core->ctx,
            (res != NULL) ? res->handle : NULL, job->task_data);
        /* Always destroy task_data on JS thread before settling & microtasks. */
        gum_quick_thread_job_destroy_data (job);
        gum_quick_promise_settle_finish_result (p, core, core->ctx, val,
            &serial_res);
      }
      else
      {
        gum_quick_thread_job_destroy_data (job);
        gum_quick_promise_resolve_js (p, JS_UNDEFINED);
      }
    }
    else
    {
      gum_quick_thread_job_destroy_data (job);
      if (error == NULL)
      {
        g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "VM is unloading");
      }
      gum_quick_promise_reject_take_error (p, &error);
    }

    gum_quick_promise_unref (p);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    gum_quick_thread_job_destroy_data (job);
    g_clear_error (&error);
    gum_quick_promise_unref (p);
  }

  gum_quick_promise_advance_serial_slot (vm, serial_res);
  g_clear_pointer (&vm, gum_quick_vm_unref);
}

static void
gum_quick_thread_job_start (GumQuickPromise * promise,
                            gpointer handle,
                            gpointer op_data)
{
  GumQuickThreadJob * job = op_data;
  GumQuickVm * vm;
  GMainContext * js_ctx;
  gboolean pushed = FALSE;
  GTask * gtask;

  (void) handle;
  job->promise = promise; /* takes ownership of the 1 user_ref */

  vm = _gum_quick_vm_anchor_get (promise->vm_anchor);
  g_assert (vm != NULL && vm->js_context != NULL);
  js_ctx = vm->js_context;

  if (g_main_context_get_thread_default () != js_ctx)
  {
    g_main_context_push_thread_default (js_ctx);
    pushed = TRUE;
  }

  gtask = g_task_new (NULL, gum_quick_promise_get_cancellable (promise),
      gum_quick_thread_job_on_ready, job);
  g_task_set_check_cancellable (gtask, FALSE);
  g_task_set_task_data (gtask, job, NULL);
  g_task_run_in_thread (gtask, gum_quick_thread_job_worker);
  g_object_unref (gtask);

  if (pushed)
    g_main_context_pop_thread_default (js_ctx);

  gum_quick_vm_unref (vm);
}

JSValue
gum_quick_call_run_in_thread (GumQuickCall * call,
                              const GumQuickPromiseOptions * options,
                              gpointer task_data,
                              GDestroyNotify task_data_destroy,
                              GumQuickAsyncWorkFunc work_fn,
                              GumQuickAsyncFinishFunc finish_fn)
{
  GumQuickPromiseOptions eff = { 0 };
  GumQuickThreadJob * job;

  if (call == NULL || call->vm == NULL || work_fn == NULL)
  {
    if (task_data_destroy != NULL)
      task_data_destroy (task_data);
    g_return_val_if_reached (JS_EXCEPTION);
  }

  if (options != NULL)
    eff = *options;
  eff.flags |= GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH;

  job = g_slice_new0 (GumQuickThreadJob);
  job->resource = (eff.resource != NULL)
      ? gum_quick_resource_ref (eff.resource)
      : NULL;
  job->task_data = task_data;
  job->task_data_destroy = task_data_destroy;
  job->work_fn = work_fn;
  job->finish_fn = finish_fn;

  return gum_quick_call_submit_async (call, &eff, job,
      gum_quick_thread_job_free, gum_quick_thread_job_start);
}

/* ── Internal Thenable Await Helper (Used by eval & D-Bus Export) ────────── */

static void
gum_quick_await_state_finalize (gpointer data)
{
  GumQuickAwaitState * st = data;

  if (!st->done && st->on_abandoned != NULL)
    st->on_abandoned (st->user_data);
}

static void
gum_quick_await_state_release (void * opaque)
{
  g_rc_box_release_full (opaque, gum_quick_await_state_finalize);
}

static JSValue
gum_quick_await_on_settled (JSContext * ctx,
                            JSValueConst this_val,
                            int argc,
                            JSValueConst * argv,
                            int magic,
                            void * opaque)
{
  GumQuickAwaitState * st = opaque;
  JSValueConst val = (argc > 0) ? argv[0] : JS_UNDEFINED;

  (void) this_val;

  if (!st->done)
  {
    st->done = TRUE;
    st->on_settled (ctx, val, magic != 0, st->user_data);
  }
  return JS_UNDEFINED;
}

GumQuickAwaitResult
_gum_quick_promise_await (JSContext * ctx,
                          JSValueConst val,
                          GumQuickPromiseSettledFunc on_settled,
                          GumQuickPromiseAbandonedFunc on_abandoned,
                          gpointer user_data)
{
  gboolean is_promise;
  JSValue then_fn = JS_UNDEFINED;
  GumQuickAwaitState * st;
  JSValue on_ok, on_err, chained;
  GumQuickAwaitResult res = GUM_QUICK_AWAIT_ATTACHED;

  if (!JS_IsObject (val))
    return GUM_QUICK_AWAIT_NOT_THENABLE;

  is_promise = JS_IsPromise (val);
  if (!is_promise)
  {
    then_fn = JS_GetPropertyStr (ctx, val, "then");
    if (JS_IsException (then_fn))
      return GUM_QUICK_AWAIT_ERROR;
    if (!JS_IsFunction (ctx, then_fn))
    {
      JS_FreeValue (ctx, then_fn);
      return GUM_QUICK_AWAIT_NOT_THENABLE;
    }
  }

  st = g_rc_box_new0 (GumQuickAwaitState);
  st->on_settled = on_settled;
  st->on_abandoned = on_abandoned;
  st->user_data = user_data;

  on_ok = _gum_quick_new_c_closure (ctx, gum_quick_await_on_settled, NULL,
      gum_quick_await_state_release, 1, 0, g_rc_box_acquire (st));
  if (JS_IsException (on_ok))
  {
    st->done = TRUE;
    st->on_abandoned = NULL;
    g_rc_box_release (st);
    JS_FreeValue (ctx, then_fn);
    return GUM_QUICK_AWAIT_ERROR;
  }

  on_err = _gum_quick_new_c_closure (ctx, gum_quick_await_on_settled, NULL,
      gum_quick_await_state_release, 1, 1, g_rc_box_acquire (st));
  if (JS_IsException (on_err))
  {
    st->done = TRUE;
    st->on_abandoned = NULL;
    JS_FreeValue (ctx, on_ok);
    g_rc_box_release (st);
    JS_FreeValue (ctx, then_fn);
    return GUM_QUICK_AWAIT_ERROR;
  }

  if (is_promise)
  {
    chained = JS_PromiseThen (ctx, val, on_ok, on_err);
  }
  else
  {
    JSValue args[2] = { on_ok, on_err };
    chained = JS_Call (ctx, then_fn, val, 2, args);
  }

  if (JS_IsException (chained))
  {
    if (!st->done)
    {
      st->done = TRUE;
      st->on_abandoned = NULL;
      st->user_data = NULL;
      res = GUM_QUICK_AWAIT_ERROR;
    }
    else
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }
  else
  {
    JS_FreeValue (ctx, chained);
  }

  JS_FreeValue (ctx, on_ok);
  JS_FreeValue (ctx, on_err);
  JS_FreeValue (ctx, then_fn);
  g_rc_box_release_full (st, gum_quick_await_state_finalize);
  return res;
}
