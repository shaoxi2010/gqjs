/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020-2022 Francesco Tamagni <mrmacete@protonmail.ch>
 * Copyright (C) 2020 Marcus Mengs <mame8282@googlemail.com>
 * Copyright (C) 2021 Abdelrahman Eid <hot3eed@gmail.com>
 * Copyright (C) 2024 Simon Zuckerbraun <Simon_Zuckerbraun@trendmicro.com>
 * Copyright (C) 2026 Thanos Petsas <thanpetsas@gmail.com>
 * Copyright (C) 2026 Håvard Sørbø <havard@hsorbo.no>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickcore.h"

#include "gumquickmacros.h"

#include <string.h>

#ifndef GQJS_VERSION
# define GQJS_VERSION "0.2.0"
#endif

typedef struct _GumQuickFlushCallback GumQuickFlushCallback;
typedef struct _GumQuickUnhandledRejection GumQuickUnhandledRejection;

struct _GumQuickUnhandledRejection
{
  JSValue promise;
  JSValue reason;
};

struct _GumQuickFlushCallback
{
  GumQuickFlushNotify func;
  gpointer data;
  GDestroyNotify data_destroy;
};

static void gum_quick_core_on_promise_rejection (JSContext * ctx,
    JSValueConst promise, JSValueConst reason, bool is_handled, void * opaque);
static gboolean gum_quick_exception_is_interrupt (JSContext * ctx,
    JSValueConst exception);
static void gum_quick_core_notify_flushed (GumQuickCore * self,
    GumQuickFlushNotify func, gpointer data, GDestroyNotify data_destroy);
static void gum_quick_flush_callback_free (GumQuickFlushCallback * self);
static gboolean gum_quick_flush_callback_notify (GumQuickFlushCallback * self);

GUMJS_DECLARE_FUNCTION (gumjs_gc)
GUMJS_DECLARE_FUNCTION (gumjs_emit_log)
GUMJS_DECLARE_FUNCTION (gumjs_script_evaluate)
GUMJS_DECLARE_FUNCTION (gumjs_script_pin)
GUMJS_DECLARE_FUNCTION (gumjs_script_unpin)

static const JSCFunctionListEntry gumjs_core_root_entries[] =
{
  JS_CFUNC_DEF ("gc", 0, gumjs_gc),
};

static const JSCFunctionListEntry gumjs_core_prim_entries[] =
{
  JS_CFUNC_DEF ("emitLog", 2, gumjs_emit_log),
};

static const JSCFunctionListEntry gumjs_script_entries[] =
{
  JS_PROP_STRING_DEF ("runtime", "QJS", JS_PROP_C_W_E),
  JS_PROP_STRING_DEF ("version", GQJS_VERSION, JS_PROP_C_W_E),
  JS_CFUNC_DEF ("evaluate", 0, gumjs_script_evaluate),
  JS_CFUNC_DEF ("pin", 0, gumjs_script_pin),
  JS_CFUNC_DEF ("unpin", 0, gumjs_script_unpin),
};

JSContext *
_gum_quick_context_new (JSRuntime * rt)
{
  JSContext * ctx;

  if (rt == NULL)
    return NULL;

  ctx = JS_NewContextRaw (rt);
  if (ctx == NULL)
    return NULL;

  /* Omit AToB/DOMException to keep globalThis free of browser DOM globals. */
  if (JS_AddIntrinsicBaseObjects (ctx) ||
      JS_AddIntrinsicDate (ctx) ||
      JS_AddIntrinsicEval (ctx) ||
      JS_AddIntrinsicRegExp (ctx) ||
      JS_AddIntrinsicJSON (ctx) ||
      JS_AddIntrinsicProxy (ctx) ||
      JS_AddIntrinsicMapSet (ctx) ||
      JS_AddIntrinsicTypedArrays (ctx) ||
      JS_AddIntrinsicPromise (ctx) ||
      JS_AddIntrinsicWeakRef (ctx) ||
      JS_AddPerformance (ctx))
  {
    JS_FreeContext (ctx);
    return NULL;
  }

  return ctx;
}

void
_gum_quick_core_init (GumQuickCore * self,
                      GumQuickVm * vm,
                      GumQuickVmAnchor * vm_anchor,
                      JSContext * ctx,
                      JSValue global_obj,
                      GRecMutex * mutex,
                      GumQuickLogEmitter log_emitter,
                      GumQuickErrorEmitter error_emitter,
                      gpointer emitter_data,
                      GMainContext * js_context)
{
  JSRuntime * rt;
  JSValue obj;

  rt = JS_GetRuntime (ctx);

  self->vm = vm;
  self->vm_anchor = vm_anchor;
  self->rt = rt;
  self->ctx = ctx;
  self->js_context = js_context;
  self->mutex = mutex;

  self->module_data = g_hash_table_new (g_str_hash, g_str_equal);

  self->log_emitter = log_emitter;
  self->error_emitter = error_emitter;
  self->emitter_data = emitter_data;

  self->current_scope = NULL;
  self->scope_depth = 0;
  self->usage_count = 0;
  self->keepalive_count = 0;
  self->user_pin_count = 0;
  self->flushing = FALSE;
  self->drain_io_hook = NULL;
  self->flush_notify = NULL;
  self->flush_data = NULL;
  self->flush_data_destroy = NULL;

  self->in_exception_handler = FALSE;
  self->unhandled_rejections = g_hash_table_new (NULL, NULL);
  JS_SetHostPromiseRejectionTracker (rt,
      gum_quick_core_on_promise_rejection, self);

  self->error_ctor = JS_GetPropertyStr (ctx, global_obj, "Error");
  if (JS_IsException (self->error_ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    self->error_ctor = JS_UNDEFINED;
  }
  self->type_error_ctor = JS_GetPropertyStr (ctx, global_obj, "TypeError");
  if (JS_IsException (self->type_error_ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    self->type_error_ctor = JS_UNDEFINED;
  }
  self->range_error_ctor = JS_GetPropertyStr (ctx, global_obj, "RangeError");
  if (JS_IsException (self->range_error_ctor))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    self->range_error_ctor = JS_UNDEFINED;
  }

  self->sym_dispose_atom = JS_ATOM_NULL;
  self->sym_async_dispose_atom = JS_ATOM_NULL;
  {
    JSValue sym_ctor = JS_GetPropertyStr (ctx, global_obj, "Symbol");
    if (JS_IsObject (sym_ctor))
    {
      JSValue s_disp = JS_GetPropertyStr (ctx, sym_ctor, "dispose");
      if (JS_IsSymbol (s_disp))
        self->sym_dispose_atom = JS_ValueToAtom (ctx, s_disp);
      else if (JS_IsException (s_disp))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, s_disp);

      JSValue s_adisp = JS_GetPropertyStr (ctx, sym_ctor, "asyncDispose");
      if (JS_IsSymbol (s_adisp))
        self->sym_async_dispose_atom = JS_ValueToAtom (ctx, s_adisp);
      else if (JS_IsException (s_adisp))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, s_adisp);
    }
    else if (JS_IsException (sym_ctor))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeValue (ctx, sym_ctor);
  }

  JS_SetPropertyFunctionList (ctx, global_obj, gumjs_core_root_entries,
      G_N_ELEMENTS (gumjs_core_root_entries));

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_script_entries,
      G_N_ELEMENTS (gumjs_script_entries));
  JS_DefinePropertyValueStr (ctx, obj, "soabi",
      JS_NewString (ctx, gum_quick_get_soabi ()), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr (ctx, obj, "extSuffix",
      JS_NewString (ctx, gum_quick_get_ext_suffix ()), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr (ctx, global_obj, "Script", obj, JS_PROP_C_W_E);
}

void
_gum_quick_core_populate_bootstrap (GumQuickCore * self,
                                    JSContext * ctx,
                                    JSValue prim)
{
  (void) self;
  JS_SetPropertyFunctionList (ctx, prim, gumjs_core_prim_entries,
      G_N_ELEMENTS (gumjs_core_prim_entries));
}

gboolean
_gum_quick_core_flush_finish (GumQuickCore * self,
                              GumQuickFlushNotify flush_notify,
                              gpointer flush_data,
                              GDestroyNotify flush_data_destroy)
{
  gboolean done;

  /* Release any remaining Script.pin() keepalive contributions cleanly. */
  while (self->user_pin_count > 0)
  {
    self->user_pin_count--;
    _gum_quick_core_keepalive_dec (self);
  }

  self->flush_notify = flush_notify;
  self->flush_data = flush_data;
  self->flush_data_destroy = flush_data_destroy;

  done = self->usage_count == 1;
  if (done)
  {
    if (flush_data_destroy != NULL)
      flush_data_destroy (flush_data);

    self->flush_notify = NULL;
    self->flush_data = NULL;
    self->flush_data_destroy = NULL;
  }

  return done;
}

static void
gum_quick_core_notify_flushed (GumQuickCore * self,
                               GumQuickFlushNotify func,
                               gpointer data,
                               GDestroyNotify data_destroy)
{
  GumQuickFlushCallback * cb;
  GSource * source;

  cb = g_slice_new (GumQuickFlushCallback);
  cb->func = func;
  cb->data = data;
  cb->data_destroy = data_destroy;

  source = g_idle_source_new ();
  g_source_set_priority (source, G_PRIORITY_DEFAULT);
  g_source_set_callback (source, (GSourceFunc) gum_quick_flush_callback_notify,
      cb, (GDestroyNotify) gum_quick_flush_callback_free);
  g_source_attach (source, self->js_context);
  g_source_unref (source);
}

static void
gum_quick_flush_callback_free (GumQuickFlushCallback * self)
{
  if (self->data_destroy != NULL)
    self->data_destroy (self->data);

  g_slice_free (GumQuickFlushCallback, self);
}

static gboolean
gum_quick_flush_callback_notify (GumQuickFlushCallback * self)
{
  self->func (self->data);
  return FALSE;
}

void
_gum_quick_core_dispose (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;

  self->drain_io_hook = NULL;

  JS_SetHostPromiseRejectionTracker (self->rt, NULL, NULL);
  if (self->unhandled_rejections != NULL)
  {
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, self->unhandled_rejections);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      GumQuickUnhandledRejection * entry = value;
      JS_FreeValue (ctx, entry->promise);
      JS_FreeValue (ctx, entry->reason);
      g_slice_free (GumQuickUnhandledRejection, entry);
    }
    g_hash_table_remove_all (self->unhandled_rejections);
  }

  if (self->sym_dispose_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->sym_dispose_atom);
    self->sym_dispose_atom = JS_ATOM_NULL;
  }
  if (self->sym_async_dispose_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->sym_async_dispose_atom);
    self->sym_async_dispose_atom = JS_ATOM_NULL;
  }

  JS_FreeValue (ctx, self->error_ctor);
  self->error_ctor = JS_UNDEFINED;
  JS_FreeValue (ctx, self->type_error_ctor);
  self->type_error_ctor = JS_UNDEFINED;
  JS_FreeValue (ctx, self->range_error_ctor);
  self->range_error_ctor = JS_UNDEFINED;

  if (self->flush_data_destroy != NULL && self->flush_data != NULL)
  {
    GDestroyNotify destroy = g_steal_pointer (&self->flush_data_destroy);
    gpointer fdata = g_steal_pointer (&self->flush_data);
    self->flush_notify = NULL;
    destroy (fdata);
  }
  else
  {
    self->flush_notify = NULL;
    self->flush_data = NULL;
    self->flush_data_destroy = NULL;
  }
}

void
_gum_quick_core_finalize (GumQuickCore * self)
{
  g_clear_pointer (&self->unhandled_rejections, g_hash_table_unref);

  g_assert (self->current_scope == NULL);
  self->ctx = NULL;
  g_clear_pointer (&self->module_data, g_hash_table_unref);
}

void
_gum_quick_core_pin (GumQuickCore * self)
{
  self->usage_count++;
}

void
_gum_quick_core_unpin (GumQuickCore * self)
{
  self->usage_count--;
}

static gchar *
gum_quick_value_to_safe_string (JSContext * ctx,
                                JSValueConst val)
{
  const char * str;
  gchar * out;

  if (JS_IsSymbol (val))
  {
    JSValue desc = JS_GetPropertyStr (ctx, val, "description");
    if (JS_IsString (desc))
    {
      const char * d = JS_ToCString (ctx, desc);
      if (d != NULL)
      {
        out = g_strdup_printf ("Symbol(%s)", d);
        JS_FreeCString (ctx, d);
      }
      else
      {
        if (JS_HasException (ctx))
          JS_FreeValue (ctx, JS_GetException (ctx));
        out = g_strdup ("Symbol()");
      }
    }
    else
    {
      if (JS_IsException (desc))
        JS_FreeValue (ctx, JS_GetException (ctx));
      out = g_strdup ("Symbol()");
    }
    JS_FreeValue (ctx, desc);
    return out;
  }

  str = JS_ToCString (ctx, val);
  if (str != NULL)
  {
    out = g_strdup (str);
    JS_FreeCString (ctx, str);
    return out;
  }
  if (JS_HasException (ctx))
    JS_FreeValue (ctx, JS_GetException (ctx));

  return g_strdup (JS_IsObject (val) ? "[object Object]" : "<unprintable error>");
}

void
_gum_quick_core_on_unhandled_exception (GumQuickCore * self,
                                        JSValueConst exception)
{
  JSContext * ctx = self->ctx;
  gchar * description = NULL;
  gchar * stack = NULL;
  gchar * file_name = NULL;
  GumQuickErrorInfo info = { 0, };

  if (self->error_emitter == NULL ||
      self->in_exception_handler ||
      ctx == NULL ||
      _gum_quick_vm_is_exit_requested (self->vm))
    return;

  self->in_exception_handler = TRUE;

  description = gum_quick_value_to_safe_string (ctx, exception);
  info.message = description;

  {
    gboolean is_err = JS_IsError (exception);
    if (!is_err && !JS_IsUndefined (self->error_ctor))
    {
      int inst = JS_IsInstanceOf (ctx, exception, self->error_ctor);
      if (inst > 0)
        is_err = TRUE;
      else if (inst < 0)
        JS_FreeValue (ctx, JS_GetException (ctx));
    }

    if (is_err)
    {
      JSValue stack_val, file_val, line_val;

      /* Reading .stack first invokes Error.prepareStackTrace which populates
       * fileName / lineNumber / columnNumber on the Error instance. */
      stack_val = JS_GetPropertyStr (ctx, exception, "stack");
      if (JS_IsException (stack_val))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        if (!JS_IsUndefined (stack_val) && !JS_IsNull (stack_val))
          stack = gum_quick_value_to_safe_string (ctx, stack_val);
        JS_FreeValue (ctx, stack_val);
      }

      file_val = JS_GetPropertyStr (ctx, exception, "fileName");
      if (JS_IsException (file_val))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        if (!JS_IsUndefined (file_val) && !JS_IsNull (file_val))
          file_name = gum_quick_value_to_safe_string (ctx, file_val);
        JS_FreeValue (ctx, file_val);
      }

      line_val = JS_GetPropertyStr (ctx, exception, "lineNumber");
      if (JS_IsException (line_val))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        if (JS_IsNumber (line_val))
        {
          int32_t ln = 0;
          JSValue col_val;
          JS_ToInt32 (ctx, &ln, line_val);
          info.line_number = ln;

          col_val = JS_GetPropertyStr (ctx, exception, "columnNumber");
          if (JS_IsException (col_val))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
          else
          {
            if (JS_IsNumber (col_val))
            {
              int32_t cn = 0;
              JS_ToInt32 (ctx, &cn, col_val);
              info.column_number = cn;
            }
            JS_FreeValue (ctx, col_val);
          }
        }
        JS_FreeValue (ctx, line_val);
      }
    }
  }

  info.stack = stack;
  info.file_name = file_name;
  if (!_gum_quick_vm_is_exit_requested (self->vm))
    self->error_emitter (&info, self->emitter_data);

  g_free (file_name);
  g_free (stack);
  g_free (description);

  self->in_exception_handler = FALSE;
}

JSValue
_gum_quick_new_c_closure (JSContext * ctx,
                          JSCClosure * func,
                          const char * name,
                          JSCClosureFinalizerFunc * finalize,
                          int length,
                          int magic,
                          void * opaque)
{
  /* Passing name = NULL guarantees JS_NewCClosure never returns JS_EXCEPTION
   * after attaching @opaque, giving unconditional ownership transfer of @opaque. */
  JSValue fn = JS_NewCClosure (ctx, func, NULL, finalize, length, magic, opaque);
  if (JS_IsException (fn))
  {
    if (finalize != NULL)
      finalize (opaque);
    return JS_EXCEPTION;
  }

  if (JS_HasException (ctx))
  {
    JS_FreeValue (ctx, fn);
    return JS_EXCEPTION;
  }

  if (name != NULL && name[0] != '\0')
  {
    JSValue name_val = JS_NewString (ctx, name);
    if (JS_IsException (name_val) ||
        JS_DefinePropertyValueStr (ctx, fn, "name", name_val,
            JS_PROP_CONFIGURABLE) < 0)
    {
      JS_FreeValue (ctx, fn);
      return JS_EXCEPTION;
    }
  }

  return fn;
}

JSValue
_gum_quick_promise_resolve (JSContext * ctx,
                            JSValue val)
{
  JSValue promise = JS_NewSettledPromise (ctx, FALSE, val);
  JS_FreeValue (ctx, val);
  return promise;
}

JSValue
_gum_quick_promise_reject_current_exception (JSContext * ctx)
{
  JSValue exc = JS_GetException (ctx);
  JSValue promise;

  if (JS_IsUninitialized (exc))
    exc = JS_UNDEFINED;

  /* Never swallow uncatchable VM termination (e.g. Process.exit()). */
  if (JS_IsUncatchableError (exc))
    return JS_Throw (ctx, exc);

  promise = JS_NewSettledPromise (ctx, TRUE, exc);
  JS_FreeValue (ctx, exc);
  return promise;
}

void
_gum_quick_scope_enter (GumQuickScope * self,
                        GumQuickCore * core)
{
  self->core = core;
  self->hold_vm = NULL;

  g_rec_mutex_lock (core->mutex);

  _gum_quick_core_pin (core);
  core->scope_depth++;

  if (core->scope_depth == 1)
  {
    g_assert (core->current_scope == NULL);
    core->current_scope = self;

    /* Hold a temporary VM ref for the outermost active scope (outside closing)
     * so a C callback calling gum_quick_vm_close(vm) + gum_quick_vm_unref(vm)
     * cannot free GumQuickVm before _scope_leave unwinds. */
    if (core->vm != NULL)
      self->hold_vm = _gum_quick_vm_try_ref_for_scope (core->vm);

    if (core->js_context != NULL)
      g_main_context_push_thread_default (core->js_context);

    JS_UpdateStackTop (core->rt);

    _gum_quick_vm_on_scope_entered (core->vm);
  }
}

JSValue
_gum_quick_scope_call (GumQuickScope * self,
                       JSValueConst func_obj,
                       JSValueConst this_obj,
                       int argc,
                       JSValueConst * argv)
{
  JSValue result;
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;

  result = JS_Call (ctx, func_obj, this_obj, argc, argv);

  if (JS_IsException (result))
    _gum_quick_scope_catch_and_emit (self);

  return result;
}

gboolean
_gum_quick_scope_call_void (GumQuickScope * self,
                            JSValueConst func_obj,
                            JSValueConst this_obj,
                            int argc,
                            JSValueConst * argv)
{
  JSValue result;

  result = _gum_quick_scope_call (self, func_obj, this_obj, argc, argv);
  if (JS_IsException (result))
    return FALSE;

  JS_FreeValue (self->core->ctx, result);

  return TRUE;
}

void
_gum_quick_scope_catch_and_emit (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;
  JSValue exception;

  if (!JS_HasException (ctx))
    return;
  exception = JS_GetException (ctx);

  if (_gum_quick_vm_is_exit_requested (core->vm) ||
      gum_quick_exception_is_interrupt (ctx, exception))
  {
    JS_FreeValue (ctx, exception);
    return;
  }

  _gum_quick_core_on_unhandled_exception (core, exception);

  JS_FreeValue (ctx, exception);
}

static gboolean
gum_quick_exception_is_interrupt (JSContext * ctx,
                                  JSValueConst exception)
{
  gboolean is_interrupt;
  const char * message;

  if (!JS_IsUncatchableError (exception))
    return FALSE;

  message = JS_ToCString (ctx, exception);
  if (message == NULL)
  {
    if (JS_HasException (ctx))
      JS_FreeValue (ctx, JS_GetException (ctx));
    return FALSE;
  }
  is_interrupt = strstr (message, "InternalError: interrupted") != NULL;
  JS_FreeCString (ctx, message);

  return is_interrupt;
}

static void
gum_quick_core_on_promise_rejection (JSContext * ctx,
                                     JSValueConst promise,
                                     JSValueConst reason,
                                     bool is_handled,
                                     void * opaque)
{
  GumQuickCore * self = opaque;
  gpointer key = JS_VALUE_GET_PTR (promise);
  GumQuickUnhandledRejection * entry;

  if (self->unhandled_rejections == NULL)
    return;

  entry = g_hash_table_lookup (self->unhandled_rejections, key);

  if (is_handled)
  {
    if (entry != NULL)
    {
      g_hash_table_remove (self->unhandled_rejections, key);
      JS_FreeValue (ctx, entry->promise);
      JS_FreeValue (ctx, entry->reason);
      g_slice_free (GumQuickUnhandledRejection, entry);
    }
  }
  else
  {
    if (entry != NULL)
    {
      JS_FreeValue (ctx, entry->reason);
      entry->reason = JS_DupValue (ctx, reason);
    }
    else
    {
      entry = g_slice_new (GumQuickUnhandledRejection);
      entry->promise = JS_DupValue (ctx, promise);
      entry->reason = JS_DupValue (ctx, reason);
      g_hash_table_insert (self->unhandled_rejections, key, entry);
    }
  }
}

void
_gum_quick_core_clear_unhandled_rejection (GumQuickCore * self,
                                           JSValueConst promise)
{
  gpointer key;
  GumQuickUnhandledRejection * entry;

  if (self->unhandled_rejections == NULL)
    return;

  key = JS_VALUE_GET_PTR (promise);
  entry = g_hash_table_lookup (self->unhandled_rejections, key);
  if (entry != NULL)
  {
    g_hash_table_remove (self->unhandled_rejections, key);
    JS_FreeValue (self->ctx, entry->promise);
    JS_FreeValue (self->ctx, entry->reason);
    g_slice_free (GumQuickUnhandledRejection, entry);
  }
}

gboolean
_gum_quick_core_flush_unhandled_rejections (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;
  GPtrArray * entries;
  GHashTableIter iter;
  gpointer value;
  guint i;

  if (self->unhandled_rejections == NULL ||
      g_hash_table_size (self->unhandled_rejections) == 0)
    return FALSE;

  entries = g_ptr_array_new ();
  g_hash_table_iter_init (&iter, self->unhandled_rejections);
  while (g_hash_table_iter_next (&iter, NULL, &value))
  {
    g_ptr_array_add (entries, value);
    g_hash_table_iter_steal (&iter);
  }

  for (i = 0; i != entries->len; i++)
  {
    GumQuickUnhandledRejection * entry = g_ptr_array_index (entries, i);
    _gum_quick_core_on_unhandled_exception (self, entry->reason);
    JS_FreeValue (ctx, entry->promise);
    JS_FreeValue (ctx, entry->reason);
    g_slice_free (GumQuickUnhandledRejection, entry);
  }

  g_ptr_array_unref (entries);
  return TRUE;
}

void
_gum_quick_scope_leave (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  GumQuickFlushNotify flush_notify = NULL;
  gpointer flush_data = NULL;
  GDestroyNotify flush_data_destroy = NULL;
  GumQuickVm * exit_vm = NULL;
  GumQuickVm * hold_vm = g_steal_pointer (&self->hold_vm);
  gint exit_code = 0;

  if (core->scope_depth == 1)
  {
    if (core->drain_io_hook != NULL)
      core->drain_io_hook (core);

    _gum_quick_vm_on_scope_left (core->vm);

    if (core->vm != NULL &&
        _gum_quick_vm_take_pending_exit (core->vm, &exit_code))
    {
      exit_vm = gum_quick_vm_ref (core->vm);
    }

    if (core->js_context != NULL)
      g_main_context_pop_thread_default (core->js_context);

    core->current_scope = NULL;
  }

  core->scope_depth--;
  _gum_quick_core_unpin (core);

  if (core->flush_notify != NULL && core->usage_count == 0)
  {
    flush_notify = g_steal_pointer (&core->flush_notify);
    flush_data = g_steal_pointer (&core->flush_data);
    flush_data_destroy = g_steal_pointer (&core->flush_data_destroy);
  }

  g_rec_mutex_unlock (core->mutex);

  if (exit_vm != NULL)
  {
    _gum_quick_vm_emit_exit (exit_vm, exit_code);
    gum_quick_vm_unref (exit_vm);
  }

  if (flush_notify != NULL)
  {
    gum_quick_core_notify_flushed (core, flush_notify, flush_data,
        flush_data_destroy);
  }

  g_clear_pointer (&hold_vm, gum_quick_vm_unref);
}

JSValue
_gum_quick_rethrow_parse_error (JSContext * ctx,
                                const gchar * name)
{
  JSValue exception_val, stack_val, message_val, line_val, name_val;
  const char * message;
  const char * err_name;
  gboolean is_syntax = FALSE;
  uint32_t line = 0;

  exception_val = JS_GetException (ctx);
  if (JS_IsUncatchableError (exception_val))
    return JS_Throw (ctx, exception_val);

  stack_val = JS_GetPropertyStr (ctx, exception_val, "stack");
  if (JS_IsException (stack_val))
    JS_FreeValue (ctx, JS_GetException (ctx));
  else
    JS_FreeValue (ctx, stack_val);

  name_val = JS_GetPropertyStr (ctx, exception_val, "name");
  if (!JS_IsException (name_val) && JS_IsString (name_val))
  {
    err_name = JS_ToCString (ctx, name_val);
    if (err_name != NULL)
    {
      is_syntax = (strcmp (err_name, "SyntaxError") == 0);
      JS_FreeCString (ctx, err_name);
    }
  }
  else if (JS_IsException (name_val))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
  }
  JS_FreeValue (ctx, name_val);

  message_val = JS_GetPropertyStr (ctx, exception_val, "message");
  line_val = JS_GetPropertyStr (ctx, exception_val, "lineNumber");

  message = JS_ToCString (ctx, message_val);
  JS_ToUint32 (ctx, &line, line_val);

  if (is_syntax)
  {
    JS_ThrowSyntaxError (ctx, "could not parse '%s' line %u: %s",
        name, line, message != NULL ? message : "syntax error");
  }
  else
  {
    gum_quick_throw (ctx, "could not parse '%s' line %u: %s",
        name, line, message != NULL ? message : "syntax error");
  }

  if (message != NULL)
    JS_FreeCString (ctx, message);
  JS_FreeValue (ctx, line_val);
  JS_FreeValue (ctx, message_val);
  JS_FreeValue (ctx, exception_val);

  return JS_EXCEPTION;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_evaluate)
{
  const gchar * name, * source;
  JSValue func;

  if (!_gum_quick_args_parse (args, "ss", &name, &source))
    return JS_EXCEPTION;

  func = JS_Eval (ctx, source, strlen (source), name,
      JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY |
      JS_EVAL_FLAG_BACKTRACE_BARRIER);
  if (JS_IsException (func))
    return _gum_quick_rethrow_parse_error (ctx, name);

  return JS_EvalFunction (ctx, func);
}

GUMJS_DEFINE_FUNCTION (gumjs_script_pin)
{
  core->user_pin_count++;
  _gum_quick_core_keepalive_inc (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_unpin)
{
  if (core->user_pin_count == 0)
    return _gum_quick_throw_literal (ctx, "cannot unpin: script is not pinned");

  core->user_pin_count--;
  _gum_quick_core_keepalive_dec (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_gc)
{
  JS_RunGC (core->rt);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_emit_log)
{
  const char * level_str;
  const char * text;
  GumQuickLogLevel level = GUM_QUICK_LOG_INFO;

  if (!_gum_quick_args_parse (args, "ss", &level_str, &text))
    return JS_EXCEPTION;

  if (g_strcmp0 (level_str, "debug") == 0)
    level = GUM_QUICK_LOG_DEBUG;
  else if (g_strcmp0 (level_str, "warning") == 0)
    level = GUM_QUICK_LOG_WARNING;
  else if (g_strcmp0 (level_str, "error") == 0)
    level = GUM_QUICK_LOG_ERROR;

  if (core->log_emitter != NULL)
    core->log_emitter (level, text, core->emitter_data);

  return JS_UNDEFINED;
}
