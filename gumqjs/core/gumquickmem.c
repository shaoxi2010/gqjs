/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — unified QuickJS-NG + external ArrayBuffer memory service
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickvm-priv.h"

#include <stdlib.h>
#include <string.h>

#if defined (__APPLE__)
#include <malloc/malloc.h>
#elif defined (__linux__) || defined (__ANDROID__) || defined (__CYGWIN__) || \
    defined (__GLIBC__) || defined (__wasi__) || defined (_MSC_VER)
#include <malloc.h>
#elif defined (__FreeBSD__)
#include <malloc_np.h>
#endif

static inline gsize
gum_mem_load (const gsize * field)
{
#if defined (_MSC_VER)
  return (gsize) g_atomic_pointer_get ((gpointer *) field);
#else
  return __atomic_load_n (field, __ATOMIC_RELAXED);
#endif
}

static inline void
gum_mem_store (gsize * field,
               gsize value)
{
#if defined (_MSC_VER)
  g_atomic_pointer_set ((gpointer *) field, (gpointer) value);
#else
  __atomic_store_n (field, value, __ATOMIC_RELAXED);
#endif
}

static size_t
gum_quick_mem_def_usable_size (const void * ptr)
{
  if (ptr == NULL)
    return 0;
#if defined (__APPLE__)
  return malloc_size (ptr);
#elif defined (_WIN32)
  return _msize ((void *) ptr);
#elif defined (__linux__) || defined (__ANDROID__) || defined (__CYGWIN__) || \
    defined (__FreeBSD__) || defined (__GLIBC__) || defined (__wasi__)
  return malloc_usable_size ((void *) ptr);
#else
  return 0;
#endif
}

static inline void
gum_quick_mem_update_peaks (GumQuickMemState * self,
                            gsize js_bytes,
                            gsize ext_bytes)
{
  gsize total = (ext_bytes <= G_MAXSIZE - js_bytes)
      ? (js_bytes + ext_bytes)
      : G_MAXSIZE;

  if (js_bytes > self->js_peak_bytes)
    gum_mem_store (&self->js_peak_bytes, js_bytes);
  if (total > self->peak_total_bytes)
    gum_mem_store (&self->peak_total_bytes, total);
}

static inline gboolean
gum_quick_mem_quota_exceeded (const GumQuickMemState * self,
                              gsize add_bytes)
{
  gsize used, hard_limit;

  if (self->memory_limit == 0 || self->runtime_destroying)
    return FALSE;

  /* Once JSRuntime is live, JS_SetMemoryLimit() enforces exact logical JS heap
   * limits while rt->mf retains a 16 KiB emergency headroom so QuickJS's
   * JS_ThrowOutOfMemory() can allocate InternalError + 4 KiB arena instead of
   * degrading the thrown exception to JS_NULL. */
  hard_limit = self->memory_limit;
  if (self->runtime_ready)
  {
    const gsize oom_headroom = 16 * 1024;
    hard_limit = (hard_limit <= G_MAXSIZE - oom_headroom)
        ? (hard_limit + oom_headroom)
        : G_MAXSIZE;
  }

  used = self->js_malloc_bytes + self->external_bytes;
  return add_bytes > hard_limit || used > hard_limit - add_bytes;
}

static inline void
gum_quick_mem_sync_qjs_limit (GumQuickMemState * self,
                              JSRuntime * rt)
{
  gsize budget;

  if (self == NULL || self->memory_limit == 0 ||
      self->runtime_destroying || rt == NULL)
    return;

  /* QuickJS treats limit == 0 as unlimited; clamp exhausted budget to 1 byte. */
  budget = (self->memory_limit > self->external_bytes)
      ? (self->memory_limit - self->external_bytes)
      : (gsize) 1;
  JS_SetMemoryLimit (rt, budget);
}

/*
 * Backing JSMallocFunctions installed via JS_NewRuntime3.
 * RED LINE: NEVER call JS_RunGC() inside allocator callbacks — QuickJS allocates
 * while internal shapes/atoms/objects are unrooted on the C stack.
 */

static void *
gum_quick_mem_calloc (void * opaque,
                      size_t count,
                      size_t size)
{
  GumQuickMemState * self = opaque;
  size_t req;
  void * ptr;
  gsize usable, next_js;

  if (count == 0 || size == 0)
    return NULL;
  if (size > G_MAXSIZE / count)
    return NULL;

  req = count * size;
  if (gum_quick_mem_quota_exceeded (self, req))
    return NULL;

  ptr = (self->backing != NULL)
      ? self->backing->js_calloc (self->backing_opaque, count, size)
      : calloc (count, size);
  if (ptr == NULL)
    return NULL;

  usable = self->usable_size_fn (ptr);
  next_js = self->js_malloc_bytes + usable;
  gum_mem_store (&self->js_malloc_bytes, next_js);
  gum_mem_store (&self->js_malloc_count, self->js_malloc_count + 1);
  gum_quick_mem_update_peaks (self, next_js, self->external_bytes);

  return ptr;
}

static void *
gum_quick_mem_malloc (void * opaque,
                      size_t size)
{
  GumQuickMemState * self = opaque;
  void * ptr;
  gsize usable, next_js;

  if (size == 0)
    return NULL;

  if (gum_quick_mem_quota_exceeded (self, size))
    return NULL;

  ptr = (self->backing != NULL)
      ? self->backing->js_malloc (self->backing_opaque, size)
      : malloc (size);
  if (ptr == NULL)
    return NULL;

  usable = self->usable_size_fn (ptr);
  next_js = self->js_malloc_bytes + usable;
  gum_mem_store (&self->js_malloc_bytes, next_js);
  gum_mem_store (&self->js_malloc_count, self->js_malloc_count + 1);
  gum_quick_mem_update_peaks (self, next_js, self->external_bytes);

  return ptr;
}

static void
gum_quick_mem_free (void * opaque,
                    void * ptr)
{
  GumQuickMemState * self = opaque;
  gsize usable, next_js;

  if (ptr == NULL)
    return;

  usable = self->usable_size_fn (ptr);
  if (self->backing != NULL)
    self->backing->js_free (self->backing_opaque, ptr);
  else
    free (ptr);

  next_js = (self->js_malloc_bytes >= usable)
      ? (self->js_malloc_bytes - usable)
      : 0;
  gum_mem_store (&self->js_malloc_bytes, next_js);
  if (self->js_malloc_count > 0)
    gum_mem_store (&self->js_malloc_count, self->js_malloc_count - 1);
}

static void *
gum_quick_mem_realloc (void * opaque,
                       void * ptr,
                       size_t size)
{
  GumQuickMemState * self = opaque;
  gsize old_usable, new_usable, next_js;
  void * new_ptr;

  if (ptr == NULL)
    return gum_quick_mem_malloc (opaque, size);

  if (size == 0)
  {
    gum_quick_mem_free (opaque, ptr);
    return NULL;
  }

  old_usable = self->usable_size_fn (ptr);
  if (size > old_usable && gum_quick_mem_quota_exceeded (self, size - old_usable))
    return NULL;

  new_ptr = (self->backing != NULL)
      ? self->backing->js_realloc (self->backing_opaque, ptr, size)
      : realloc (ptr, size);
  if (new_ptr == NULL)
    return NULL;

  new_usable = self->usable_size_fn (new_ptr);
  next_js = (self->js_malloc_bytes >= old_usable)
      ? (self->js_malloc_bytes - old_usable + new_usable)
      : new_usable;
  gum_mem_store (&self->js_malloc_bytes, next_js);
  gum_quick_mem_update_peaks (self, next_js, self->external_bytes);

  return new_ptr;
}

gboolean
_gum_quick_mem_init (GumQuickMemState * self,
                     const GumQuickVmOptions * options,
                     GError ** error)
{
  memset (self, 0, sizeof (*self));
  self->pinned_ab_atom = JS_ATOM_NULL;

  if (options != NULL && options->allocator != NULL)
  {
    const JSMallocFunctions * a = options->allocator;
    if (a->js_calloc == NULL || a->js_malloc == NULL ||
        a->js_free == NULL || a->js_realloc == NULL ||
        a->js_malloc_usable_size == NULL)
    {
      g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "Custom allocator must provide js_calloc, js_malloc, js_free, js_realloc, and js_malloc_usable_size");
      return FALSE;
    }
    self->backing = a;
    self->backing_opaque = options->allocator_opaque;
    self->usable_size_fn = a->js_malloc_usable_size;
  }
  else
  {
    self->usable_size_fn = gum_quick_mem_def_usable_size;
  }

  self->memory_limit = (options != NULL) ? options->memory_limit_bytes : 0;
  self->base_gc_threshold = (options != NULL && options->gc_threshold_bytes > 0)
      ? options->gc_threshold_bytes
      : (gsize) (256 * 1024);
  self->external_gc_threshold = self->base_gc_threshold;

  return TRUE;
}

JSRuntime *
_gum_quick_mem_new_runtime (GumQuickMemState * self)
{
  JSMallocFunctions mf = {
    .js_calloc = gum_quick_mem_calloc,
    .js_malloc = gum_quick_mem_malloc,
    .js_free = gum_quick_mem_free,
    .js_realloc = gum_quick_mem_realloc,
    .js_malloc_usable_size = self->usable_size_fn,
  };
  JSRuntimeOptions rt_opts = {
    .version = JS_RUNTIME_OPTIONS_VERSION,
    .malloc_functions = &mf,
    .malloc_opaque = self,
  };
  JSRuntime * rt;

  rt = JS_NewRuntime3 (&rt_opts);
  if (rt != NULL)
  {
    self->runtime_ready = TRUE;
    if (self->memory_limit > 0)
      gum_quick_mem_sync_qjs_limit (self, rt);
  }

  return rt;
}

void
_gum_quick_mem_dispose (GumQuickMemState * self,
                        JSContext * ctx)
{
  if (self->pinned_ab_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->pinned_ab_atom);
    self->pinned_ab_atom = JS_ATOM_NULL;
  }
}

void
_gum_quick_mem_get_usage (const GumQuickMemState * self,
                          GumQuickMemoryUsage * out_usage)
{
  gsize js_bytes, ext_bytes;

  if (out_usage == NULL)
    return;

  js_bytes = gum_mem_load (&self->js_malloc_bytes);
  ext_bytes = gum_mem_load (&self->external_bytes);

  out_usage->js_malloc_bytes = js_bytes;
  out_usage->js_malloc_count = gum_mem_load (&self->js_malloc_count);
  out_usage->js_peak_bytes = gum_mem_load (&self->js_peak_bytes);
  out_usage->external_bytes = ext_bytes;
  out_usage->external_count = gum_mem_load (&self->external_count);
  out_usage->total_bytes = (ext_bytes <= G_MAXSIZE - js_bytes)
      ? (js_bytes + ext_bytes)
      : G_MAXSIZE;
  out_usage->peak_total_bytes = gum_mem_load (&self->peak_total_bytes);
  out_usage->memory_limit_bytes = gum_mem_load (&self->memory_limit);
}

void
gum_quick_vm_get_memory_usage (GumQuickVm * self,
                               GumQuickMemoryUsage * out_usage)
{
  g_return_if_fail (GUM_IS_QUICK_VM (self));
  g_return_if_fail (out_usage != NULL);

  _gum_quick_mem_get_usage (&self->mem_state, out_usage);
}

/* ── External ArrayBuffers & Pinned Transfer Guard ───────────────────────── */

typedef struct
{
  GumQuickCore * core;
  gsize size;
  GDestroyNotify destroy_notify;
  gpointer destroy_data;
  gboolean * freed_flag;
  gboolean accounted;
  gboolean allow_transfer;
} GumExternalBufMeta;

static inline void
gum_external_buf_release_backing (GumExternalBufMeta * meta)
{
  if (meta->destroy_notify != NULL)
    meta->destroy_notify (meta->destroy_data);
}

static void *
gum_external_ab_realloc (JSRuntime * rt,
                         void * opaque,
                         void * ptr,
                         size_t size)
{
  GumExternalBufMeta * meta = opaque;
  GumQuickCore * core;
  GumQuickMemState * mem;

  (void) rt;

  if (meta == NULL)
    return NULL;

  core = meta->core;
  mem = (core != NULL) ? core->mem : NULL;

  if (size > 0)
  {
    void * new_ptr;

    if (!meta->allow_transfer)
      return NULL;

    if (meta->accounted && mem != NULL && mem->memory_limit > 0 &&
        size > meta->size)
    {
      gsize delta = size - meta->size;
      gsize used = mem->js_malloc_bytes + mem->external_bytes;
      if (delta > mem->memory_limit || used > mem->memory_limit - delta)
        return NULL;
    }

    if (meta->destroy_notify == g_free && meta->destroy_data == ptr)
    {
      new_ptr = g_try_realloc (ptr, size);
      if (new_ptr == NULL)
        return NULL;
      meta->destroy_data = new_ptr;
    }
    else
    {
      new_ptr = g_try_malloc (size);
      if (new_ptr == NULL)
        return NULL;
      if (meta->size > 0 && ptr != NULL)
        memcpy (new_ptr, ptr, MIN (meta->size, size));
      gum_external_buf_release_backing (meta);
      meta->destroy_notify = g_free;
      meta->destroy_data = new_ptr;
    }
    if (size > meta->size)
      memset ((guint8 *) new_ptr + meta->size, 0, size - meta->size);

    if (meta->accounted && mem != NULL)
    {
      gsize next_ext = (mem->external_bytes >= meta->size)
          ? (mem->external_bytes - meta->size + size)
          : size;
      gum_mem_store (&mem->external_bytes, next_ext);
      gum_quick_mem_update_peaks (mem, mem->js_malloc_bytes, next_ext);
      gum_quick_mem_sync_qjs_limit (mem, core->rt);
    }
    meta->size = size;
    return new_ptr;
  }

  if (meta->freed_flag != NULL)
    *meta->freed_flag = TRUE;

  if (meta->accounted && mem != NULL)
  {
    gsize next_ext = (mem->external_bytes >= meta->size)
        ? (mem->external_bytes - meta->size)
        : 0;
    gum_mem_store (&mem->external_bytes, next_ext);
    if (mem->external_count > 0)
      gum_mem_store (&mem->external_count, mem->external_count - 1);
    if (next_ext < mem->external_gc_threshold / 2)
    {
      gsize floor = (mem->base_gc_threshold > 0)
          ? mem->base_gc_threshold
          : (gsize) (256 * 1024);
      mem->external_gc_threshold = MAX (floor, next_ext + (next_ext >> 1));
    }
    gum_quick_mem_sync_qjs_limit (mem, core->rt);
  }

  gum_external_buf_release_backing (meta);
  g_slice_free (GumExternalBufMeta, meta);
  return NULL;
}

static JSValue
gum_quick_throw_oom_with_headroom (JSContext * ctx,
                                   GumQuickCore * core)
{
  if (core != NULL && core->rt != NULL && core->mem != NULL)
  {
    GumQuickMemState * mem = core->mem;
    JS_SetMemoryLimit (core->rt, 0);
    JS_ThrowOutOfMemory (ctx);
    gum_quick_mem_sync_qjs_limit (mem, core->rt);
    return JS_EXCEPTION;
  }
  return JS_ThrowOutOfMemory (ctx);
}

JSValue
gum_quick_array_buffer_new_external (JSContext * ctx,
                                     gpointer data,
                                     gsize len,
                                     GDestroyNotify destroy,
                                     gpointer user_data,
                                     guint32 flags)
{
  gboolean accounted = (flags & GUM_QUICK_AB_FLAG_ACCOUNTED) != 0;
  gboolean readonly = (flags & GUM_QUICK_AB_FLAG_READONLY) != 0;
  gboolean allow_transfer = (flags & GUM_QUICK_AB_FLAG_PINNED) == 0 && !readonly;
  GumQuickCore * core;
  GumQuickMemState * mem;
  GumExternalBufMeta * meta;
  gboolean freed = FALSE;
  JSValue ab;

  if (ctx == NULL)
  {
    if (destroy != NULL)
      destroy (user_data);
    return JS_EXCEPTION;
  }

  /* Unconditionally takes ownership of @data / @user_data: every error or
   * len == 0 path invokes @destroy exactly once. */
  if (len == 0)
  {
    if (destroy != NULL)
      destroy (user_data);

    ab = JS_NewArrayBufferCopy (ctx, NULL, 0);
    if (!JS_IsException (ab) && readonly)
      JS_SetImmutableArrayBuffer (ab, true);
    return ab;
  }

  if (data == NULL)
  {
    if (destroy != NULL)
      destroy (user_data);
    return JS_ThrowTypeError (ctx, "external ArrayBuffer data must not be NULL");
  }

  core = JS_GetContextOpaque (ctx);
  mem = (core != NULL) ? core->mem : NULL;

  if (accounted && mem != NULL && core->rt != NULL)
  {
    gsize total_used = mem->js_malloc_bytes + mem->external_bytes;
    gboolean over_gc = (mem->external_gc_threshold > 0 &&
        len <= G_MAXSIZE - mem->external_bytes &&
        mem->external_bytes + len >= mem->external_gc_threshold);
    gboolean over_limit = (mem->memory_limit > 0 &&
        (len > mem->memory_limit || total_used > mem->memory_limit - len));

    if (!mem->in_external_gc && (over_gc || over_limit))
    {
      gsize floor = (mem->base_gc_threshold > 0)
          ? mem->base_gc_threshold
          : (gsize) (256 * 1024);
      mem->in_external_gc = TRUE;
      JS_RunGC (core->rt);
      mem->in_external_gc = FALSE;
      mem->external_gc_threshold = mem->external_bytes +
          MAX (floor, mem->external_bytes >> 1);
      total_used = mem->js_malloc_bytes + mem->external_bytes;
    }

    if (mem->memory_limit > 0 &&
        (len > mem->memory_limit || total_used > mem->memory_limit - len))
    {
      if (destroy != NULL)
        destroy (user_data);
      return gum_quick_throw_oom_with_headroom (ctx, core);
    }
  }

  meta = g_slice_new0 (GumExternalBufMeta);
  meta->core = core;
  meta->size = len;
  meta->destroy_notify = destroy;
  meta->destroy_data = user_data;
  meta->freed_flag = &freed;
  meta->accounted = (accounted && mem != NULL);
  meta->allow_transfer = allow_transfer;

  if (meta->accounted)
  {
    gsize next_ext = mem->external_bytes + len;
    gum_mem_store (&mem->external_bytes, next_ext);
    gum_mem_store (&mem->external_count, mem->external_count + 1);
    gum_quick_mem_update_peaks (mem, mem->js_malloc_bytes, next_ext);
    gum_quick_mem_sync_qjs_limit (mem, core->rt);
  }

  ab = JS_NewArrayBuffer (ctx, (uint8_t *) data, len, 0,
      gum_external_ab_realloc, meta, FALSE);
  if (!freed)
    meta->freed_flag = NULL;

  if (JS_IsException (ab))
  {
    gboolean was_oom = FALSE;
    if (meta->accounted && mem->memory_limit > 0 && core->rt != NULL)
    {
      JSValue exc = JS_GetException (ctx);
      was_oom = JS_IsNull (exc);
      if (!was_oom)
        JS_Throw (ctx, exc);
    }
    if (!freed)
      gum_external_ab_realloc (JS_GetRuntime (ctx), meta, data, 0);
    if (was_oom)
      return gum_quick_throw_oom_with_headroom (ctx, core);
    return JS_EXCEPTION;
  }

  if (readonly)
  {
    if (JS_SetImmutableArrayBuffer (ab, true) < 0)
    {
      JS_FreeValue (ctx, ab);
      return JS_ThrowTypeError (ctx, "failed to mark ArrayBuffer read-only");
    }
  }
  else if (!allow_transfer)
  {
    /* Only tag mutable pinned/mmap ABs so normal & immutable ABs keep native Shape. */
    if (mem == NULL || mem->pinned_ab_atom == JS_ATOM_NULL ||
        JS_DefinePropertyValue (ctx, ab, mem->pinned_ab_atom, JS_TRUE, 0) < 0)
    {
      gboolean has_exc = JS_HasException (ctx);
      JS_FreeValue (ctx, ab);
      return has_exc ? JS_EXCEPTION : JS_ThrowOutOfMemory (ctx);
    }
  }

  return ab;
}

JSValue
_gum_quick_array_buffer_new_take_slice (JSContext * ctx,
                                        GumQuickCore * core,
                                        gpointer * buf_slot,
                                        gsize alloc_size,
                                        gsize used_size)
{
  (void) core;

  if (used_size == 0 || *buf_slot == NULL)
    return JS_NewArrayBufferCopy (ctx, NULL, 0);

  if (used_size >= alloc_size / 2)
  {
    gpointer stolen = g_steal_pointer (buf_slot);
    gpointer shrunk = (used_size < alloc_size)
        ? g_try_realloc (stolen, used_size)
        : stolen;
    if (shrunk != NULL)
      stolen = shrunk;
    return gum_quick_array_buffer_new_external (ctx, stolen, used_size,
        g_free, stolen, GUM_QUICK_AB_FLAG_ACCOUNTED);
  }

  return JS_NewArrayBufferCopy (ctx, *buf_slot, used_size);
}

static JSValue
gum_quick_array_buffer_transfer_wrapper (JSContext * ctx,
                                         JSValueConst this_val,
                                         int argc,
                                         JSValueConst * argv,
                                         int magic,
                                         JSValue * func_data)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);

  (void) magic;

  if (core != NULL && core->mem != NULL &&
      core->mem->pinned_ab_atom != JS_ATOM_NULL &&
      JS_IsArrayBuffer (this_val))
  {
    JSPropertyDescriptor desc;
    int is_pinned = JS_GetOwnProperty (ctx, &desc, this_val,
        core->mem->pinned_ab_atom);
    if (is_pinned < 0)
      return JS_EXCEPTION;
    if (is_pinned > 0)
    {
      if (desc.flags & JS_PROP_GETSET)
      {
        JS_FreeValue (ctx, desc.getter);
        JS_FreeValue (ctx, desc.setter);
      }
      else
      {
        JS_FreeValue (ctx, desc.value);
      }
      return JS_ThrowTypeError (ctx, "cannot transfer a pinned ArrayBuffer");
    }
  }

  return JS_Call (ctx, func_data[0], this_val, argc, argv);
}

void
_gum_quick_mem_init_transfer_wrapper (JSContext * ctx,
                                      GumQuickMemState * self,
                                      JSValue global_obj)
{
  static const char * const methods[3] = {
    "transfer",
    "transferToFixedLength",
    "transferToImmutable",
  };
  JSValue ab_ctor, ab_proto;

  if (self->pinned_ab_atom == JS_ATOM_NULL)
  {
    JSValue sym = JS_NewPrivateSymbol (ctx, "gum.pinnedArrayBuffer");
    if (!JS_IsException (sym))
    {
      self->pinned_ab_atom = JS_ValueToAtom (ctx, sym);
      JS_FreeValue (ctx, sym);
    }
    else
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
  }

  ab_ctor = JS_GetPropertyStr (ctx, global_obj, "ArrayBuffer");
  if (!JS_IsObject (ab_ctor))
  {
    if (JS_IsException (ab_ctor))
      JS_FreeValue (ctx, JS_GetException (ctx));
    else
      JS_FreeValue (ctx, ab_ctor);
    return;
  }

  ab_proto = JS_GetPropertyStr (ctx, ab_ctor, "prototype");
  JS_FreeValue (ctx, ab_ctor);
  if (!JS_IsObject (ab_proto))
  {
    if (JS_IsException (ab_proto))
      JS_FreeValue (ctx, JS_GetException (ctx));
    else
      JS_FreeValue (ctx, ab_proto);
    return;
  }

  for (guint i = 0; i < G_N_ELEMENTS (methods); i++)
  {
    JSValue orig = JS_GetPropertyStr (ctx, ab_proto, methods[i]);
    if (JS_IsFunction (ctx, orig))
    {
      JSValue wrapped = JS_NewCFunctionData (ctx,
          gum_quick_array_buffer_transfer_wrapper, 0, (int) i, 1, &orig);
      if (!JS_IsException (wrapped))
      {
        if (JS_DefinePropertyValueStr (ctx, ab_proto, methods[i], wrapped,
            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 &&
            JS_HasException (ctx))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
      }
      else
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
    }
    else if (JS_IsException (orig))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeValue (ctx, orig);
  }

  JS_FreeValue (ctx, ab_proto);
}
