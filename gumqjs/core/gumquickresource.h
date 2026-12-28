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

typedef struct _GumQuickResource GumQuickResource;

typedef enum
{
  GUM_QUICK_RESOURCE_OPEN = 0,
  GUM_QUICK_RESOURCE_CLOSING,
  GUM_QUICK_RESOURCE_CLOSED,
} GumQuickResourceState;

typedef void (* GumQuickResourceFlushFunc) (gpointer handle);
typedef void (* GumQuickResourceCloseFunc) (GumQuickResource * resource);

struct _GumQuickResource
{
  JSValue wrapper;
  gpointer handle;
  GDestroyNotify handle_destroy;
  GumQuickResourceFlushFunc on_flush;
  GCancellable * cancellable;
  GumQuickCore * core;

  GumQuickResource * parent;
  GSList * children;
  JSValue parent_pin;
  guint active_ops;

  GumQuickResourceState state;
  gboolean close_started;
  gboolean close_holds_parent;
  GumQuickResourceCloseFunc close_perform;
  JSValue close_pin;
  GSList * close_waiters;
};

/* VM-wide resource table lifecycle (owned by GumQuickCore) */
G_GNUC_INTERNAL void _gum_quick_resources_init (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_resources_flush (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_resources_dispose (GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_resources_finalize (GumQuickCore * core);

/* Resource registration, lookup, hierarchy, and finalization */
G_GNUC_INTERNAL GumQuickResource * _gum_quick_resource_new (
    GumQuickCore * core, JSValue wrapper, gpointer handle,
    GDestroyNotify handle_destroy);
G_GNUC_INTERNAL GumQuickResource * _gum_quick_resource_lookup (
    GumQuickCore * core, gpointer handle);
G_GNUC_INTERNAL void _gum_quick_resource_set_parent (
    GumQuickResource * child, GumQuickResource * parent);
G_GNUC_INTERNAL void _gum_quick_resource_set_flush_hook (
    GumQuickResource * self, GumQuickResourceFlushFunc on_flush);
G_GNUC_INTERNAL void _gum_quick_resource_finalize (JSRuntime * rt, JSValue val);

/* Hierarchical in-flight operation tracking & open gate */
G_GNUC_INTERNAL gboolean _gum_quick_resource_is_open (
    const GumQuickResource * self);
G_GNUC_INTERNAL void _gum_quick_resource_retain_op (GumQuickResource * self);
G_GNUC_INTERNAL void _gum_quick_resource_release_op (GumQuickResource * self);

/* Unified sync/async draining close state machine */
G_GNUC_INTERNAL JSValue _gum_quick_resource_close (GumQuickResource * self,
    GumQuickResourceCloseFunc perform, JSValue closed_value);
G_GNUC_INTERNAL void _gum_quick_resource_finish_close (GumQuickResource * self,
    JSValue result, GError ** error);

G_END_DECLS

#endif
