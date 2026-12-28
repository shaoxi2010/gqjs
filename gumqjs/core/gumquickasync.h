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
typedef struct _GumQuickAsyncTask GumQuickAsyncTask;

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

struct _GumQuickAsyncTask
{
  GumQuickCore * core;
  GumQuickResource * resource;
  JSValue wrapper;
  GumQuickCancelLink cancel;
  JSValue resolve_fn;
  JSValue reject_fn;
  gpointer user_data;
  GDestroyNotify user_data_destroy;
};

/* Pure GCancellable cascade + AbortSignal error attribution (shared with GumQuickPromise) */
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

/* Unified async task handle (static & resource-bound operations) */
G_GNUC_INTERNAL GumQuickAsyncTask * _gum_quick_async_task_new (
    GumQuickCore * core, GumQuickAsyncCancel * cancel, JSValue * out_promise);
G_GNUC_INTERNAL GumQuickAsyncTask * _gum_quick_async_task_new_for_resource (
    GumQuickResource * resource, GumQuickAsyncCancel * cancel,
    JSValue * out_promise);
G_GNUC_INTERNAL void _gum_quick_async_task_set_data (GumQuickAsyncTask * self,
    gpointer user_data, GDestroyNotify destroy);
G_GNUC_INTERNAL void _gum_quick_async_task_resolve (GumQuickAsyncTask * self,
    JSValue val);
G_GNUC_INTERNAL void _gum_quick_async_task_reject (GumQuickAsyncTask * self,
    JSValue err);
G_GNUC_INTERNAL void _gum_quick_async_task_reject_error (
    GumQuickAsyncTask * self, GError ** error);
G_GNUC_INTERNAL void _gum_quick_async_task_reject_error_with_prop (
    GumQuickAsyncTask * self, GError ** error, JSAtom prop_atom,
    JSValue prop_val);

G_END_DECLS

#endif
