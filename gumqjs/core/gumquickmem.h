/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — unified QuickJS-NG + external ArrayBuffer memory service
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_MEM_H__
#define __GUM_QUICK_MEM_H__

#include "gumquickcore.h"

G_BEGIN_DECLS

struct _GumQuickMemState
{
  const JSMallocFunctions * backing;
  void * backing_opaque;
  size_t (* usable_size_fn) (const void * ptr);

  gsize memory_limit;           /* 0 = unlimited; unified JS + external ABs */
  gsize base_gc_threshold;      /* initial GC threshold floor for external ABs */
  gsize external_gc_threshold;  /* adaptive external GC trigger watermark */

  gsize js_malloc_bytes;        /* O(1) live QuickJS backing allocator bytes */
  gsize js_malloc_count;        /* O(1) live QuickJS backing allocation blocks */
  gsize js_peak_bytes;          /* peak js_malloc_bytes */

  gsize external_bytes;         /* O(1) live accounted external ArrayBuffer bytes */
  gsize external_count;         /* O(1) live accounted external ArrayBuffer count */
  gsize peak_total_bytes;       /* peak (js_malloc_bytes + external_bytes) */

  gboolean in_external_gc;
  gboolean runtime_destroying;
  gboolean runtime_ready;

  JSAtom pinned_ab_atom;
};

G_GNUC_INTERNAL gboolean _gum_quick_mem_init (GumQuickMemState * self,
    const GumQuickVmOptions * options, GError ** error);
G_GNUC_INTERNAL JSRuntime * _gum_quick_mem_new_runtime (
    GumQuickMemState * self);
G_GNUC_INTERNAL void _gum_quick_mem_init_transfer_wrapper (JSContext * ctx,
    GumQuickMemState * self, JSValue global_obj);
G_GNUC_INTERNAL void _gum_quick_mem_dispose (GumQuickMemState * self,
    JSContext * ctx);
G_GNUC_INTERNAL void _gum_quick_mem_get_usage (const GumQuickMemState * self,
    GumQuickMemoryUsage * out_usage);

/* Internal zero-copy g_realloc shrink helper for oversized read buffers. */
G_GNUC_INTERNAL JSValue _gum_quick_array_buffer_new_take_slice (
    JSContext * ctx, GumQuickCore * core, gpointer * buf_slot,
    gsize alloc_size, gsize used_size);

G_END_DECLS

#endif
