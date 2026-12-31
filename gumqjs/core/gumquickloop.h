/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — Event loop, microtask pump, JS timers & managed GSource layer
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_LOOP_H__
#define __GUM_QUICK_LOOP_H__

#include "gumquickcore.h"

/* Per-turn microtask job cap before yielding back to GMainContext. */
#define GUM_QUICK_MAX_JOBS_PER_TURN 10000

G_BEGIN_DECLS

typedef void (* GumQuickSourceCancelFunc) (GumQuickSource * source,
    gpointer user_data);

struct _GumQuickLoopState
{
  GumQuickCore * core;

  GHashTable * scheduled_callbacks; /* guint id -> GumQuickScheduledCallback* */
  guint next_callback_id;

  GSource * pending_jobs_source;    /* G_PRIORITY_LOW deferred microtask pump */
  GQueue deferred_sources;          /* GSource* queued during active Scope */
  GQueue active_sources;            /* intrusive GumQuickSource nodes */
};

G_GNUC_INTERNAL void _gum_quick_loop_init (GumQuickLoopState * self,
    GumQuickCore * core, JSContext * ctx, JSValue global_obj);
G_GNUC_INTERNAL void _gum_quick_loop_populate_bootstrap (
    GumQuickLoopState * self, JSContext * ctx, JSValue prim);
G_GNUC_INTERNAL void _gum_quick_loop_flush (GumQuickLoopState * self);
G_GNUC_INTERNAL void _gum_quick_loop_dispose (GumQuickLoopState * self);
G_GNUC_INTERNAL void _gum_quick_loop_finalize (GumQuickLoopState * self);

G_GNUC_INTERNAL void _gum_quick_loop_drain_io (GumQuickCore * core);

/* Shared GSource + GClosure + dynamic-priority GCancellable + GumQuickScope
 * attachment engine used by both public gum_quick_source_attach() and
 * gum_quick_promise_watch_source(). Always consumes @source and @user_data. */
G_GNUC_INTERNAL GumQuickSource * _gum_quick_source_attach_internal (
    GumQuickVm * vm, GSource * source, GCancellable * cancellable,
    gboolean track_in_loop, gboolean keep_alive,
    GumQuickSourceFunc callback, GumQuickSourceCancelFunc on_cancel,
    gpointer user_data, GDestroyNotify destroy);

G_END_DECLS

#endif
