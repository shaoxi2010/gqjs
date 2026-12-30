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

#include "gumquickasync.h"
#include "gumquickmacros.h"
#include "gumquickvariant.h"
#include "gumquickvm-priv.h"

#include <math.h>
#include <string.h>

#ifndef GQJS_VERSION
# define GQJS_VERSION "0.2.0"
#endif

typedef struct _GumQuickFlushCallback GumQuickFlushCallback;
typedef struct _GumQuickModuleInitOperation GumQuickModuleInitOperation;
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

struct _GumQuickModuleInitOperation
{
  gchar * name;
  JSValue module;
  JSValue perform_init;
  GSource * source;

  GumQuickCore * core;
};

struct _GumQuickScheduledCallback
{
  guint id;
  gboolean repeat;
  gboolean keep_alive;
  JSValue func;
  GSource * source;

  GumQuickCore * core;
};

struct _GumQuickExceptionSink
{
  JSValue callback;
  GumQuickCore * core;
};

static void gum_quick_core_on_promise_rejection (JSContext * ctx,
    JSValueConst promise, JSValueConst reason, bool is_handled, void * opaque);

static gboolean gum_quick_exception_is_interrupt (JSContext * ctx,
    JSValueConst exception);

static void gum_quick_core_clear_deferred_jobs (GumQuickCore * self);
static gboolean gum_quick_core_drain_deferred_jobs (GumQuickCore * self);

static void gum_quick_flush_callback_free (GumQuickFlushCallback * self);
static gboolean gum_quick_flush_callback_notify (GumQuickFlushCallback * self);

GUMJS_DECLARE_FUNCTION (gumjs_set_timeout)
GUMJS_DECLARE_FUNCTION (gumjs_set_interval)
GUMJS_DECLARE_FUNCTION (gumjs_clear_timer)
GUMJS_DECLARE_FUNCTION (gumjs_set_timer_keep_alive)
GUMJS_DECLARE_FUNCTION (gumjs_sleep)
GUMJS_DECLARE_FUNCTION (gumjs_create_cancellable)
GUMJS_DECLARE_FUNCTION (gumjs_register_abort_runtime)
GUMJS_DECLARE_FINALIZER (gumjs_cancellable_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_cancellable_cancel)
GUMJS_DECLARE_GETTER (gumjs_cancellable_get_is_cancelled)
GUMJS_DECLARE_FUNCTION (gumjs_gc)
GUMJS_DECLARE_FUNCTION (gumjs_emit_log)
GUMJS_DECLARE_FUNCTION (gumjs_emit_error)
GUMJS_DECLARE_FUNCTION (gumjs_set_unhandled_exception_callback)

GUMJS_DECLARE_FUNCTION (gumjs_script_evaluate)
GUMJS_DECLARE_FUNCTION (gumjs_script_load)
GUMJS_DECLARE_FUNCTION (gumjs_script_untrack_module)
static gboolean gum_quick_core_init_module (GumQuickModuleInitOperation * op);
static void gum_quick_module_init_op_free (GumQuickModuleInitOperation * op);
GUMJS_DECLARE_FUNCTION (gumjs_script_next_tick)
GUMJS_DECLARE_FUNCTION (gumjs_script_pin)
GUMJS_DECLARE_FUNCTION (gumjs_script_unpin)

static JSValue gum_quick_core_schedule_callback (GumQuickCore * self,
    GumQuickArgs * args, gboolean repeat);
static GumQuickScheduledCallback * gum_quick_core_try_steal_scheduled_callback (
    GumQuickCore * self, guint id);

static GumQuickScheduledCallback * gum_scheduled_callback_new (guint id,
    JSValueConst func, gboolean repeat, gboolean keep_alive, GSource * source,
    GumQuickCore * core);
static void gum_scheduled_callback_free (GumQuickScheduledCallback * callback);
static gboolean gum_scheduled_callback_invoke (
    GumQuickScheduledCallback * self);

static GumQuickExceptionSink * gum_quick_exception_sink_new (
    JSValueConst callback, GumQuickCore * core);
static void gum_quick_exception_sink_free (GumQuickExceptionSink * sink);
static void gum_quick_exception_sink_handle_exception (
    GumQuickExceptionSink * self, JSValueConst exception);

static void gum_quick_core_setup_atoms (GumQuickCore * self);
static void gum_quick_core_teardown_atoms (GumQuickCore * self);
static JSValue gum_quick_core_rethrow_parse_error (JSContext * ctx,
    const gchar * name);

static const JSCFunctionListEntry gumjs_root_entries[] =
{
  JS_CFUNC_DEF ("_setTimeout", 0, gumjs_set_timeout),
  JS_CFUNC_DEF ("_setInterval", 0, gumjs_set_interval),
  JS_CFUNC_DEF ("clearTimeout", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("clearInterval", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("_setTimerKeepAlive", 2, gumjs_set_timer_keep_alive),
  JS_CFUNC_DEF ("sleep", 1, gumjs_sleep),
  JS_CFUNC_DEF ("_createCancellable", 0, gumjs_create_cancellable),
  JS_CFUNC_DEF ("_registerAbortRuntime", 4, gumjs_register_abort_runtime),
  JS_CFUNC_DEF ("gc", 0, gumjs_gc),
  JS_CFUNC_DEF ("_emitLog", 2, gumjs_emit_log),
  JS_CFUNC_DEF ("_emitError", 5, gumjs_emit_error),
  JS_CFUNC_DEF ("_setUnhandledExceptionCallback", 0,
      gumjs_set_unhandled_exception_callback),
};

static const JSClassDef gumjs_cancellable_def =
{
  .class_name = "_Cancellable",
  .finalizer = gumjs_cancellable_finalize,
};

static const JSCFunctionListEntry gumjs_cancellable_entries[] =
{
  JS_CFUNC_DEF ("cancel", 0, gumjs_cancellable_cancel),
  JS_CGETSET_DEF ("isCancelled", gumjs_cancellable_get_is_cancelled, NULL),
};

static const JSCFunctionListEntry gumjs_script_entries[] =
{
  JS_PROP_STRING_DEF ("runtime", "QJS", JS_PROP_C_W_E),
  JS_PROP_STRING_DEF ("version", GQJS_VERSION, JS_PROP_C_W_E),
  JS_CFUNC_DEF ("evaluate", 0, gumjs_script_evaluate),
  JS_CFUNC_DEF ("_load", 0, gumjs_script_load),
  JS_CFUNC_DEF ("_untrackModule", 1, gumjs_script_untrack_module),
  JS_CFUNC_DEF ("_nextTick", 0, gumjs_script_next_tick),
  JS_CFUNC_DEF ("pin", 0, gumjs_script_pin),
  JS_CFUNC_DEF ("unpin", 0, gumjs_script_unpin),
};

void
_gum_quick_core_init (GumQuickCore * self,
                      GumQuickVm * vm,
                      JSContext * ctx,
                      JSValue ns,
                      GRecMutex * mutex,
                      GumESProgram * program,
                      GumQuickLogEmitter log_emitter,
                      GumQuickErrorEmitter error_emitter,
                      gpointer emitter_data,
                      GMainContext * js_context)
{
  JSRuntime * rt;
  JSValue obj, proto;

  rt = JS_GetRuntime (ctx);

  self->vm = vm;
  self->program = program;
  self->log_emitter = log_emitter;
  self->error_emitter = error_emitter;
  self->emitter_data = emitter_data;
  self->js_context = js_context;
  self->rt = rt;
  self->ctx = ctx;
  self->module_data =
      g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->current_scope = NULL;

  gum_quick_core_setup_atoms (self);

  self->mutex = mutex;
  self->usage_count = 0;
  self->user_pin_count = 0;
  self->scope_depth = 0;
  self->flush_notify = NULL;
  self->flush_data = NULL;
  self->flush_data_destroy = NULL;

  self->unhandled_exception_sink = NULL;
  self->unhandled_rejections = g_hash_table_new (NULL, NULL);
  self->last_unhandled_rejection_key = NULL;
  JS_SetHostPromiseRejectionTracker (rt,
      gum_quick_core_on_promise_rejection, self);

  self->scheduled_callbacks = g_hash_table_new (NULL, NULL);
  self->next_callback_id = 1;
  self->active_keepalive_timers = 0;

  g_queue_init (&self->deferred_tick_callbacks);
  self->pending_jobs_source = NULL;
  self->pending_module_inits = g_hash_table_new (NULL, NULL);

  _gum_quick_resources_init (self);
  _gum_quick_promises_init (self);

  self->subclasses = g_hash_table_new (NULL, NULL);

  JS_SetPropertyFunctionList (ctx, ns, gumjs_root_entries,
      G_N_ELEMENTS (gumjs_root_entries));

  _gum_quick_create_class (ctx, &gumjs_cancellable_def, self,
      &self->cancellable_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_cancellable_entries,
      G_N_ELEMENTS (gumjs_cancellable_entries));

  _gum_quick_variant_init (self, ns);

  self->data_view_class = 0;
  self->shared_array_buffer_class = 0;
  self->n_non_dict_classes = 0;
  self->ta_buffer_getter = JS_UNDEFINED;
  self->ta_byte_offset_getter = JS_UNDEFINED;
  self->ta_byte_length_getter = JS_UNDEFINED;
  self->dv_buffer_getter = JS_UNDEFINED;
  self->dv_byte_offset_getter = JS_UNDEFINED;
  self->dv_byte_length_getter = JS_UNDEFINED;
  self->external_ab_atom = JS_ATOM_NULL;
  self->abort_signal_ctor = JS_UNDEFINED;
  self->abort_get_cancellable_atom = JS_ATOM_NULL;
  self->abort_dispose_atom = JS_ATOM_NULL;
  self->abort_create_timeout_signal_fn = JS_UNDEFINED;
  {
    JSValue ab = JS_NewArrayBufferCopy (ctx, NULL, 0);
    if (!JS_IsException (ab))
    {
      JSValue dv_ctor = JS_GetPropertyStr (ctx, ns, "DataView");
      if (JS_IsFunction (ctx, dv_ctor))
      {
        JSValue dv = JS_CallConstructor (ctx, dv_ctor, 1, &ab);
        if (!JS_IsException (dv))
          self->data_view_class = JS_GetClassID (dv);
        else
          JS_FreeValue (ctx, JS_GetException (ctx));
        JS_FreeValue (ctx, dv);

        JSValue dv_proto = JS_GetPropertyStr (ctx, dv_ctor, "prototype");
        if (JS_IsObject (dv_proto))
        {
          JSPropertyDescriptor desc;
          JSAtom a_buf = JS_NewAtom (ctx, "buffer");
          JSAtom a_off = JS_NewAtom (ctx, "byteOffset");
          JSAtom a_len = JS_NewAtom (ctx, "byteLength");
          if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_buf) > 0)
          {
            self->dv_buffer_getter = desc.getter;
            JS_FreeValue (ctx, desc.setter);
            JS_FreeValue (ctx, desc.value);
          }
          if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_off) > 0)
          {
            self->dv_byte_offset_getter = desc.getter;
            JS_FreeValue (ctx, desc.setter);
            JS_FreeValue (ctx, desc.value);
          }
          if (JS_GetOwnProperty (ctx, &desc, dv_proto, a_len) > 0)
          {
            self->dv_byte_length_getter = desc.getter;
            JS_FreeValue (ctx, desc.setter);
            JS_FreeValue (ctx, desc.value);
          }
          JS_FreeAtom (ctx, a_buf);
          JS_FreeAtom (ctx, a_off);
          JS_FreeAtom (ctx, a_len);
        }
        else if (JS_IsException (dv_proto))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
        JS_FreeValue (ctx, dv_proto);
      }
      else if (JS_IsException (dv_ctor))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      JS_FreeValue (ctx, dv_ctor);
      JS_FreeValue (ctx, ab);
    }
    else
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }

    /* Cache built-in %TypedArray.prototype% native slot getters. */
    {
      JSValue u8_ctor = JS_GetPropertyStr (ctx, ns, "Uint8Array");
      if (JS_IsObject (u8_ctor))
      {
        JSValue u8_proto = JS_GetPropertyStr (ctx, u8_ctor, "prototype");
        if (JS_IsObject (u8_proto))
        {
          JSValue ta_proto = JS_GetPrototype (ctx, u8_proto);
          if (JS_IsObject (ta_proto))
          {
            JSPropertyDescriptor desc;
            JSAtom a_buf = JS_NewAtom (ctx, "buffer");
            JSAtom a_off = JS_NewAtom (ctx, "byteOffset");
            JSAtom a_len = JS_NewAtom (ctx, "byteLength");
            if (JS_GetOwnProperty (ctx, &desc, ta_proto, a_buf) > 0)
            {
              self->ta_buffer_getter = desc.getter;
              JS_FreeValue (ctx, desc.setter);
              JS_FreeValue (ctx, desc.value);
            }
            if (JS_GetOwnProperty (ctx, &desc, ta_proto, a_off) > 0)
            {
              self->ta_byte_offset_getter = desc.getter;
              JS_FreeValue (ctx, desc.setter);
              JS_FreeValue (ctx, desc.value);
            }
            if (JS_GetOwnProperty (ctx, &desc, ta_proto, a_len) > 0)
            {
              self->ta_byte_length_getter = desc.getter;
              JS_FreeValue (ctx, desc.setter);
              JS_FreeValue (ctx, desc.value);
            }
            JS_FreeAtom (ctx, a_buf);
            JS_FreeAtom (ctx, a_off);
            JS_FreeAtom (ctx, a_len);
          }
          else if (JS_IsException (ta_proto))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
          JS_FreeValue (ctx, ta_proto);
        }
        else if (JS_IsException (u8_proto))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
        JS_FreeValue (ctx, u8_proto);
      }
      else if (JS_IsException (u8_ctor))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      JS_FreeValue (ctx, u8_ctor);
    }

    /* Cache built-in non-plain-dictionary class IDs for GVariant conversion. */
    {
      static const char * const non_dict_names[] = {
        "Map", "Set", "Date", "RegExp", "WeakMap", "WeakSet"
      };
      for (guint i = 0; i < G_N_ELEMENTS (non_dict_names); i++)
      {
        JSValue ctor = JS_GetPropertyStr (ctx, ns, non_dict_names[i]);
        if (JS_IsFunction (ctx, ctor))
        {
          JSValue inst = JS_CallConstructor (ctx, ctor, 0, NULL);
          if (!JS_IsException (inst))
          {
            JSClassID cid = JS_GetClassID (inst);
            if (cid != 0 &&
                self->n_non_dict_classes < G_N_ELEMENTS (self->non_dict_classes))
              self->non_dict_classes[self->n_non_dict_classes++] = cid;
          }
          else
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
          JS_FreeValue (ctx, inst);
        }
        else if (JS_IsException (ctor))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
        JS_FreeValue (ctx, ctor);
      }
    }

    JSValue sab_ctor = JS_GetPropertyStr (ctx, ns, "SharedArrayBuffer");
    if (JS_IsFunction (ctx, sab_ctor))
    {
      JSValue zero = JS_NewInt32 (ctx, 0);
      JSValue sab = JS_CallConstructor (ctx, sab_ctor, 1, &zero);
      if (!JS_IsException (sab))
        self->shared_array_buffer_class = JS_GetClassID (sab);
      else
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, sab);
    }
    else if (JS_IsException (sab_ctor))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    JS_FreeValue (ctx, sab_ctor);
  }

  _gum_quick_value_init_transfer_wrapper (ctx, self, ns);

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_script_entries,
      G_N_ELEMENTS (gumjs_script_entries));
  JS_DefinePropertyValueStr (ctx, obj, "soabi",
      JS_NewString (ctx, gum_quick_get_soabi ()), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr (ctx, obj, "extSuffix",
      JS_NewString (ctx, gum_quick_get_ext_suffix ()), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr (ctx, ns, "Script", obj, JS_PROP_C_W_E);
}

gboolean
_gum_quick_core_flush (GumQuickCore * self,
                       GumQuickFlushNotify flush_notify,
                       gpointer flush_data,
                       GDestroyNotify flush_data_destroy)
{
  GHashTableIter iter;
  GumQuickScheduledCallback * callback;
  gboolean done;

  self->flush_notify = flush_notify;
  self->flush_data = flush_data;
  self->flush_data_destroy = flush_data_destroy;
  self->user_pin_count = 0;

  _gum_quick_resources_flush (self);
  _gum_quick_promises_flush (self);

  gum_quick_core_clear_deferred_jobs (self);

  /* Cancel pending Script.load() idle sources immediately on flush. */
  if (self->pending_module_inits != NULL)
  {
    GHashTableIter mod_iter;
    gpointer mod_key;
    GPtrArray * ops = g_ptr_array_new ();

    g_hash_table_iter_init (&mod_iter, self->pending_module_inits);
    while (g_hash_table_iter_next (&mod_iter, &mod_key, NULL))
    {
      g_ptr_array_add (ops, mod_key);
      g_hash_table_iter_steal (&mod_iter);
    }
    for (guint i = 0; i < ops->len; i++)
    {
      GumQuickModuleInitOperation * op = g_ptr_array_index (ops, i);
      GSource * source = g_steal_pointer (&op->source);
      if (source != NULL)
      {
        g_source_destroy (source);
        g_source_unref (source);
      }
    }
    g_ptr_array_unref (ops);
  }

  /* Cancel all timers immediately so they cannot fire while async ops drain. */
  g_hash_table_iter_init (&iter, self->scheduled_callbacks);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &callback))
  {
    callback->keep_alive = FALSE;
    _gum_quick_core_pin (self);
    g_source_destroy (callback->source);
  }
  g_hash_table_remove_all (self->scheduled_callbacks);
  self->active_keepalive_timers = 0;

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

  gum_quick_core_clear_deferred_jobs (self);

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
    self->last_unhandled_rejection_key = NULL;
  }

  g_clear_pointer (&self->unhandled_exception_sink,
      gum_quick_exception_sink_free);

  JS_FreeValue (ctx, self->abort_signal_ctor);
  self->abort_signal_ctor = JS_UNDEFINED;
  if (self->abort_get_cancellable_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->abort_get_cancellable_atom);
    self->abort_get_cancellable_atom = JS_ATOM_NULL;
  }
  if (self->abort_dispose_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->abort_dispose_atom);
    self->abort_dispose_atom = JS_ATOM_NULL;
  }
  JS_FreeValue (ctx, self->abort_create_timeout_signal_fn);
  self->abort_create_timeout_signal_fn = JS_UNDEFINED;

  JS_FreeValue (ctx, self->ta_buffer_getter);
  self->ta_buffer_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->ta_byte_offset_getter);
  self->ta_byte_offset_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->ta_byte_length_getter);
  self->ta_byte_length_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->dv_buffer_getter);
  self->dv_buffer_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->dv_byte_offset_getter);
  self->dv_byte_offset_getter = JS_UNDEFINED;
  JS_FreeValue (ctx, self->dv_byte_length_getter);
  self->dv_byte_length_getter = JS_UNDEFINED;
  if (self->external_ab_atom != JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, self->external_ab_atom);
    self->external_ab_atom = JS_ATOM_NULL;
  }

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

  _gum_quick_resources_dispose (self);
  _gum_quick_promises_dispose (self);

  gum_quick_core_teardown_atoms (self);
}

void
_gum_quick_core_finalize (GumQuickCore * self)
{
  _gum_quick_resources_finalize (self);

  g_hash_table_unref (self->subclasses);
  self->subclasses = NULL;

  g_clear_pointer (&self->process_name, g_free);

  g_hash_table_unref (self->scheduled_callbacks);
  self->scheduled_callbacks = NULL;

  g_clear_pointer (&self->unhandled_rejections, g_hash_table_unref);
  g_clear_pointer (&self->pending_module_inits, g_hash_table_unref);

  g_assert (self->current_scope == NULL);
  self->ctx = NULL;

  g_hash_table_unref (self->module_data);
  self->module_data = NULL;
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

void
_gum_quick_core_on_unhandled_exception (GumQuickCore * self,
                                        JSValue exception)
{
  if (self->unhandled_exception_sink == NULL ||
      _gum_quick_vm_is_exit_requested (self->vm))
    return;

  gum_quick_exception_sink_handle_exception (self->unhandled_exception_sink,
      exception);
}

void
_gum_quick_core_store_module_data (GumQuickCore * self,
                                   const gchar * key,
                                   gpointer value)
{
  g_hash_table_insert (self->module_data, g_strdup (key), value);
}

gpointer
_gum_quick_core_load_module_data (GumQuickCore * self,
                                  const gchar * key)
{
  return g_hash_table_lookup (self->module_data, key);
}

void
_gum_quick_scope_enter (GumQuickScope * self,
                        GumQuickCore * core)
{
  self->core = core;

  g_rec_mutex_lock (core->mutex);

  _gum_quick_core_pin (core);
  core->scope_depth++;

  if (core->scope_depth == 1)
  {
    g_assert (core->current_scope == NULL);
    core->current_scope = self;

    if (core->js_context != NULL)
      g_main_context_push_thread_default (core->js_context);

    JS_UpdateStackTop (core->rt);

    _gum_quick_vm_on_scope_entered (core->vm);
  }

  g_queue_init (&self->tick_callbacks);
  g_queue_init (&self->scheduled_sources);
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

  if (!JS_IsUncatchableError (ctx, exception))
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
      if (self->last_unhandled_rejection_key == key)
        self->last_unhandled_rejection_key = NULL;
      JS_FreeValue (ctx, entry->promise);
      JS_FreeValue (ctx, entry->reason);
      g_slice_free (GumQuickUnhandledRejection, entry);
    }
  }
  else
  {
    /*
     * QuickJS-NG js_execute_sync_module() discards its internal async-function
     * promise without handling it right before js_evaluate_module() rejects
     * m->promise with the exact same exception at native top level. Only
     * deduplicate when the previous rejection is ALSO an internal unnamed
     * rejection and not a user/AbortSignal cancellation (Error with ABORT_ERR/TIMEOUT_ERR).
     */
    if (self->last_unhandled_rejection_key != NULL &&
        self->last_unhandled_rejection_key != key)
    {
      JSAtom f0 = JS_GetScriptOrModuleName (ctx, 0);
      JSAtom f1 = JS_GetScriptOrModuleName (ctx, 1);
      gboolean from_native_top = (f0 == JS_ATOM_NULL && f1 == JS_ATOM_NULL);
      if (f0 != JS_ATOM_NULL)
        JS_FreeAtom (ctx, f0);
      if (f1 != JS_ATOM_NULL)
        JS_FreeAtom (ctx, f1);

      if (from_native_top)
      {
        gboolean is_abort_reason = FALSE;
        if (JS_IsObject (reason))
        {
          JSValue code_val = JS_GetPropertyStr (ctx, reason, "code");
          if (!JS_IsException (code_val) && JS_IsString (code_val))
          {
            const char * cs = JS_ToCString (ctx, code_val);
            if (cs != NULL)
            {
              is_abort_reason = (strcmp (cs, "ABORT_ERR") == 0 ||
                  strcmp (cs, "TIMEOUT_ERR") == 0);
              JS_FreeCString (ctx, cs);
            }
          }
          else if (JS_IsException (code_val))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
          JS_FreeValue (ctx, code_val);
        }

        if (!is_abort_reason)
        {
          GumQuickUnhandledRejection * prev = g_hash_table_lookup (
              self->unhandled_rejections, self->last_unhandled_rejection_key);
          if (prev != NULL && JS_IsSameValue (ctx, prev->reason, reason))
          {
            g_hash_table_remove (self->unhandled_rejections,
                self->last_unhandled_rejection_key);
            JS_FreeValue (ctx, prev->promise);
            JS_FreeValue (ctx, prev->reason);
            g_slice_free (GumQuickUnhandledRejection, prev);
            self->last_unhandled_rejection_key = NULL;
          }
        }
      }
    }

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
    self->last_unhandled_rejection_key = key;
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
    if (self->last_unhandled_rejection_key == key)
      self->last_unhandled_rejection_key = NULL;
    JS_FreeValue (self->ctx, entry->promise);
    JS_FreeValue (self->ctx, entry->reason);
    g_slice_free (GumQuickUnhandledRejection, entry);
  }
}

static void
gum_quick_core_clear_deferred_jobs (GumQuickCore * self)
{
  JSValue * tick_callback;

  if (self->pending_jobs_source != NULL)
  {
    g_source_destroy (self->pending_jobs_source);
    g_clear_pointer (&self->pending_jobs_source, g_source_unref);
  }

  while ((tick_callback = g_queue_pop_head (&self->deferred_tick_callbacks)) != NULL)
  {
    JS_FreeValue (self->ctx, *tick_callback);
    g_slice_free (JSValue, tick_callback);
  }
}

static gboolean
gum_quick_core_drain_deferred_jobs (GumQuickCore * self)
{
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, self);
  if (self->pending_jobs_source == g_main_current_source ())
    g_clear_pointer (&self->pending_jobs_source, g_source_unref);
  _gum_quick_scope_leave (&scope);

  return G_SOURCE_REMOVE;
}

void
_gum_quick_scope_perform_pending_io (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  JSContext * ctx = core->ctx;
  guint jobs_run = 0;
  gboolean io_performed;
  gboolean hit_limit = FALSE;

  do
  {
    JSContext * pctx;
    JSValue * tick_callback;
    GSource * source;

    io_performed = FALSE;

    do
    {
      int res = JS_ExecutePendingJob (core->rt, &pctx);
      if (res == -1)
        _gum_quick_scope_catch_and_emit (self);
      if (pctx != NULL && ++jobs_run >= GUM_QUICK_MAX_JOBS_PER_TURN)
      {
        hit_limit = TRUE;
        break;
      }
    }
    while (pctx != NULL);

    while (!hit_limit)
    {
      tick_callback = g_queue_pop_head (&core->deferred_tick_callbacks);
      if (tick_callback == NULL)
        tick_callback = g_queue_pop_head (&self->tick_callbacks);
      if (tick_callback == NULL)
        break;

      _gum_quick_scope_call_void (self, *tick_callback, JS_UNDEFINED, 0, NULL);

      JS_FreeValue (ctx, *tick_callback);
      g_slice_free (JSValue, tick_callback);

      io_performed = TRUE;
      if (++jobs_run >= GUM_QUICK_MAX_JOBS_PER_TURN)
      {
        hit_limit = TRUE;
        break;
      }
    }

    while ((source = g_queue_pop_head (&self->scheduled_sources)) != NULL)
    {
      if (!g_source_is_destroyed (source))
      {
        g_source_attach (source, core->js_context);
      }

      g_source_unref (source);

      io_performed = TRUE;
    }

    /* Emit unhandled rejections only once microtasks/ticks are drained; loop
     * back if the exception handler scheduled new timers or ticks. */
    if (!io_performed && !hit_limit &&
        core->unhandled_rejections != NULL &&
        g_hash_table_size (core->unhandled_rejections) > 0)
    {
      GPtrArray * entries = g_ptr_array_new ();
      GHashTableIter iter;
      gpointer value;
      guint i;

      g_hash_table_iter_init (&iter, core->unhandled_rejections);
      while (g_hash_table_iter_next (&iter, NULL, &value))
      {
        g_ptr_array_add (entries, value);
        g_hash_table_iter_steal (&iter);
      }
      core->last_unhandled_rejection_key = NULL;

      for (i = 0; i != entries->len; i++)
      {
        GumQuickUnhandledRejection * entry = g_ptr_array_index (entries, i);
        _gum_quick_core_on_unhandled_exception (core, entry->reason);
        JS_FreeValue (ctx, entry->promise);
        JS_FreeValue (ctx, entry->reason);
        g_slice_free (GumQuickUnhandledRejection, entry);
      }

      g_ptr_array_unref (entries);
      if (!g_queue_is_empty (&self->scheduled_sources) ||
          !g_queue_is_empty (&self->tick_callbacks) ||
          JS_IsJobPending (core->rt))
      {
        io_performed = TRUE;
      }
    }
  }
  while (io_performed && !hit_limit);

  if (hit_limit)
  {
    JSValue * remaining;

    while ((remaining = g_queue_pop_head (&self->tick_callbacks)) != NULL)
      g_queue_push_tail (&core->deferred_tick_callbacks, remaining);

    if ((JS_IsJobPending (core->rt) ||
        !g_queue_is_empty (&core->deferred_tick_callbacks)) &&
        core->pending_jobs_source == NULL)
    {
      GSource * src = g_idle_source_new ();
      g_source_set_priority (src, G_PRIORITY_LOW);
      g_source_set_callback (src,
          G_SOURCE_FUNC (gum_quick_core_drain_deferred_jobs), core, NULL);
      g_source_attach (src, core->js_context);
      core->pending_jobs_source = src;
    }
  }
  else if (core->pending_jobs_source != NULL &&
      !JS_IsJobPending (core->rt) &&
      g_queue_is_empty (&core->deferred_tick_callbacks))
  {
    g_source_destroy (core->pending_jobs_source);
    g_clear_pointer (&core->pending_jobs_source, g_source_unref);
  }
}

void
_gum_quick_scope_leave (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  GumQuickFlushNotify flush_notify = NULL;
  gpointer flush_data = NULL;
  GDestroyNotify flush_data_destroy = NULL;
  GumQuickVm * exit_vm = NULL;
  gint exit_code = 0;

  if (core->scope_depth == 1)
  {
    _gum_quick_scope_perform_pending_io (self);
    _gum_quick_vm_on_scope_left (core->vm);

    if (core->vm != NULL &&
        _gum_quick_vm_take_pending_exit (core->vm, &exit_code))
    {
      exit_vm = g_object_ref (core->vm);
    }

    if (core->js_context != NULL)
      g_main_context_pop_thread_default (core->js_context);

    core->current_scope = NULL;
  }
  else if (core->current_scope != NULL && core->current_scope != self)
  {
    gpointer item;

    while ((item = g_queue_pop_head (&self->tick_callbacks)) != NULL)
      g_queue_push_tail (&core->current_scope->tick_callbacks, item);

    while ((item = g_queue_pop_head (&self->scheduled_sources)) != NULL)
      g_queue_push_tail (&core->current_scope->scheduled_sources, item);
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
    g_object_unref (exit_vm);
  }

  if (flush_notify != NULL)
  {
    gum_quick_core_notify_flushed (core, flush_notify, flush_data,
        flush_data_destroy);
  }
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
    return gum_quick_core_rethrow_parse_error (ctx, name);

  return JS_EvalFunction (ctx, func);
}

GUMJS_DEFINE_FUNCTION (gumjs_script_load)
{
  GHashTable * es_assets = gum_es_program_ensure_assets (core->program);
  const gchar * name, * source;
  JSValue perform_init, module;
  gchar * name_copy;
  GumQuickModuleInitOperation * op;
  GSource * gsource;

  if (core->flushing)
    return _gum_quick_throw_literal (ctx, "VM is unloading");

  if (!_gum_quick_args_parse (args, "ssF", &name, &source, &perform_init))
    return JS_EXCEPTION;

  if (name[0] == '\0')
    return _gum_quick_throw_literal (ctx, "module name must not be empty");

  if (g_str_has_prefix (name, GUM_QUICK_RUNTIME_PREFIX "/") ||
      g_strcmp0 (name, GUM_QUICK_RUNTIME_PREFIX) == 0)
    return _gum_quick_throw (ctx, "module name '%s' is reserved", name);

  if (g_hash_table_contains (es_assets, name))
    return _gum_quick_throw (ctx, "module '%s' already exists", name);

  module = JS_Eval (ctx, source, strlen (source), name,
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY |
      JS_EVAL_FLAG_BACKTRACE_BARRIER);
  if (JS_IsException (module))
    return gum_quick_core_rethrow_parse_error (ctx, name);

  _gum_quick_populate_import_meta (ctx, JS_VALUE_GET_PTR (module), name);

  name_copy = g_strdup (name);
  g_hash_table_insert (es_assets, name_copy,
      gum_es_asset_new (name_copy, NULL, 0, NULL));

  /*
   * QuickJS does not support having a synchronously evaluating module
   * dynamically define and evaluate a new module depending on itself.
   * Defer module evaluation to an idle tick on the VM's GMainContext.
   */
  op = g_slice_new0 (GumQuickModuleInitOperation);
  op->name = g_strdup (name);
  op->module = module;
  op->perform_init = JS_DupValue (ctx, perform_init);
  op->core = core;

  gsource = g_idle_source_new ();
  g_source_set_priority (gsource, G_PRIORITY_DEFAULT);
  op->source = g_source_ref (gsource);
  g_source_set_callback (gsource, (GSourceFunc) gum_quick_core_init_module,
      op, (GDestroyNotify) gum_quick_module_init_op_free);
  g_hash_table_add (core->pending_module_inits, op);
  g_source_attach (gsource, core->js_context);
  g_source_unref (gsource);

  _gum_quick_core_pin (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_untrack_module)
{
  const gchar * name;
  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;
  if (core->program != NULL && core->program->es_assets != NULL)
    g_hash_table_remove (core->program->es_assets, name);
  return JS_UNDEFINED;
}

static JSValue
gum_quick_wrap_rejected_promise (GumQuickCore * self,
                                 JSContext * ctx,
                                 JSValue exception)
{
  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability (ctx, resolving_funcs);

  if (!JS_IsException (promise))
  {
    JSValue v = JS_Call (ctx, resolving_funcs[1], JS_UNDEFINED, 1, &exception);
    JS_FreeValue (ctx, v);
    JS_FreeValue (ctx, resolving_funcs[0]);
    JS_FreeValue (ctx, resolving_funcs[1]);
    return promise;
  }

  _gum_quick_core_on_unhandled_exception (self, exception);
  return JS_EXCEPTION;
}

static void
gum_quick_module_init_op_free (GumQuickModuleInitOperation * op)
{
  GumQuickCore * self = op->core;
  GumQuickScope scope;

  if (self != NULL && self->ctx != NULL)
  {
    JSContext * ctx = self->ctx;
    _gum_quick_scope_enter (&scope, self);
    if (self->pending_module_inits != NULL)
      g_hash_table_remove (self->pending_module_inits, op);
    if (!JS_IsUndefined (op->module))
    {
      if (self->program != NULL && self->program->es_assets != NULL)
        g_hash_table_remove (self->program->es_assets, op->name);
      JS_FreeValue (ctx, op->module);
      op->module = JS_UNDEFINED;
    }
    if (!JS_IsUndefined (op->perform_init))
    {
      JS_FreeValue (ctx, op->perform_init);
      op->perform_init = JS_UNDEFINED;
    }
    g_clear_pointer (&op->source, g_source_unref);
    _gum_quick_core_unpin (self);
    _gum_quick_scope_leave (&scope);
  }
  else
  {
    g_clear_pointer (&op->source, g_source_unref);
  }

  g_free (op->name);
  g_slice_free (GumQuickModuleInitOperation, op);
}

static gboolean
gum_quick_core_init_module (GumQuickModuleInitOperation * op)
{
  GumQuickCore * self = op->core;
  JSContext * ctx = self->ctx;
  GumQuickScope scope;
  JSModuleDef * mod;
  JSValue mod_val;
  JSValue result;
  JSValue ns = JS_UNDEFINED;
  gboolean failed = FALSE;

  _gum_quick_scope_enter (&scope, self);

  if (self->pending_module_inits != NULL)
    g_hash_table_remove (self->pending_module_inits, op);

  if (self->flushing || ctx == NULL)
  {
    _gum_quick_scope_leave (&scope);
    return G_SOURCE_REMOVE;
  }

  mod_val = op->module;
  op->module = JS_UNDEFINED;
  mod = JS_VALUE_GET_PTR (mod_val);
  result = JS_EvalFunction (ctx, mod_val);
  if (JS_IsException (result) || JS_HasException (ctx))
  {
    JSValue exception;
    if (!JS_IsException (result))
      JS_FreeValue (ctx, result);
    exception = JS_GetException (ctx);
    result = gum_quick_wrap_rejected_promise (self, ctx, exception);
    JS_FreeValue (ctx, exception);
    failed = TRUE;
  }
  else if (JS_PromiseState (ctx, result) == JS_PROMISE_REJECTED)
  {
    failed = TRUE;
  }
  else
  {
    ns = JS_GetModuleNamespace (ctx, mod);
    if (JS_IsException (ns))
    {
      JSValue exception = JS_GetException (ctx);
      JS_FreeValue (ctx, result);
      result = gum_quick_wrap_rejected_promise (self, ctx, exception);
      JS_FreeValue (ctx, exception);
      ns = JS_UNDEFINED;
      failed = TRUE;
    }
  }

  if (failed && self->program != NULL && self->program->es_assets != NULL)
    g_hash_table_remove (self->program->es_assets, op->name);

  if (!JS_IsException (result))
  {
    JSValue argv[2] = { result, ns };
    _gum_quick_scope_call_void (&scope, op->perform_init, JS_UNDEFINED,
        2, argv);
  }
  JS_FreeValue (ctx, ns);
  if (!JS_IsException (result))
    JS_FreeValue (ctx, result);

  _gum_quick_scope_leave (&scope);

  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_next_tick)
{
  JSValue callback;

  if (!_gum_quick_args_parse (args, "F", &callback))
    return JS_EXCEPTION;

  JS_DupValue (ctx, callback);
  g_queue_push_tail (&core->current_scope->tick_callbacks,
      g_slice_dup (JSValue, &callback));

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_pin)
{
  core->user_pin_count++;

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_unpin)
{
  if (core->user_pin_count == 0)
    return _gum_quick_throw_literal (ctx, "cannot unpin: script is not pinned");

  core->user_pin_count--;

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timeout)
{
  return gum_quick_core_schedule_callback (core, args, FALSE);
}

GUMJS_DEFINE_FUNCTION (gumjs_set_interval)
{
  return gum_quick_core_schedule_callback (core, args, TRUE);
}

static gboolean
gum_quick_parse_timer_id (JSContext * ctx,
                          JSValueConst val,
                          guint * out_id)
{
  double d = 0.0;

  if (!JS_IsNumber (val) || JS_ToFloat64 (ctx, &d, val) != 0)
    return FALSE;
  if (!isfinite (d) || floor (d) != d || d < 1.0 || d > (double) G_MAXUINT32)
    return FALSE;

  *out_id = (guint) d;
  return TRUE;
}

GUMJS_DEFINE_FUNCTION (gumjs_clear_timer)
{
  guint id = 0;
  GumQuickScheduledCallback * callback;

  if (args->count == 0 || !gum_quick_parse_timer_id (ctx, args->elements[0], &id))
    return JS_UNDEFINED;

  callback = gum_quick_core_try_steal_scheduled_callback (core, id);
  if (callback != NULL)
  {
    _gum_quick_core_pin (core);
    g_source_destroy (callback->source);
  }

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timer_keep_alive)
{
  guint id = 0;
  gboolean keep_alive;
  GumQuickScheduledCallback * callback;

  if (args->count < 2 || !gum_quick_parse_timer_id (ctx, args->elements[0], &id))
    return JS_NewBool (ctx, FALSE);
  if (!_gum_quick_boolean_get (ctx, args->elements[1], &keep_alive))
    return JS_EXCEPTION;

  callback = g_hash_table_lookup (core->scheduled_callbacks,
      GUINT_TO_POINTER (id));
  if (callback == NULL)
    return JS_NewBool (ctx, FALSE);

  if (callback->keep_alive != keep_alive)
  {
    callback->keep_alive = keep_alive;
    if (keep_alive)
      core->active_keepalive_timers++;
    else if (core->active_keepalive_timers > 0)
      core->active_keepalive_timers--;
  }

  return JS_NewBool (ctx, TRUE);
}

GUMJS_DEFINE_FUNCTION (gumjs_create_cancellable)
{
  GCancellable * cancellable;
  JSValue wrapper;

  wrapper = JS_NewObjectClass (ctx, core->cancellable_class);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  cancellable = g_cancellable_new ();
  JS_SetOpaque (wrapper, cancellable);
  return wrapper;
}

static gboolean
gum_quick_sleep_on_timeout (gpointer user_data)
{
  GumQuickPromise * p = user_data;
  gum_quick_promise_resolve_js (p, JS_UNDEFINED);
  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_FUNCTION (gumjs_sleep)
{
  double ms = 0.0;
  JSValue options_val = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  GSource * timer_source;
  JSValue promise;
  guint delay;

  if (args->count == 0)
  {
    JS_ThrowRangeError (ctx,
        "sleep duration must be a non-negative finite number");
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  if (JS_ToFloat64 (ctx, &ms, args->elements[0]) != 0)
    return _gum_quick_promise_reject_current_exception (ctx);

  if (!isfinite (ms) || ms < 0.0)
  {
    JS_ThrowRangeError (ctx,
        "sleep duration must be a non-negative finite number");
    return _gum_quick_promise_reject_current_exception (ctx);
  }

  if (args->count > 1)
    options_val = args->elements[1];

  if (!_gum_quick_cancel_options_parse (ctx, options_val, core, &cancel))
    return _gum_quick_promise_reject_current_exception (ctx);

  p = _gum_quick_promise_new (core, NULL, &cancel,
      GUM_QUICK_PROMISE_FLAG_NONE, &promise);
  if (p == NULL)
    return _gum_quick_promise_reject_current_exception (ctx);

  delay = (ms >= (double) G_MAXINT32) ? (guint) G_MAXINT32 : (guint) trunc (ms);

  timer_source = g_timeout_source_new (delay);
  g_source_set_callback (timer_source, gum_quick_sleep_on_timeout,
      p, (GDestroyNotify) gum_quick_promise_unref);
  gum_quick_promise_attach_source (p, timer_source);
  g_source_unref (timer_source);

  return promise;
}

static void
gum_quick_delete_global_str (JSContext * ctx,
                             JSValueConst global_obj,
                             const char * name)
{
  JSAtom atom = JS_NewAtom (ctx, name);
  if (atom != JS_ATOM_NULL)
  {
    JS_DeleteProperty (ctx, global_obj, atom, 0);
    JS_FreeAtom (ctx, atom);
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_register_abort_runtime)
{
  JSAtom get_cancellable_atom, dispose_atom;
  JSValue global_obj;

  /* One-shot registration called once from built-in abort.js during boot. */
  if (!JS_IsUndefined (core->abort_signal_ctor) || args->count < 4)
    return JS_UNDEFINED;

  get_cancellable_atom = JS_ValueToAtom (ctx, args->elements[1]);
  if (get_cancellable_atom == JS_ATOM_NULL)
    return JS_EXCEPTION;
  dispose_atom = JS_ValueToAtom (ctx, args->elements[2]);
  if (dispose_atom == JS_ATOM_NULL)
  {
    JS_FreeAtom (ctx, get_cancellable_atom);
    return JS_EXCEPTION;
  }

  core->abort_signal_ctor = JS_DupValue (ctx, args->elements[0]);
  core->abort_get_cancellable_atom = get_cancellable_atom;
  core->abort_dispose_atom = dispose_atom;
  core->abort_create_timeout_signal_fn = JS_DupValue (ctx, args->elements[3]);

  global_obj = JS_GetGlobalObject (ctx);
  gum_quick_delete_global_str (ctx, global_obj, "_registerAbortRuntime");
  gum_quick_delete_global_str (ctx, global_obj, "_createCancellable");
  JS_FreeValue (ctx, global_obj);

  return JS_UNDEFINED;
}

JSValue
_gum_quick_promise_resolve (JSContext * ctx,
                            JSValue val)
{
  JSValue funcs[2] = { JS_UNDEFINED, JS_UNDEFINED };
  JSValue promise, res;

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
  {
    JS_FreeValue (ctx, val);
    return JS_EXCEPTION;
  }

  res = JS_Call (ctx, funcs[0], JS_UNDEFINED, 1, &val);
  JS_FreeValue (ctx, funcs[0]);
  JS_FreeValue (ctx, funcs[1]);
  JS_FreeValue (ctx, val);
  if (JS_IsException (res))
  {
    JS_FreeValue (ctx, promise);
    return JS_EXCEPTION;
  }
  JS_FreeValue (ctx, res);
  return promise;
}

JSValue
_gum_quick_promise_reject_current_exception (JSContext * ctx)
{
  JSValue exc = JS_GetException (ctx);
  JSValue funcs[2];
  JSValue promise, res;

  if (JS_IsUninitialized (exc))
    exc = JS_UNDEFINED;

  /* Never swallow uncatchable VM termination (e.g. Process.exit()). */
  if (JS_IsUncatchableError (ctx, exc))
    return JS_Throw (ctx, exc);

  promise = JS_NewPromiseCapability (ctx, funcs);
  if (JS_IsException (promise))
  {
    JS_FreeValue (ctx, exc);
    return JS_EXCEPTION;
  }

  res = JS_Call (ctx, funcs[1], JS_UNDEFINED, 1, &exc);
  JS_FreeValue (ctx, funcs[0]);
  JS_FreeValue (ctx, funcs[1]);
  JS_FreeValue (ctx, exc);
  if (JS_IsException (res))
  {
    JS_FreeValue (ctx, promise);
    return JS_EXCEPTION;
  }
  JS_FreeValue (ctx, res);
  return promise;
}

void
_gum_quick_signal_dispose (JSContext * ctx,
                           GumQuickCore * core,
                           JSValueConst signal_val)
{
  JSValue dispose_fn, res;

  if (JS_IsUndefined (signal_val) || JS_IsNull (signal_val) ||
      core->abort_dispose_atom == JS_ATOM_NULL)
    return;

  dispose_fn = JS_GetProperty (ctx, signal_val, core->abort_dispose_atom);
  if (JS_IsException (dispose_fn))
  {
    JS_FreeValue (ctx, JS_GetException (ctx));
    return;
  }

  if (JS_IsFunction (ctx, dispose_fn))
  {
    res = JS_Call (ctx, dispose_fn, signal_val, 0, NULL);
    if (JS_IsException (res))
      JS_FreeValue (ctx, JS_GetException (ctx));
    else
      JS_FreeValue (ctx, res);
  }
  JS_FreeValue (ctx, dispose_fn);
}

void
_gum_quick_cancel_options_clear (JSContext * ctx,
                                 GumQuickCore * core,
                                 GumQuickAsyncCancel * cancel)
{
  if (cancel == NULL)
    return;

  if (cancel->owns_signal && !JS_IsUndefined (cancel->signal) &&
      ctx != NULL && core != NULL)
    _gum_quick_signal_dispose (ctx, core, cancel->signal);

  JS_FreeValue (ctx, cancel->signal);
  cancel->signal = JS_UNDEFINED;
  g_clear_object (&cancel->user_cancellable);
  cancel->owns_signal = FALSE;
}

gboolean
_gum_quick_signal_get_abort_reason (JSContext * ctx,
                                    GumQuickCore * core,
                                    JSValueConst signal_val,
                                    JSValue * out_reason)
{
  JSValue aborted_val, reason;
  int is_aborted;

  if (JS_IsUndefined (signal_val) || JS_IsNull (signal_val))
    return FALSE;

  aborted_val = JS_GetProperty (ctx, signal_val,
      GUM_QUICK_CORE_ATOM (core, aborted));
  if (JS_IsException (aborted_val))
  {
    JSValue exc = JS_GetException (ctx);
    if (JS_IsUncatchableError (ctx, exc))
      JS_Throw (ctx, exc);
    else
      JS_FreeValue (ctx, exc);
    return FALSE;
  }
  is_aborted = JS_ToBool (ctx, aborted_val);
  JS_FreeValue (ctx, aborted_val);
  if (is_aborted <= 0)
    return FALSE;

  reason = JS_GetProperty (ctx, signal_val, GUM_QUICK_CORE_ATOM (core, reason));
  if (JS_IsException (reason))
  {
    reason = JS_GetException (ctx);
    if (JS_IsUninitialized (reason))
      reason = JS_UNDEFINED;
  }

  *out_reason = reason;
  return TRUE;
}

static gboolean
gum_quick_cancel_options_extract (JSContext * ctx,
                                  JSValueConst options_val,
                                  GumQuickCore * core,
                                  JSValue * out_signal,
                                  gboolean * out_has_timeout,
                                  double * out_timeout_ms,
                                  JSValueConst * out_plain_opts)
{
  JSValue signal_val = JS_UNDEFINED;
  gboolean has_timeout = FALSE;
  double timeout_ms = 0.0;
  JSValueConst plain_opts = JS_UNDEFINED;
  int is_sig = 0;

  *out_signal = JS_UNDEFINED;
  *out_has_timeout = FALSE;
  *out_timeout_ms = 0.0;
  if (out_plain_opts != NULL)
    *out_plain_opts = JS_UNDEFINED;

  if (JS_IsUndefined (options_val) || JS_IsNull (options_val))
    return TRUE;

  if (!JS_IsUndefined (core->abort_signal_ctor))
  {
    is_sig = JS_IsInstanceOf (ctx, options_val, core->abort_signal_ctor);
    if (is_sig < 0)
      return FALSE;
  }

  if (is_sig > 0)
  {
    signal_val = JS_DupValue (ctx, options_val);
  }
  else if (!JS_IsObject (options_val) || JS_IsFunction (ctx, options_val))
  {
    JS_ThrowTypeError (ctx, "options must be an object or AbortSignal");
    return FALSE;
  }
  else
  {
    JSValue raw_sig, raw_timeout;

    plain_opts = options_val;

    raw_sig = JS_GetProperty (ctx, options_val,
        GUM_QUICK_CORE_ATOM (core, signal));
    if (JS_IsException (raw_sig))
      return FALSE;

    if (!JS_IsUndefined (raw_sig) && !JS_IsNull (raw_sig))
    {
      int ok = !JS_IsUndefined (core->abort_signal_ctor)
          ? JS_IsInstanceOf (ctx, raw_sig, core->abort_signal_ctor)
          : 0;
      if (ok <= 0)
      {
        JS_FreeValue (ctx, raw_sig);
        if (ok == 0)
          JS_ThrowTypeError (ctx, "options.signal must be an AbortSignal");
        return FALSE;
      }
      signal_val = raw_sig;
    }
    else
    {
      JS_FreeValue (ctx, raw_sig);
    }

    raw_timeout = JS_GetProperty (ctx, options_val,
        GUM_QUICK_CORE_ATOM (core, timeout));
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
        JS_ThrowRangeError (ctx,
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

  /* Short-circuit already-aborted user signal before allocating timeout sugar. */
  if (!JS_IsUndefined (signal_val))
  {
    JSValue reason = JS_UNDEFINED;
    if (_gum_quick_signal_get_abort_reason (ctx, core, signal_val, &reason))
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
  }

  *out_signal = signal_val;
  *out_has_timeout = has_timeout;
  *out_timeout_ms = timeout_ms;
  if (out_plain_opts != NULL)
    *out_plain_opts = plain_opts;
  return TRUE;
}

gboolean
_gum_quick_cancel_options_validate_sync (JSContext * ctx,
                                         JSValueConst options_val,
                                         GumQuickCore * core,
                                         JSValue * out_signal,
                                         JSValueConst * out_plain_opts)
{
  JSValue signal_val = JS_UNDEFINED;
  gboolean has_timeout = FALSE;
  double timeout_ms = 0.0;

  if (out_signal != NULL)
    *out_signal = JS_UNDEFINED;
  if (out_plain_opts != NULL)
    *out_plain_opts = JS_UNDEFINED;

  if (!gum_quick_cancel_options_extract (ctx, options_val, core,
      &signal_val, &has_timeout, &timeout_ms, out_plain_opts))
    return FALSE;

  if (out_signal != NULL)
    *out_signal = signal_val;
  else
    JS_FreeValue (ctx, signal_val);
  return TRUE;
}

JSValueConst
_gum_quick_cancel_options_plain_object (JSContext * ctx,
                                        JSValueConst options_val,
                                        const GumQuickAsyncCancel * cancel)
{
  if (!JS_IsObject (options_val) || JS_IsFunction (ctx, options_val))
    return JS_UNDEFINED;
  if (cancel != NULL && !JS_IsUndefined (cancel->signal) &&
      JS_IsSameValue (ctx, options_val, cancel->signal))
    return JS_UNDEFINED;
  return options_val;
}

gboolean
_gum_quick_cancel_options_parse (JSContext * ctx,
                                 JSValueConst options_val,
                                 GumQuickCore * core,
                                 GumQuickAsyncCancel * out_cancel)
{
  JSValue signal_val = JS_UNDEFINED;
  gboolean owns_signal = FALSE;
  gboolean has_timeout = FALSE;
  double timeout_ms = 0.0;

  out_cancel->signal = JS_UNDEFINED;
  out_cancel->user_cancellable = NULL;
  out_cancel->owns_signal = FALSE;

  if (!gum_quick_cancel_options_extract (ctx, options_val, core,
      &signal_val, &has_timeout, &timeout_ms, NULL))
    return FALSE;

  /* Synthesize a disposable internal AbortSignal for { timeout } sugar. */
  if (has_timeout)
  {
    JSValue argv[2];
    JSValue merged;

    if (!JS_IsFunction (ctx, core->abort_create_timeout_signal_fn))
    {
      JS_FreeValue (ctx, signal_val);
      _gum_quick_throw_literal (ctx, "AbortSignal runtime not initialized");
      return FALSE;
    }

    argv[0] = JS_NewFloat64 (ctx, timeout_ms);
    argv[1] = signal_val;
    merged = JS_Call (ctx, core->abort_create_timeout_signal_fn, JS_UNDEFINED,
        2, argv);
    JS_FreeValue (ctx, argv[0]);
    JS_FreeValue (ctx, signal_val);
    if (JS_IsException (merged))
      return FALSE;

    signal_val = merged;
    owns_signal = TRUE;
  }

  if (!JS_IsUndefined (signal_val))
  {
    JSValue getter, cwrap;
    GCancellable * c = NULL;

    getter = JS_GetProperty (ctx, signal_val, core->abort_get_cancellable_atom);
    if (JS_IsException (getter))
    {
      if (owns_signal)
        _gum_quick_signal_dispose (ctx, core, signal_val);
      JS_FreeValue (ctx, signal_val);
      return FALSE;
    }

    cwrap = JS_Call (ctx, getter, signal_val, 0, NULL);
    JS_FreeValue (ctx, getter);
    if (JS_IsException (cwrap))
    {
      if (owns_signal)
        _gum_quick_signal_dispose (ctx, core, signal_val);
      JS_FreeValue (ctx, signal_val);
      return FALSE;
    }

    if (!_gum_quick_cancellable_unwrap (ctx, cwrap, core, &c) || c == NULL)
    {
      JS_FreeValue (ctx, cwrap);
      if (owns_signal)
        _gum_quick_signal_dispose (ctx, core, signal_val);
      JS_FreeValue (ctx, signal_val);
      if (!JS_HasException (ctx))
        _gum_quick_throw_literal (ctx, "failed to bind AbortSignal cancellable");
      return FALSE;
    }

    out_cancel->user_cancellable = g_object_ref (c);
    out_cancel->signal = signal_val;
    out_cancel->owns_signal = owns_signal;
    JS_FreeValue (ctx, cwrap);
  }

  return TRUE;
}

GUMJS_DEFINE_FINALIZER (gumjs_cancellable_finalize)
{
  GCancellable * c = JS_GetOpaque (val, core->cancellable_class);
  if (c != NULL)
    g_object_unref (c);
}

GUMJS_DEFINE_FUNCTION (gumjs_cancellable_cancel)
{
  GCancellable * c = NULL;

  if (!_gum_quick_unwrap (ctx, this_val, core->cancellable_class, core,
      (gpointer *) &c))
    return JS_EXCEPTION;

  g_cancellable_cancel (c);
  return JS_UNDEFINED;
}

GUMJS_DEFINE_GETTER (gumjs_cancellable_get_is_cancelled)
{
  GCancellable * c = NULL;

  if (!_gum_quick_unwrap (ctx, this_val, core->cancellable_class, core,
      (gpointer *) &c))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, g_cancellable_is_cancelled (c));
}

gboolean
_gum_quick_cancellable_unwrap (JSContext * ctx,
                               JSValueConst val,
                               GumQuickCore * core,
                               GCancellable ** out_cancellable)
{
  if (JS_IsNull (val) || JS_IsUndefined (val))
  {
    *out_cancellable = NULL;
    return TRUE;
  }

  return _gum_quick_unwrap (ctx, val, core->cancellable_class, core,
      (gpointer *) out_cancellable);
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

GUMJS_DEFINE_FUNCTION (gumjs_emit_error)
{
  GumQuickErrorInfo info = { 0, };
  gint line = 0, col = 0;

  if (!_gum_quick_args_parse (args, "ss?s?|ii",
      &info.message, &info.stack, &info.file_name, &line, &col))
    return JS_EXCEPTION;

  info.line_number = line;
  info.column_number = col;

  if (core->error_emitter != NULL)
    core->error_emitter (&info, core->emitter_data);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_unhandled_exception_callback)
{
  JSValue callback;
  GumQuickExceptionSink * new_sink, * old_sink;

  if (!_gum_quick_args_parse (args, "F?", &callback))
    return JS_EXCEPTION;

  new_sink = !JS_IsNull (callback)
      ? gum_quick_exception_sink_new (callback, core)
      : NULL;

  old_sink = core->unhandled_exception_sink;
  core->unhandled_exception_sink = new_sink;

  if (old_sink != NULL)
    gum_quick_exception_sink_free (old_sink);

  return JS_UNDEFINED;
}

static JSValue
gum_quick_core_schedule_callback (GumQuickCore * self,
                                  GumQuickArgs * args,
                                  gboolean repeat)
{
  JSValue func;
  gsize delay;
  gboolean keep_alive = TRUE;
  guint id;
  GSource * source;
  GumQuickScheduledCallback * callback;

  if (repeat)
  {
    if (!_gum_quick_args_parse (args, "FZ", &func, &delay))
      return JS_EXCEPTION;
  }
  else
  {
    delay = 0;
    if (!_gum_quick_args_parse (args, "F|Zt", &func, &delay, &keep_alive))
      return JS_EXCEPTION;
  }

  if (self->flushing)
    return JS_NewUint32 (self->ctx, 0);

  do
  {
    id = self->next_callback_id++;
    if (id == 0)
      id = self->next_callback_id++;
  }
  while (g_hash_table_contains (self->scheduled_callbacks,
      GUINT_TO_POINTER (id)));

  if (repeat && delay == 0)
    delay = 1;

  source = g_timeout_source_new (delay > G_MAXUINT ? G_MAXUINT : (guint) delay);

  callback = gum_scheduled_callback_new (id, func, repeat, keep_alive, source,
      self);
  g_source_set_callback (source, (GSourceFunc) gum_scheduled_callback_invoke,
      callback, (GDestroyNotify) gum_scheduled_callback_free);

  g_hash_table_insert (self->scheduled_callbacks, GUINT_TO_POINTER (id),
      callback);
  if (keep_alive)
    self->active_keepalive_timers++;
  g_queue_push_tail (&self->current_scope->scheduled_sources, source);

  return JS_NewUint32 (self->ctx, id);
}

static GumQuickScheduledCallback *
gum_quick_core_try_steal_scheduled_callback (GumQuickCore * self,
                                             guint id)
{
  GumQuickScheduledCallback * callback;
  gpointer raw_id;

  raw_id = GUINT_TO_POINTER (id);

  callback = g_hash_table_lookup (self->scheduled_callbacks, raw_id);
  if (callback == NULL)
    return NULL;

  g_hash_table_remove (self->scheduled_callbacks, raw_id);
  if (callback->keep_alive)
  {
    callback->keep_alive = FALSE;
    if (self->active_keepalive_timers > 0)
      self->active_keepalive_timers--;
  }

  return callback;
}

static GumQuickScheduledCallback *
gum_scheduled_callback_new (guint id,
                            JSValueConst func,
                            gboolean repeat,
                            gboolean keep_alive,
                            GSource * source,
                            GumQuickCore * core)
{
  GumQuickScheduledCallback * cb;

  cb = g_slice_new (GumQuickScheduledCallback);
  cb->id = id;
  cb->func = JS_DupValue (core->ctx, func);
  cb->repeat = repeat;
  cb->keep_alive = keep_alive;
  cb->source = source;
  cb->core = core;

  return cb;
}

static void
gum_scheduled_callback_free (GumQuickScheduledCallback * callback)
{
  GumQuickCore * core = callback->core;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, core);
  _gum_quick_core_unpin (core);
  JS_FreeValue (core->ctx, callback->func);
  _gum_quick_scope_leave (&scope);

  g_slice_free (GumQuickScheduledCallback, callback);
}

static gboolean
gum_scheduled_callback_invoke (GumQuickScheduledCallback * self)
{
  GumQuickCore * core = self->core;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, self->core);

  _gum_quick_scope_call_void (&scope, self->func, JS_UNDEFINED, 0, NULL);

  if (!self->repeat)
  {
    if (gum_quick_core_try_steal_scheduled_callback (core, self->id) != NULL)
      _gum_quick_core_pin (core);
  }

  _gum_quick_scope_leave (&scope);

  return self->repeat;
}

static GumQuickExceptionSink *
gum_quick_exception_sink_new (JSValueConst callback,
                              GumQuickCore * core)
{
  GumQuickExceptionSink * sink;

  sink = g_slice_new (GumQuickExceptionSink);
  sink->callback = JS_DupValue (core->ctx, callback);
  sink->core = core;

  return sink;
}

static void
gum_quick_exception_sink_free (GumQuickExceptionSink * sink)
{
  JS_FreeValue (sink->core->ctx, sink->callback);

  g_slice_free (GumQuickExceptionSink, sink);
}

static void
gum_quick_exception_sink_handle_exception (GumQuickExceptionSink * self,
                                           JSValueConst exception)
{
  JSContext * ctx = self->core->ctx;
  JSValue result;

  result = JS_Call (ctx, self->callback, JS_UNDEFINED, 1, &exception);
  if (JS_IsException (result))
    JS_FreeValue (ctx, JS_GetException (ctx));
  else
    JS_FreeValue (ctx, result);
}

static void
gum_quick_core_setup_atoms (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;

#define GUM_SETUP_ATOM(id) \
    GUM_SETUP_ATOM_NAMED (id, G_STRINGIFY (id))
#define GUM_SETUP_ATOM_NAMED(id, name) \
    GUM_QUICK_CORE_ATOM (self, id) = JS_NewAtom (ctx, name)

  GUM_SETUP_ATOM (aborted);
  GUM_SETUP_ATOM (autoClose);
  GUM_SETUP_ATOM (ip);
  GUM_SETUP_ATOM (length);
  GUM_SETUP_ATOM (partialData);
  GUM_SETUP_ATOM (partialSize);
  GUM_SETUP_ATOM (path);
  GUM_SETUP_ATOM (port);
  GUM_SETUP_ATOM (prototype);
  GUM_SETUP_ATOM (reason);
  GUM_SETUP_ATOM (signal);
  GUM_SETUP_ATOM (timeout);

#undef GUM_SETUP_ATOM_NAMED
#undef GUM_SETUP_ATOM
}

static void
gum_quick_core_teardown_atoms (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;

#define GUM_TEARDOWN_ATOM(id) \
    JS_FreeAtom (ctx, GUM_QUICK_CORE_ATOM (self, id)); \
    GUM_QUICK_CORE_ATOM (self, id) = JS_ATOM_NULL

  GUM_TEARDOWN_ATOM (aborted);
  GUM_TEARDOWN_ATOM (autoClose);
  GUM_TEARDOWN_ATOM (ip);
  GUM_TEARDOWN_ATOM (length);
  GUM_TEARDOWN_ATOM (partialData);
  GUM_TEARDOWN_ATOM (partialSize);
  GUM_TEARDOWN_ATOM (path);
  GUM_TEARDOWN_ATOM (port);
  GUM_TEARDOWN_ATOM (prototype);
  GUM_TEARDOWN_ATOM (reason);
  GUM_TEARDOWN_ATOM (signal);
  GUM_TEARDOWN_ATOM (timeout);

#undef GUM_TEARDOWN_ATOM
}

static JSValue
gum_quick_core_rethrow_parse_error (JSContext * ctx,
                                    const gchar * name)
{
  JSValue exception_val, stack_val, message_val, line_val, name_val;
  const char * message;
  const char * err_name;
  gboolean is_syntax = FALSE;
  uint32_t line = 0;

  exception_val = JS_GetException (ctx);
  if (JS_IsUncatchableError (ctx, exception_val))
    return JS_Throw (ctx, exception_val);

  /* Reading .stack first triggers Error.prepareStackTrace which populates lineNumber. */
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
    _gum_quick_throw (ctx, "could not parse '%s' line %u: %s",
        name, line, message != NULL ? message : "syntax error");
  }

  if (message != NULL)
    JS_FreeCString (ctx, message);
  JS_FreeValue (ctx, line_val);
  JS_FreeValue (ctx, message_val);
  JS_FreeValue (ctx, exception_val);

  return JS_EXCEPTION;
}
