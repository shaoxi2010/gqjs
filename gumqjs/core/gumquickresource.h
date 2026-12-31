/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_RESOURCE_H__
#define __GUM_QUICK_RESOURCE_H__

#include "gumquickvalue.h"

G_BEGIN_DECLS

typedef enum
{
  GUM_QUICK_RESOURCE_OPEN = 0,
  GUM_QUICK_RESOURCE_CLOSING,
  GUM_QUICK_RESOURCE_CLOSED,
} GumQuickResourceState;

enum
{
  GUM_RES_PRIV_CANCEL_FIRED         = 1u << 0,
  GUM_RES_PRIV_CLOSE_STARTED        = 1u << 1,
  GUM_RES_PRIV_CLOSE_DELEGATED      = 1u << 2,
  GUM_RES_PRIV_HOLDS_PARENT_PENDING = 1u << 3,
  GUM_RES_PRIV_HOLDS_KEEP_ALIVE     = 1u << 4,
  GUM_RES_PRIV_IN_OPEN_Q            = 1u << 5,
  GUM_RES_PRIV_IN_CLOSING_Q         = 1u << 6,
  GUM_RES_PRIV_SERIAL_BUSY          = 1u << 7,
  GUM_RES_PRIV_SERIAL_ADVANCING     = 1u << 8,
};

typedef void (* GumQuickSerialCancelHook) (GumQuickResource * res);

struct _GumQuickResourceRegistry
{
  GQueue open_resources;
  GQueue closing_resources;
  GumQuickSerialCancelHook serial_cancel_hook;
};

struct _GumQuickResource
{
  gint ref_count;                    /* atomic: JS wrapper + children + promises + close_async */
  guint pending;                     /* JS thread: direct active promises + ticketed closing children */

  GumQuickCore * core;               /* JS thread fast path; cleared in _resources_dispose */
  GumQuickVmAnchor * vm_anchor;      /* thread-safe VM weak reference */
  gpointer handle;
  const GumQuickResourceOps * ops;

  guint8 state;                      /* GumQuickResourceState (never polluted by core->flushing) */
  guint16 priv_flags;                /* GUM_RES_PRIV_* bitmask */
  guint16 flags;                     /* GumQuickResourceFlags */
  gint close_finish_claimed;         /* atomic: prevents duplicate finish_close */

  GumQuickResource * parent;         /* immutable at construction, owns 1 C ref on parent */
  GSList * children;                 /* non-owning weak links; removed on child destroy */

  GCancellable * cancellable;        /* lazily created on first async op / get_cancellable() */
  GList link;                        /* intrusive node (data=self) for open/closing queues */
  GSList * close_waiters;            /* GumQuickCloseWaiter* list during async draining close */
  GQueue * serial_queue;             /* lazy FIFO queue when FLAG_SERIALIZED is set */
};

/* VM-wide resource queues lifecycle */
G_GNUC_INTERNAL void _gum_quick_resources_init (
    GumQuickResourceRegistry * self);
G_GNUC_INTERNAL void _gum_quick_resources_set_serial_cancel_hook (
    GumQuickResourceRegistry * self, GumQuickSerialCancelHook hook);
G_GNUC_INTERNAL gboolean _gum_quick_resources_has_closing (
    const GumQuickResourceRegistry * self);
G_GNUC_INTERNAL void _gum_quick_resources_flush (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_resources_dispose (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_resources_finalize (
    GumQuickResourceRegistry * self);

/* Internal fast-path constructors & helpers for bindings/ and host */
G_GNUC_INTERNAL GumQuickResource * _gum_quick_resource_new (
    GumQuickCore * core, JSValue wrapper, gpointer handle,
    const GumQuickResourceOps * ops, GumQuickResource * parent, guint32 flags);
G_GNUC_INTERNAL void _gum_quick_resource_finalizer (JSRuntime * rt,
    JSValue val);
G_GNUC_INTERNAL gboolean _gum_quick_resource_unwrap (JSContext * ctx,
    JSValueConst val, JSClassID class_id, GumQuickCore * core,
    gboolean require_open, GumQuickResource ** out_res, gpointer * out_handle);

/* Pending ticket accounting (O(1), JS thread only) */
G_GNUC_INTERNAL void _gum_quick_resource_retain_pending (
    GumQuickResource * self);
G_GNUC_INTERNAL void _gum_quick_resource_release_pending (
    GumQuickResource * self);

/* Internal close entry point for bindings/ */
G_GNUC_INTERNAL JSValue _gum_quick_resource_close_async (
    GumQuickResource * self, JSContext * ctx, JSValue closed_value);

G_END_DECLS

#endif
