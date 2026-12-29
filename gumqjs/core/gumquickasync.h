/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_ASYNC_H__
#define __GUM_QUICK_ASYNC_H__

#include "gumquickresource.h"

G_BEGIN_DECLS

typedef struct _GumQuickCancelLink GumQuickCancelLink;
typedef struct _GumQuickSourceWatch GumQuickSourceWatch;

typedef enum
{
  GUM_PROMISE_PENDING = 0,
  GUM_PROMISE_SETTLING,
  GUM_PROMISE_DETACHED,
  GUM_PROMISE_ABANDONED,
} GumQuickPromiseState;

struct _GumQuickCancelLink
{
  GCancellable * cancellable;
  GCancellable * parent;
  GCancellable * user;
  gulong parent_handler_id;
  gulong user_handler_id;
  JSValue signal;
  gboolean owns_signal;
  gboolean owns_cancellable;
};

struct _GumQuickPromise
{
  gint user_refs;                    /* atomic: external ref/unref; 0 triggers ABANDONED */
  gint mem_refs;                     /* atomic: user token + active_promises + in-flight jobs */
  gint state;                        /* atomic GumQuickPromiseState */
  guint16 flags;                     /* GumQuickPromiseFlags */
  guint8 js_detached;                /* JS thread: JSValues freed & unlinked from active_promises */
  guint8 holds_core_pin;             /* JS thread: idempotent guard for _gum_quick_core_unpin */

  GWeakRef vm_ref;                   /* cross-thread routing */
  GumQuickCore * core;               /* JS thread fast path */
  GList link;                        /* intrusive node (data=self) in core->active_promises */

  GumQuickResource * resource;       /* optional: owns 1 C ref + 1 pending ticket */
  GumQuickCancelLink cancel;         /* embedded GCancellable cascade + AbortSignal attribution */
  GumQuickSourceWatch * source_watch;/* optional: attach_source slot (independent of user_data) */

  JSValue resolve_fn;                /* JS thread only */
  JSValue reject_fn;                 /* JS thread only */

  gpointer user_data;                /* optional native op state */
  GDestroyNotify user_data_destroy;  /* called outside JS scope after inputs captured */
};

/* Pure GCancellable cascade + AbortSignal error attribution */
G_GNUC_INTERNAL void _gum_quick_cancel_link_init (GumQuickCancelLink * link,
    GCancellable * parent);
G_GNUC_INTERNAL void _gum_quick_cancel_link_attach_async (
    GumQuickCancelLink * link, GumQuickCore * core,
    GumQuickAsyncCancel * cancel);
G_GNUC_INTERNAL JSValue _gum_quick_cancel_link_resolve_error (
    GumQuickCancelLink * link, JSContext * ctx, GumQuickCore * core,
    JSValue orig_err);
G_GNUC_INTERNAL void _gum_quick_cancel_link_clear (GumQuickCancelLink * link,
    JSContext * ctx, GumQuickCore * core);

/* VM-wide active promises lifecycle (owned by GumQuickCore) */
G_GNUC_INTERNAL void _gum_quick_promises_init (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_promises_flush (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_promises_dispose (GumQuickCore * core);

/* Internal fast-path Promise constructors & helpers for bindings/ */
typedef JSValue (* GumQuickPromiseBuildFunc) (JSContext * ctx,
    GumQuickCore * core, gpointer build_data);

G_GNUC_INTERNAL GumQuickPromise * _gum_quick_promise_new (
    GumQuickCore * core, GumQuickResource * resource,
    GumQuickAsyncCancel * cancel, guint32 flags, JSValue * out_promise);
G_GNUC_INTERNAL void _gum_quick_promise_complete_in_scope (
    GumQuickPromise * self, GumQuickPromiseBuildFunc build_fn,
    gpointer build_data);
G_GNUC_INTERNAL void _gum_quick_promise_reject_take_error (
    GumQuickPromise * self, GError ** error);
G_GNUC_INTERNAL void _gum_quick_promise_reject_error_with_prop (
    GumQuickPromise * self, GError ** error, JSAtom prop_atom,
    JSValue prop_val);

G_END_DECLS

#endif
