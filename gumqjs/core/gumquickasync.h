/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_ASYNC_H__
#define __GUM_QUICK_ASYNC_H__

#include "gumquickloop.h"
#include "gumquickresource.h"

G_BEGIN_DECLS

typedef struct _GumQuickGioOp GumQuickGioOp;

typedef enum
{
  GUM_PROMISE_PENDING = 0,
  GUM_PROMISE_SETTLING,
  GUM_PROMISE_DETACHED,
  GUM_PROMISE_ABANDONED,
} GumQuickPromiseState;

typedef enum
{
  GUM_CANCEL_CAUSE_NONE = 0,
  GUM_CANCEL_CAUSE_TIMEOUT,
} GumQuickCancelCause;

typedef enum
{
  GUM_QUICK_AWAIT_NOT_THENABLE = 0,
  GUM_QUICK_AWAIT_ATTACHED,
  GUM_QUICK_AWAIT_ERROR,
} GumQuickAwaitResult;

typedef void (* GumQuickPromiseSettledFunc) (JSContext * ctx,
    JSValueConst value, gboolean is_rejected, gpointer user_data);
typedef void (* GumQuickPromiseAbandonedFunc) (gpointer user_data);

struct _GumQuickAsyncState
{
  GQueue active_promises;

  JSClassID abort_signal_class;
  JSValue abort_signal_ctor;
  JSValue abort_internal_token;

  JSAtom atom_reason;
  JSAtom atom_signal;
  JSAtom atom_timeout;
};

struct _GumQuickPromise
{
  gint user_refs;                    /* atomic: external ref/unref; 0 triggers ABANDONED */
  gint mem_refs;                     /* atomic: user token + active_promises + in-flight jobs */
  gint state;                        /* atomic GumQuickPromiseState */
  guint16 flags;                     /* GumQuickPromiseFlags */
  guint8 js_detached;                /* JS thread: JSValues freed & unlinked from active_promises */
  guint8 holds_core_pin;             /* JS thread: idempotent guard for _gum_quick_core_unpin */
  guint8 serial_slot_held;           /* JS thread: owns resource's GUM_RES_PRIV_SERIAL_BUSY slot */
  guint8 error_attributed;           /* JS thread: set by gum_quick_promise_throw_error_with_prop */
  guint8 cancel_cause;               /* JS thread: GumQuickCancelCause (TIMEOUT first-cause lock) */

  GumQuickVmAnchor * vm_anchor;      /* thread-safe VM weak reference */
  GumQuickCore * core;               /* JS thread fast path */
  GList link;                        /* intrusive node (data=self) in async->active_promises */

  GumQuickResource * resource;       /* optional: owns 1 C ref + 1 pending ticket */

  /* Native cancellation & deadline state (directly owned by GumQuickPromise). */
  GCancellable * cancellable;        /* lazy when parent == user == NULL && !has_timeout */
  GCancellable * parent_cancellable;
  GCancellable * user_cancellable;
  gulong parent_handler_id;
  gulong user_handler_id;
  JSValue user_signal;
  GSource * timeout_source;
  gboolean has_user_cancel;          /* TRUE when caller passed { signal } or { timeout } */

  GumQuickSource * source_watch;     /* exclusive watch_source handle (not in loop->active_sources) */
  GumQuickGioOp * gio_op;            /* optional: GIO bridge finish/abort state */

  JSValue resolve_fn;                /* JS thread only */
  JSValue reject_fn;                 /* JS thread only */

  gpointer user_data;                /* optional native op state */
  GDestroyNotify user_data_destroy;  /* called outside JS scope after inputs captured */
};

/* Lifecycle of the Async + AbortSignal subsystem */
G_GNUC_INTERNAL void _gum_quick_async_init (GumQuickAsyncState * self,
    GumQuickCore * core, JSContext * ctx, JSValue global_obj);
G_GNUC_INTERNAL void _gum_quick_async_populate_bootstrap (
    GumQuickAsyncState * self, JSContext * ctx, JSValue prim);
G_GNUC_INTERNAL void _gum_quick_async_flush (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_async_dispose (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_async_finalize (GumQuickAsyncState * self);

/* Internal helpers for bindings/ & eval/dbus */
G_GNUC_INTERNAL gboolean _gum_quick_promise_has_user_cancel (
    const GumQuickPromise * self);
G_GNUC_INTERNAL void _gum_quick_promise_reject_take_error (
    GumQuickPromise * self, GError ** error);
G_GNUC_INTERNAL GumQuickAwaitResult _gum_quick_promise_await (JSContext * ctx,
    JSValueConst val, GumQuickPromiseSettledFunc on_settled,
    GumQuickPromiseAbandonedFunc on_abandoned, gpointer user_data);

G_END_DECLS

#endif
