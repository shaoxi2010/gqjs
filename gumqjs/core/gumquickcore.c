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

#include "gumffi.h"
#include "gumquickmacros.h"
#include "gumqjsscript-priv.h"
#include "gumsourcemap.h"

#include <string.h>
#include <glib/gprintf.h>

#ifndef GQJS_VERSION
# define GQJS_VERSION "0.2.0"
#endif

#define GUM_QUICK_FFI_FUNCTION_PARAMS_EMPTY { NULL, }

typedef struct _GumQuickWeakCallback GumQuickWeakCallback;
typedef struct _GumQuickFlushCallback GumQuickFlushCallback;
typedef struct _GumQuickModuleInitOperation GumQuickModuleInitOperation;
typedef guint GumMemoryValueType;
typedef struct _GumQuickFFIFunctionParams GumQuickFFIFunctionParams;
typedef guint8 GumQuickSchedulingBehavior;
typedef guint8 GumQuickReturnValueShape;
typedef struct _GumQuickFFIFunction GumQuickFFIFunction;
typedef struct _GumQuickCallbackContext GumQuickCallbackContext;

struct _GumQuickFlushCallback
{
  GumQuickFlushNotify func;
  gpointer data;
  GDestroyNotify data_destroy;
};

struct _GumQuickModuleInitOperation
{
  JSValue module;
  JSValue perform_init;

  GumQuickCore * core;
};

struct _GumQuickWeakRef
{
  JSValue target;
  GArray * callbacks;
};

struct _GumQuickWeakCallback
{
  guint id;
  JSValue callback;
};

struct _GumQuickScheduledCallback
{
  gint id;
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

enum _GumMemoryValueType
{
  GUM_MEMORY_VALUE_POINTER,
  GUM_MEMORY_VALUE_S8,
  GUM_MEMORY_VALUE_U8,
  GUM_MEMORY_VALUE_S16,
  GUM_MEMORY_VALUE_U16,
  GUM_MEMORY_VALUE_S32,
  GUM_MEMORY_VALUE_U32,
  GUM_MEMORY_VALUE_S64,
  GUM_MEMORY_VALUE_U64,
  GUM_MEMORY_VALUE_LONG,
  GUM_MEMORY_VALUE_ULONG,
  GUM_MEMORY_VALUE_FLOAT,
  GUM_MEMORY_VALUE_DOUBLE,
  GUM_MEMORY_VALUE_BYTE_ARRAY,
  GUM_MEMORY_VALUE_C_STRING,
  GUM_MEMORY_VALUE_UTF8_STRING,
  GUM_MEMORY_VALUE_UTF16_STRING
};

struct _GumQuickFFIFunctionParams
{
  GCallback implementation;
  JSValueConst return_type;
  JSValueConst argument_types;
  const gchar * abi_name;
  GumQuickSchedulingBehavior scheduling;
  GumQuickReturnValueShape return_shape;

  JSContext * ctx;
};

enum _GumQuickSchedulingBehavior
{
  GUM_QUICK_SCHEDULING_COOPERATIVE,
  GUM_QUICK_SCHEDULING_EXCLUSIVE
};

enum _GumQuickReturnValueShape
{
  GUM_QUICK_RETURN_PLAIN,
  GUM_QUICK_RETURN_DETAILED
};

struct _GumQuickFFIFunction
{
  GumQuickNativePointer native_pointer;

  GCallback implementation;
  GumQuickSchedulingBehavior scheduling;
  GumQuickReturnValueShape return_shape;
  ffi_cif cif;
  ffi_type ** atypes;
  gsize arglist_size;
  gboolean is_variadic;
  guint nargs_fixed;
  ffi_abi abi;
  GSList * data;
};

struct _GumQuickCallbackContext
{
  JSValue wrapper;
  gboolean active;
  gint * system_error;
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
GUMJS_DECLARE_FUNCTION (gumjs_create_cancellable)
GUMJS_DECLARE_FINALIZER (gumjs_cancellable_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_cancellable_cancel)
GUMJS_DECLARE_GETTER (gumjs_cancellable_get_is_cancelled)
GUMJS_DECLARE_FUNCTION (gumjs_gc)
GUMJS_DECLARE_FUNCTION (gumjs_emit_log)
GUMJS_DECLARE_FUNCTION (gumjs_emit_error)
GUMJS_DECLARE_FUNCTION (gumjs_set_unhandled_exception_callback)

GUMJS_DECLARE_FUNCTION (gumjs_script_evaluate)
GUMJS_DECLARE_FUNCTION (gumjs_script_load)
static gboolean gum_quick_core_init_module (GumQuickModuleInitOperation * op);
GUMJS_DECLARE_FUNCTION (gumjs_script_register_source_map)
GUMJS_DECLARE_FUNCTION (gumjs_script_find_source_map)
GUMJS_DECLARE_FUNCTION (gumjs_script_next_tick)
GUMJS_DECLARE_FUNCTION (gumjs_script_pin)
GUMJS_DECLARE_FUNCTION (gumjs_script_unpin)
GUMJS_DECLARE_FUNCTION (gumjs_script_bind_weak)
GUMJS_DECLARE_FUNCTION (gumjs_script_unbind_weak)

GUMJS_DECLARE_FINALIZER (gumjs_weak_ref_finalize)
static gboolean gum_quick_core_invoke_pending_weak_callbacks_in_idle (
    GumQuickCore * self);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_int64_construct)
GUMJS_DECLARE_FINALIZER (gumjs_int64_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_int64_add)
GUMJS_DECLARE_FUNCTION (gumjs_int64_sub)
GUMJS_DECLARE_FUNCTION (gumjs_int64_and)
GUMJS_DECLARE_FUNCTION (gumjs_int64_or)
GUMJS_DECLARE_FUNCTION (gumjs_int64_xor)
GUMJS_DECLARE_FUNCTION (gumjs_int64_shr)
GUMJS_DECLARE_FUNCTION (gumjs_int64_shl)
GUMJS_DECLARE_FUNCTION (gumjs_int64_not)
GUMJS_DECLARE_FUNCTION (gumjs_int64_compare)
GUMJS_DECLARE_FUNCTION (gumjs_int64_to_number)
GUMJS_DECLARE_FUNCTION (gumjs_int64_to_string)
GUMJS_DECLARE_FUNCTION (gumjs_int64_to_json)
GUMJS_DECLARE_FUNCTION (gumjs_int64_value_of)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_uint64_construct)
GUMJS_DECLARE_FINALIZER (gumjs_uint64_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_add)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_sub)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_and)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_or)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_xor)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_shr)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_shl)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_not)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_compare)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_to_number)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_to_string)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_to_json)
GUMJS_DECLARE_FUNCTION (gumjs_uint64_value_of)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_native_pointer_construct)
GUMJS_DECLARE_FINALIZER (gumjs_native_pointer_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_is_null)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_add)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_sub)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_and)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_or)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_xor)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_shr)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_shl)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_not)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_compare)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_to_int32)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_to_uint32)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_to_string)
GUMJS_DECLARE_FUNCTION (gumjs_native_pointer_to_json)

static JSValue gumjs_native_pointer_handle_read (JSContext * ctx,
    JSValueConst this_val, GumMemoryValueType type, GumQuickArgs * args,
    GumQuickCore * core);
static JSValue gumjs_native_pointer_handle_write (JSContext * ctx,
    JSValueConst this_val, GumMemoryValueType type, GumQuickArgs * args,
    GumQuickCore * core);

#define GUMJS_DEFINE_NATIVE_POINTER_READ(T) \
    GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_read_##T) \
    { \
      return gumjs_native_pointer_handle_read (ctx, this_val, \
          GUM_MEMORY_VALUE_##T, args, core); \
    }
#define GUMJS_DEFINE_MEMORY_WRITE(T) \
    GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_write_##T) \
    { \
      return gumjs_native_pointer_handle_write (ctx, this_val, \
          GUM_MEMORY_VALUE_##T, args, core); \
    }
#define GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE(T) \
    GUMJS_DEFINE_NATIVE_POINTER_READ (T); \
    GUMJS_DEFINE_MEMORY_WRITE (T)

#define GUMJS_EXPORT_NATIVE_POINTER_READ(N, T) \
    JS_CFUNC_DEF ("read" N, 0, gumjs_native_pointer_read_##T)
#define GUMJS_EXPORT_MEMORY_WRITE(N, T) \
    JS_CFUNC_DEF ("write" N, 0, gumjs_native_pointer_write_##T)
#define GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE(N, T) \
    GUMJS_EXPORT_NATIVE_POINTER_READ (N, T), \
    GUMJS_EXPORT_MEMORY_WRITE (N, T)

GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (POINTER)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (S8)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (U8)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (S16)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (U16)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (S32)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (U32)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (S64)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (U64)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (LONG)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (ULONG)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (FLOAT)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (DOUBLE)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (BYTE_ARRAY)
GUMJS_DEFINE_NATIVE_POINTER_READ (C_STRING)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (UTF8_STRING)
GUMJS_DEFINE_NATIVE_POINTER_READ_WRITE (UTF16_STRING)

GUMJS_DECLARE_FUNCTION (gumjs_array_buffer_wrap)
GUMJS_DECLARE_FUNCTION (gumjs_array_buffer_unwrap)

GUMJS_DECLARE_FINALIZER (gumjs_native_resource_finalize)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_native_function_construct)
GUMJS_DECLARE_FINALIZER (gumjs_native_function_finalize)
GUMJS_DECLARE_CALL_HANDLER (gumjs_native_function_invoke)
GUMJS_DECLARE_FUNCTION (gumjs_native_function_call)
GUMJS_DECLARE_FUNCTION (gumjs_native_function_apply)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_system_function_construct)
GUMJS_DECLARE_FINALIZER (gumjs_system_function_finalize)
GUMJS_DECLARE_CALL_HANDLER (gumjs_system_function_invoke)
GUMJS_DECLARE_FUNCTION (gumjs_system_function_call)
GUMJS_DECLARE_FUNCTION (gumjs_system_function_apply)

static GumQuickFFIFunction * gumjs_ffi_function_new (JSContext * ctx,
    const GumQuickFFIFunctionParams * params, GumQuickCore * core);
static void gum_quick_ffi_function_finalize (GumQuickFFIFunction * func);
static JSValue gum_quick_ffi_function_invoke (GumQuickFFIFunction * self,
    JSContext * ctx, GCallback implementation, guint argc, JSValueConst * argv,
    GumQuickCore * core);
static JSValue gumjs_ffi_function_invoke (JSContext * ctx,
    JSValueConst func_obj, JSClassID klass, GumQuickArgs * args,
    GumQuickCore * core);
static JSValue gumjs_ffi_function_call (JSContext * ctx, JSValueConst func_obj,
    JSClassID klass, GumQuickArgs * args, GumQuickCore * core);
static JSValue gumjs_ffi_function_apply (JSContext * ctx, JSValueConst func_obj,
    JSClassID klass, GumQuickArgs * args, GumQuickCore * core);
static gboolean gumjs_ffi_function_get (JSContext * ctx, JSValueConst func_obj,
    JSValueConst receiver, JSClassID klass, GumQuickCore * core,
    GumQuickFFIFunction ** func, GCallback * implementation);

static gboolean gum_quick_ffi_function_params_init (
    GumQuickFFIFunctionParams * params, GumQuickReturnValueShape return_shape,
    GumQuickArgs * args);
static void gum_quick_ffi_function_params_destroy (
    GumQuickFFIFunctionParams * params);

static gboolean gum_quick_scheduling_behavior_get (JSContext * ctx,
    JSValueConst val, GumQuickSchedulingBehavior * behavior);

GUMJS_DECLARE_CONSTRUCTOR (gumjs_native_callback_construct)
GUMJS_DECLARE_FINALIZER (gumjs_native_callback_finalize)
static void gum_quick_native_callback_finalize (GumQuickNativeCallback * func);
static void gum_quick_native_callback_invoke (ffi_cif * cif,
    void * return_value, void ** args, void * user_data);

GUMJS_DECLARE_FINALIZER (gumjs_callback_context_finalize)
GUMJS_DECLARE_GETTER (gumjs_callback_context_get_system_error)
GUMJS_DECLARE_SETTER (gumjs_callback_context_set_system_error)
static JSValue gum_quick_callback_context_new (GumQuickCore * core,
    gint * system_error, GumQuickCallbackContext ** context);
static gboolean gum_quick_callback_context_get (JSContext * ctx,
    JSValueConst val, GumQuickCore * core, GumQuickCallbackContext ** ic);

static JSValue gumjs_source_map_new (const gchar * json, GumQuickCore * core);
GUMJS_DECLARE_CONSTRUCTOR (gumjs_source_map_construct)
GUMJS_DECLARE_FINALIZER (gumjs_source_map_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_source_map_resolve)

static JSValue gum_quick_core_schedule_callback (GumQuickCore * self,
    GumQuickArgs * args, gboolean repeat);
static GumQuickScheduledCallback * gum_quick_core_try_steal_scheduled_callback (
    GumQuickCore * self, gint id);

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

static gboolean gum_quick_ffi_type_get (JSContext * ctx, JSValueConst val,
    GumQuickCore * core, ffi_type ** type, GSList ** data);
static gboolean gum_quick_ffi_abi_get (JSContext * ctx, const gchar * name,
    ffi_abi * abi);
static gboolean gum_quick_value_to_ffi (JSContext * ctx, JSValueConst sval,
    const ffi_type * type, GumQuickCore * core, gpointer val);
static JSValue gum_quick_value_from_ffi (JSContext * ctx,
    gconstpointer val, const ffi_type * type, GumQuickCore * core);

static void gum_quick_core_setup_atoms (GumQuickCore * self);
static const gchar * gum_quick_core_system_error_field_name (void);
static void gum_quick_core_teardown_atoms (GumQuickCore * self);

static const JSCFunctionListEntry gumjs_root_entries[] =
{
  JS_CFUNC_DEF ("_setTimeout", 0, gumjs_set_timeout),
  JS_CFUNC_DEF ("_setInterval", 0, gumjs_set_interval),
  JS_CFUNC_DEF ("clearTimeout", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("clearInterval", 1, gumjs_clear_timer),
  JS_CFUNC_DEF ("_setTimerKeepAlive", 2, gumjs_set_timer_keep_alive),
  JS_CFUNC_DEF ("_createCancellable", 0, gumjs_create_cancellable),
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
  JS_CFUNC_DEF ("registerSourceMap", 0, gumjs_script_register_source_map),
  JS_CFUNC_DEF ("_findSourceMap", 0, gumjs_script_find_source_map),
  JS_CFUNC_DEF ("_nextTick", 0, gumjs_script_next_tick),
  JS_CFUNC_DEF ("pin", 0, gumjs_script_pin),
  JS_CFUNC_DEF ("unpin", 0, gumjs_script_unpin),
  JS_CFUNC_DEF ("bindWeak", 0, gumjs_script_bind_weak),
  JS_CFUNC_DEF ("unbindWeak", 0, gumjs_script_unbind_weak),
};

static const JSClassDef gumjs_weak_ref_def =
{
  .class_name = "WeakRef",
  .finalizer = gumjs_weak_ref_finalize,
};

static const JSClassDef gumjs_int64_def =
{
  .class_name = "Int64",
  .finalizer = gumjs_int64_finalize,
};

static const JSCFunctionListEntry gumjs_int64_entries[] =
{
  JS_CFUNC_DEF ("add", 0, gumjs_int64_add),
  JS_CFUNC_DEF ("sub", 0, gumjs_int64_sub),
  JS_CFUNC_DEF ("and", 0, gumjs_int64_and),
  JS_CFUNC_DEF ("or", 0, gumjs_int64_or),
  JS_CFUNC_DEF ("xor", 0, gumjs_int64_xor),
  JS_CFUNC_DEF ("shr", 0, gumjs_int64_shr),
  JS_CFUNC_DEF ("shl", 0, gumjs_int64_shl),
  JS_CFUNC_DEF ("not", 0, gumjs_int64_not),
  JS_CFUNC_DEF ("compare", 0, gumjs_int64_compare),
  JS_CFUNC_DEF ("toNumber", 0, gumjs_int64_to_number),
  JS_CFUNC_DEF ("toString", 0, gumjs_int64_to_string),
  JS_CFUNC_DEF ("toJSON", 0, gumjs_int64_to_json),
  JS_CFUNC_DEF ("valueOf", 0, gumjs_int64_value_of),
};

static const JSClassDef gumjs_uint64_def =
{
  .class_name = "UInt64",
  .finalizer = gumjs_uint64_finalize,
};

static const JSCFunctionListEntry gumjs_uint64_entries[] =
{
  JS_CFUNC_DEF ("add", 0, gumjs_uint64_add),
  JS_CFUNC_DEF ("sub", 0, gumjs_uint64_sub),
  JS_CFUNC_DEF ("and", 0, gumjs_uint64_and),
  JS_CFUNC_DEF ("or", 0, gumjs_uint64_or),
  JS_CFUNC_DEF ("xor", 0, gumjs_uint64_xor),
  JS_CFUNC_DEF ("shr", 0, gumjs_uint64_shr),
  JS_CFUNC_DEF ("shl", 0, gumjs_uint64_shl),
  JS_CFUNC_DEF ("not", 0, gumjs_uint64_not),
  JS_CFUNC_DEF ("compare", 0, gumjs_uint64_compare),
  JS_CFUNC_DEF ("toNumber", 0, gumjs_uint64_to_number),
  JS_CFUNC_DEF ("toString", 0, gumjs_uint64_to_string),
  JS_CFUNC_DEF ("toJSON", 0, gumjs_uint64_to_json),
  JS_CFUNC_DEF ("valueOf", 0, gumjs_uint64_value_of),
};

static const JSClassDef gumjs_native_pointer_def =
{
  .class_name = "NativePointer",
  .finalizer = gumjs_native_pointer_finalize,
};

static const JSCFunctionListEntry gumjs_native_pointer_entries[] =
{
  JS_CFUNC_DEF ("isNull", 0, gumjs_native_pointer_is_null),
  JS_CFUNC_DEF ("add", 0, gumjs_native_pointer_add),
  JS_CFUNC_DEF ("sub", 0, gumjs_native_pointer_sub),
  JS_CFUNC_DEF ("and", 0, gumjs_native_pointer_and),
  JS_CFUNC_DEF ("or", 0, gumjs_native_pointer_or),
  JS_CFUNC_DEF ("xor", 0, gumjs_native_pointer_xor),
  JS_CFUNC_DEF ("shr", 0, gumjs_native_pointer_shr),
  JS_CFUNC_DEF ("shl", 0, gumjs_native_pointer_shl),
  JS_CFUNC_DEF ("not", 0, gumjs_native_pointer_not),
  JS_CFUNC_DEF ("compare", 0, gumjs_native_pointer_compare),
  JS_CFUNC_DEF ("toInt32", 0, gumjs_native_pointer_to_int32),
  JS_CFUNC_DEF ("toUInt32", 0, gumjs_native_pointer_to_uint32),
  JS_CFUNC_DEF ("toString", 0, gumjs_native_pointer_to_string),
  JS_CFUNC_DEF ("toJSON", 0, gumjs_native_pointer_to_json),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Pointer", POINTER),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("S8", S8),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("U8", U8),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("S16", S16),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("U16", U16),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("S32", S32),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("U32", U32),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("S64", S64),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("U64", U64),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Short", S16),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("UShort", U16),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Int", S32),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("UInt", U32),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Long", LONG),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("ULong", ULONG),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Float", FLOAT),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Double", DOUBLE),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("ByteArray", BYTE_ARRAY),
  GUMJS_EXPORT_NATIVE_POINTER_READ ("CString", C_STRING),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Utf8String", UTF8_STRING),
  GUMJS_EXPORT_NATIVE_POINTER_READ_WRITE ("Utf16String", UTF16_STRING),
};

static const JSCFunctionListEntry gumjs_array_buffer_class_entries[] =
{
  JS_CFUNC_DEF ("wrap", 0, gumjs_array_buffer_wrap),
};

static const JSCFunctionListEntry gumjs_array_buffer_instance_entries[] =
{
  JS_CFUNC_DEF ("unwrap", 0, gumjs_array_buffer_unwrap),
};

static const JSClassDef gumjs_native_resource_def =
{
  .class_name = "NativeResource",
  .finalizer = gumjs_native_resource_finalize,
};

static const JSClassDef gumjs_native_function_def =
{
  .class_name = "NativeFunction",
  .finalizer = gumjs_native_function_finalize,
  .call = gumjs_native_function_invoke,
};

static const JSCFunctionListEntry gumjs_native_function_entries[] =
{
  JS_CFUNC_DEF ("call", 0, gumjs_native_function_call),
  JS_CFUNC_DEF ("apply", 2, gumjs_native_function_apply),
};

static const JSClassDef gumjs_system_function_def =
{
  .class_name = "SystemFunction",
  .finalizer = gumjs_system_function_finalize,
  .call = gumjs_system_function_invoke,
};

static const JSCFunctionListEntry gumjs_system_function_entries[] =
{
  JS_CFUNC_DEF ("call", 0, gumjs_system_function_call),
  JS_CFUNC_DEF ("apply", 2, gumjs_system_function_apply),
};

static const JSClassDef gumjs_native_callback_def =
{
  .class_name = "NativeCallback",
  .finalizer = gumjs_native_callback_finalize,
};

static const JSClassDef gumjs_callback_context_def =
{
  .class_name = "CallbackContext",
  .finalizer = gumjs_callback_context_finalize,
};

static const JSCFunctionListEntry gumjs_callback_context_entries[] =
{
#ifdef G_OS_WIN32
  JS_CGETSET_DEF ("lastError", gumjs_callback_context_get_system_error,
      gumjs_callback_context_set_system_error),
#else
  JS_CGETSET_DEF ("errno", gumjs_callback_context_get_system_error,
      gumjs_callback_context_set_system_error),
#endif
};

static const JSClassDef gumjs_source_map_def =
{
  .class_name = "SourceMap",
  .finalizer = gumjs_source_map_finalize,
};

static const JSCFunctionListEntry gumjs_source_map_entries[] =
{
  JS_CFUNC_DEF ("_resolve", 0, gumjs_source_map_resolve),
};

void
_gum_quick_core_init (GumQuickCore * self,
                      GumQjsScript * script,
                      JSContext * ctx,
                      JSValue ns,
                      GRecMutex * mutex,
                      GumESProgram * program,
                      GumQuickLogEmitter log_emitter,
                      GumQuickErrorEmitter error_emitter,
                      gpointer emitter_data,
                      GumScriptScheduler * scheduler)
{
  JSRuntime * rt;
  JSValue global_obj, obj, proto, ctor;

  rt = JS_GetRuntime (ctx);

  global_obj = JS_GetGlobalObject (ctx);

  g_object_get (script, "backend", &self->backend, NULL);
  g_object_unref (self->backend);

  self->script = script;
  self->program = program;
  self->log_emitter = log_emitter;
  self->error_emitter = error_emitter;
  self->emitter_data = emitter_data;
  self->scheduler = scheduler;
  self->rt = rt;
  self->ctx = ctx;
  self->module_data =
      g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->current_scope = NULL;

  gum_quick_core_setup_atoms (self);

  self->mutex = mutex;
  self->usage_count = 0;
  self->mutex_depth = 0;
  self->flush_notify = NULL;
  self->flush_data = NULL;
  self->flush_data_destroy = NULL;

  self->unhandled_rejections = g_hash_table_new (NULL, NULL);
  JS_SetHostPromiseRejectionTracker (rt,
      gum_quick_core_on_promise_rejection, self);

  self->weak_callbacks = g_hash_table_new (NULL, NULL);
  self->next_weak_callback_id = 1;
  ctor = JS_GetPropertyStr (ctx, global_obj, "WeakMap");
  proto = JS_GetProperty (ctx, ctor, GUM_QUICK_CORE_ATOM (self, prototype));
  self->weak_objects = JS_CallConstructor (ctx, ctor, 0, NULL);
  self->weak_map_ctor = ctor;
  self->weak_map_get_method = JS_GetPropertyStr (ctx, proto, "get");
  self->weak_map_set_method = JS_GetPropertyStr (ctx, proto, "set");
  self->weak_map_delete_method = JS_GetPropertyStr (ctx, proto, "delete");
  JS_FreeValue (ctx, proto);

  self->scheduled_callbacks = g_hash_table_new (NULL, NULL);
  self->next_callback_id = 1;
  self->active_keepalive_timers = 0;

  g_queue_init (&self->deferred_tick_callbacks);
  self->pending_jobs_source = NULL;

  self->subclasses = g_hash_table_new (NULL, NULL);

  JS_SetPropertyFunctionList (ctx, ns, gumjs_root_entries,
      G_N_ELEMENTS (gumjs_root_entries));

  _gum_quick_create_class (ctx, &gumjs_cancellable_def, self,
      &self->cancellable_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_cancellable_entries,
      G_N_ELEMENTS (gumjs_cancellable_entries));

  obj = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, obj, gumjs_script_entries,
      G_N_ELEMENTS (gumjs_script_entries));
  JS_DefinePropertyValueStr (ctx, ns, "Script", obj, JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_weak_ref_def, self,
      &self->weak_ref_class, &proto);

  _gum_quick_create_class (ctx, &gumjs_int64_def, self, &self->int64_class,
      &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_int64_construct,
      gumjs_int64_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_int64_entries,
      G_N_ELEMENTS (gumjs_int64_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_int64_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_uint64_def, self, &self->uint64_class,
      &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_uint64_construct,
      gumjs_uint64_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_uint64_entries,
      G_N_ELEMENTS (gumjs_uint64_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_uint64_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_native_pointer_def, self,
      &self->native_pointer_class, &proto);
  self->native_pointer_proto = JS_DupValue (ctx, proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_native_pointer_construct,
      gumjs_native_pointer_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_native_pointer_entries,
      G_N_ELEMENTS (gumjs_native_pointer_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_native_pointer_def.class_name, ctor,
      JS_PROP_C_W_E);

  obj = JS_GetPropertyStr (ctx, global_obj, "ArrayBuffer");
  JS_SetPropertyFunctionList (ctx, obj, gumjs_array_buffer_class_entries,
      G_N_ELEMENTS (gumjs_array_buffer_class_entries));
  proto = JS_GetProperty (ctx, obj, GUM_QUICK_CORE_ATOM (self, prototype));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_array_buffer_instance_entries,
      G_N_ELEMENTS (gumjs_array_buffer_instance_entries));
  JS_FreeValue (ctx, proto);
  JS_FreeValue (ctx, obj);

  _gum_quick_create_subclass (ctx, &gumjs_native_resource_def,
      self->native_pointer_class, self->native_pointer_proto, self,
      &self->native_resource_class, &proto);

  _gum_quick_create_subclass (ctx, &gumjs_native_function_def,
      self->native_pointer_class, self->native_pointer_proto, self,
      &self->native_function_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_native_function_construct,
      gumjs_native_function_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_native_function_entries,
      G_N_ELEMENTS (gumjs_native_function_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_native_function_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_system_function_def,
      self->native_pointer_class, self->native_pointer_proto, self,
      &self->system_function_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_system_function_construct,
      gumjs_system_function_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_system_function_entries,
      G_N_ELEMENTS (gumjs_system_function_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_system_function_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_subclass (ctx, &gumjs_native_callback_def,
      self->native_pointer_class, self->native_pointer_proto, self,
      &self->native_callback_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_native_callback_construct,
      gumjs_native_callback_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_DefinePropertyValueStr (ctx, ns, gumjs_native_callback_def.class_name,
      ctor, JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_callback_context_def, self,
      &self->callback_context_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_callback_context_entries,
      G_N_ELEMENTS (gumjs_callback_context_entries));

  _gum_quick_create_class (ctx, &gumjs_source_map_def, self,
      &self->source_map_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_source_map_construct,
      gumjs_source_map_def.class_name, 0, JS_CFUNC_constructor, 0);
  self->source_map_ctor = JS_DupValue (ctx, ctor);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_source_map_entries,
      G_N_ELEMENTS (gumjs_source_map_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_source_map_def.class_name, ctor,
      JS_PROP_C_W_E);

  JS_FreeValue (ctx, global_obj);
}

gboolean
_gum_quick_core_flush (GumQuickCore * self,
                       GumQuickFlushNotify flush_notify,
                       gpointer flush_data,
                       GDestroyNotify flush_data_destroy)
{
  JSContext * ctx = self->ctx;
  GHashTableIter iter;
  GumQuickScheduledCallback * callback;
  JSValue old_objects;
  gboolean done;

  self->flush_notify = flush_notify;
  self->flush_data = flush_data;
  self->flush_data_destroy = flush_data_destroy;

  gum_quick_core_clear_deferred_jobs (self);

  if (self->usage_count > 1)
    return FALSE;

  g_hash_table_iter_init (&iter, self->scheduled_callbacks);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &callback))
  {
    callback->keep_alive = FALSE;
    _gum_quick_core_pin (self);
    g_source_destroy (callback->source);
  }
  g_hash_table_remove_all (self->scheduled_callbacks);
  self->active_keepalive_timers = 0;

  if (self->usage_count > 1)
    return FALSE;

  old_objects = self->weak_objects;
  self->weak_objects = JS_CallConstructor (ctx, self->weak_map_ctor, 0, NULL);
  JS_FreeValue (ctx, old_objects);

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
  g_source_set_callback (source, (GSourceFunc) gum_quick_flush_callback_notify,
      cb, (GDestroyNotify) gum_quick_flush_callback_free);
  g_source_attach (source,
      gum_script_scheduler_get_js_context (self->scheduler));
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

  g_assert (g_hash_table_size (self->weak_callbacks) == 0);

  gum_quick_core_clear_deferred_jobs (self);

  JS_SetHostPromiseRejectionTracker (self->rt, NULL, NULL);
  if (self->unhandled_rejections != NULL)
  {
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, self->unhandled_rejections);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      JSValue * stored = value;
      JS_FreeValue (ctx, *stored);
      g_slice_free (JSValue, stored);
    }
    g_hash_table_remove_all (self->unhandled_rejections);
  }

  g_clear_pointer (&self->unhandled_exception_sink,
      gum_quick_exception_sink_free);

  JS_FreeValue (ctx, self->source_map_ctor);
  JS_FreeValue (ctx, self->native_pointer_proto);

  JS_FreeValue (ctx, self->weak_objects);
  JS_FreeValue (ctx, self->weak_map_ctor);
  JS_FreeValue (ctx, self->weak_map_get_method);
  JS_FreeValue (ctx, self->weak_map_set_method);
  JS_FreeValue (ctx, self->weak_map_delete_method);
  self->weak_objects = JS_NULL;
  self->weak_map_ctor = JS_NULL;
  self->weak_map_get_method = JS_NULL;
  self->weak_map_set_method = JS_NULL;
  self->weak_map_delete_method = JS_NULL;

  gum_quick_core_teardown_atoms (self);
}

void
_gum_quick_core_finalize (GumQuickCore * self)
{
  g_hash_table_unref (self->subclasses);
  self->subclasses = NULL;

  g_hash_table_unref (self->scheduled_callbacks);
  self->scheduled_callbacks = NULL;

  g_hash_table_unref (self->weak_callbacks);
  self->weak_callbacks = NULL;

  g_clear_pointer (&self->unhandled_rejections, g_hash_table_unref);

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
      gum_qjs_script_is_exit_requested (self->script))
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
  core->mutex_depth++;

  if (core->mutex_depth == 1)
  {
    g_assert (core->current_scope == NULL);
    core->current_scope = self;

    JS_UpdateStackTop (core->rt);

    _gum_quick_script_on_scope_entered (core);
  }

  g_queue_init (&self->tick_callbacks);
  g_queue_init (&self->scheduled_sources);
}

void
_gum_quick_scope_suspend (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  guint i;

  g_assert (core->current_scope != NULL);
  self->previous_scope = g_steal_pointer (&core->current_scope);

  self->previous_mutex_depth = core->mutex_depth;
  core->mutex_depth = 0;

  for (i = 0; i != self->previous_mutex_depth; i++)
    g_rec_mutex_unlock (core->mutex);
}

void
_gum_quick_scope_resume (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  guint i;

  for (i = 0; i != self->previous_mutex_depth; i++)
    g_rec_mutex_lock (core->mutex);

  g_assert (core->current_scope == NULL);
  core->current_scope = g_steal_pointer (&self->previous_scope);

  core->mutex_depth = self->previous_mutex_depth;
  self->previous_mutex_depth = 0;

  JS_UpdateStackTop (core->rt);
  _gum_quick_script_on_scope_entered (core);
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

  if (gum_qjs_script_is_exit_requested (core->script) ||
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
  JSValue * stored;

  if (self->unhandled_rejections == NULL)
    return;

  stored = g_hash_table_lookup (self->unhandled_rejections, key);

  if (is_handled)
  {
    if (stored != NULL)
    {
      g_hash_table_remove (self->unhandled_rejections, key);
      JS_FreeValue (ctx, *stored);
      g_slice_free (JSValue, stored);
    }
  }
  else
  {
    if (stored != NULL)
    {
      JS_FreeValue (ctx, *stored);
    }
    else
    {
      stored = g_slice_new (JSValue);
      g_hash_table_insert (self->unhandled_rejections, key, stored);
    }
    *stored = JS_DupValue (ctx, reason);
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

  g_clear_pointer (&self->pending_jobs_source, g_source_unref);

  _gum_quick_scope_enter (&scope, self);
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
        g_source_attach (source,
            gum_script_scheduler_get_js_context (core->scheduler));
      }

      g_source_unref (source);

      io_performed = TRUE;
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
      g_source_attach (src,
          gum_script_scheduler_get_js_context (core->scheduler));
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

  if (core->unhandled_rejections != NULL &&
      g_hash_table_size (core->unhandled_rejections) > 0)
  {
    GPtrArray * reasons = g_ptr_array_new ();
    GHashTableIter iter;
    gpointer value;
    guint i;

    g_hash_table_iter_init (&iter, core->unhandled_rejections);
    while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      g_ptr_array_add (reasons, value);
      g_hash_table_iter_steal (&iter);
    }

    for (i = 0; i != reasons->len; i++)
    {
      JSValue * stored = g_ptr_array_index (reasons, i);
      _gum_quick_core_on_unhandled_exception (core, *stored);
      JS_FreeValue (ctx, *stored);
      g_slice_free (JSValue, stored);
    }

    g_ptr_array_unref (reasons);
  }
}

void
_gum_quick_scope_leave (GumQuickScope * self)
{
  GumQuickCore * core = self->core;
  GumQuickFlushNotify flush_notify = NULL;
  gpointer flush_data = NULL;
  GDestroyNotify flush_data_destroy = NULL;

  if (core->mutex_depth == 1)
  {
    _gum_quick_scope_perform_pending_io (self);
    _gum_quick_script_on_scope_left (core);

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

  core->mutex_depth--;
  _gum_quick_core_unpin (core);

  if (core->flush_notify != NULL && core->usage_count == 0)
  {
    flush_notify = g_steal_pointer (&core->flush_notify);
    flush_data = g_steal_pointer (&core->flush_data);
    flush_data_destroy = g_steal_pointer (&core->flush_data_destroy);
  }

  g_rec_mutex_unlock (core->mutex);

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
  gchar * source_map;

  if (!_gum_quick_args_parse (args, "ss", &name, &source))
    return JS_EXCEPTION;

  func = JS_Eval (ctx, source, strlen (source), name,
      JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY |
      JS_EVAL_FLAG_BACKTRACE_BARRIER);
  if (JS_IsException (func))
  {
    return _gum_quick_script_rethrow_parse_error_with_decorations (core->script,
        ctx, name);
  }

  source_map = gum_source_map_try_extract_inline (source);
  if (source_map != NULL)
  {
    gchar * map_name;
    GumESAsset * asset;

    map_name = g_strconcat (name, ".map", NULL);
    asset =
        gum_es_asset_new (map_name, source_map, strlen (source_map), g_free);

    g_hash_table_insert (core->program->es_assets, map_name, asset);
  }

  return JS_EvalFunction (ctx, func);
}

GUMJS_DEFINE_FUNCTION (gumjs_script_load)
{
  GHashTable * es_assets = core->program->es_assets;
  const gchar * name, * source;
  JSValue perform_init, module;
  gchar * name_copy, * source_map;
  GumQuickModuleInitOperation * op;
  GSource * gsource;

  if (!_gum_quick_args_parse (args, "ssF", &name, &source, &perform_init))
    return JS_EXCEPTION;

  if (g_hash_table_contains (es_assets, name))
    return _gum_quick_throw (ctx, "module '%s' already exists", name);

  module = JS_Eval (ctx, source, strlen (source), name,
      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_STRICT | JS_EVAL_FLAG_COMPILE_ONLY |
      JS_EVAL_FLAG_BACKTRACE_BARRIER);
  if (JS_IsException (module))
  {
    return _gum_quick_script_rethrow_parse_error_with_decorations (core->script,
        ctx, name);
  }

  name_copy = g_strdup (name);
  g_hash_table_insert (es_assets, name_copy,
      gum_es_asset_new (name_copy, NULL, 0, NULL));

  source_map = gum_source_map_try_extract_inline (source);
  if (source_map != NULL)
  {
    gchar * map_name;
    GumESAsset * asset;

    map_name = g_strconcat (name, ".map", NULL);
    asset =
        gum_es_asset_new (map_name, source_map, strlen (source_map), g_free);

    g_hash_table_insert (es_assets, map_name, asset);
  }

  /*
   * QuickJS does not support having a synchronously evaluating module
   * dynamically define and evaluate a new module depending on itself.
   * This is only allowed if it is an asynchronously evaluating module.
   * We defer the evaluation to avoid this edge-case.
   */
  op = g_slice_new (GumQuickModuleInitOperation);
  op->module = module;
  op->perform_init = JS_DupValue (ctx, perform_init);
  op->core = core;

  gsource = g_idle_source_new ();
  g_source_set_callback (gsource, (GSourceFunc) gum_quick_core_init_module,
      op, NULL);
  g_source_attach (gsource,
      gum_script_scheduler_get_js_context (core->scheduler));
  g_source_unref (gsource);

  _gum_quick_core_pin (core);

  return JS_UNDEFINED;
}

static gboolean
gum_quick_core_init_module (GumQuickModuleInitOperation * op)
{
  GumQuickCore * self = op->core;
  JSContext * ctx = self->ctx;
  GumQuickScope scope;
  JSValue result;

  _gum_quick_scope_enter (&scope, self);

  result = JS_EvalFunction (ctx, op->module);
  if (JS_IsException (result))
  {
    JSValue exception = JS_GetException (ctx);
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability (ctx, resolving_funcs);

    if (!JS_IsException (promise))
    {
      JSValue v = JS_Call (ctx, resolving_funcs[1], JS_UNDEFINED, 1, &exception);
      JS_FreeValue (ctx, v);
      JS_FreeValue (ctx, resolving_funcs[0]);
      JS_FreeValue (ctx, resolving_funcs[1]);
      result = promise;
    }
    else
    {
      _gum_quick_core_on_unhandled_exception (self, exception);
      result = JS_UNDEFINED;
    }
    JS_FreeValue (ctx, exception);
  }
  _gum_quick_scope_call_void (&scope, op->perform_init, JS_UNDEFINED,
      1, &result);
  JS_FreeValue (ctx, result);

  JS_FreeValue (ctx, op->perform_init);
  g_slice_free (GumQuickModuleInitOperation, op);

  _gum_quick_core_unpin (self);

  _gum_quick_scope_leave (&scope);

  return G_SOURCE_REMOVE;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_register_source_map)
{
  const gchar * name, * json;
  gchar * map_name;
  GumESAsset * asset;

  if (!_gum_quick_args_parse (args, "ss", &name, &json))
    return JS_EXCEPTION;

  map_name = g_strconcat (name, ".map", NULL);
  asset = gum_es_asset_new (map_name, g_strdup (json), strlen (json), g_free);

  g_hash_table_insert (core->program->es_assets, map_name, asset);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_find_source_map)
{
  GumESProgram * program = core->program;
  JSValue map = JS_NULL;
  const gchar * name, * json;

  if (!_gum_quick_args_parse (args, "s", &name))
    return JS_EXCEPTION;

  json = NULL;

  if (program->es_assets != NULL)
  {
    gchar * map_name;
    GumESAsset * map_asset;

    map_name = g_strconcat (name, ".map", NULL);

    map_asset = g_hash_table_lookup (program->es_assets, map_name);
    if (map_asset != NULL)
    {
      json = map_asset->data;
    }

    g_free (map_name);
  }

  if (json == NULL)
  {
    if (g_strcmp0 (name, program->global_filename) == 0)
      json = program->global_source_map;
  }

  if (json != NULL)
    map = gumjs_source_map_new (json, core);

  return map;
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
  _gum_quick_core_pin (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_unpin)
{
  if (core->usage_count <= core->mutex_depth)
    return _gum_quick_throw_literal (ctx, "cannot unpin: script is not pinned");

  _gum_quick_core_unpin (core);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_script_bind_weak)
{
  guint id;
  JSValue target, callback;
  JSValue wrapper = JS_NULL;
  GumQuickWeakRef * ref;
  GumQuickWeakCallback entry;

  if (!_gum_quick_args_parse (args, "VF", &target, &callback))
    goto propagate_exception;

  wrapper = JS_Call (ctx, core->weak_map_get_method, core->weak_objects,
      1, &target);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  if (JS_IsUndefined (wrapper))
  {
    JSValue argv[2], val;

    wrapper = JS_NewObjectClass (ctx, core->weak_ref_class);

    ref = g_slice_new (GumQuickWeakRef);
    ref->target = target;
    ref->callbacks = g_array_new (FALSE, FALSE, sizeof (GumQuickWeakCallback));

    JS_SetOpaque (wrapper, ref);

    argv[0] = target;
    argv[1] = wrapper;
    val = JS_Call (ctx, core->weak_map_set_method, core->weak_objects,
        G_N_ELEMENTS (argv), argv);
    if (JS_IsException (val))
      goto propagate_exception;
    JS_FreeValue (ctx, val);
  }
  else
  {
    ref = JS_GetOpaque2 (ctx, wrapper, core->weak_ref_class);
  }

  id = core->next_weak_callback_id++;

  entry.id = id;
  entry.callback = JS_DupValue (ctx, callback);
  g_array_append_val (ref->callbacks, entry);

  g_hash_table_insert (core->weak_callbacks, GUINT_TO_POINTER (id), ref);

  JS_FreeValue (ctx, wrapper);

  return JS_NewInt32 (ctx, id);

propagate_exception:
  {
    JS_FreeValue (ctx, wrapper);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_script_unbind_weak)
{
  guint id;
  GumQuickWeakRef * ref;
  GArray * callbacks;

  if (!_gum_quick_args_parse (args, "u", &id))
    return JS_EXCEPTION;

  ref = g_hash_table_lookup (core->weak_callbacks, GUINT_TO_POINTER (id));
  if (ref == NULL)
    return JS_FALSE;

  callbacks = ref->callbacks;

  if (callbacks->len == 1)
  {
    JS_Call (ctx, core->weak_map_delete_method, core->weak_objects,
        1, &ref->target);
  }
  else
  {
    guint i;
    JSValue cb_val = JS_NULL;

    g_hash_table_remove (core->weak_callbacks, GUINT_TO_POINTER (id));

    for (i = 0; i != callbacks->len; i++)
    {
      GumQuickWeakCallback * entry =
          &g_array_index (callbacks, GumQuickWeakCallback, i);

      if (entry->id == id)
      {
        cb_val = entry->callback;
        g_array_remove_index (callbacks, i);
        break;
      }
    }

    _gum_quick_scope_call_void (core->current_scope, cb_val, JS_UNDEFINED,
        0, NULL);

    JS_FreeValue (ctx, cb_val);
  }

  return JS_TRUE;
}

GUMJS_DEFINE_FINALIZER (gumjs_weak_ref_finalize)
{
  GumQuickWeakRef * ref;
  GArray * callbacks;
  guint i;

  ref = JS_GetOpaque (val, core->weak_ref_class);

  ref->target = JS_UNDEFINED;

  callbacks = ref->callbacks;
  for (i = 0; i != callbacks->len; i++)
  {
    GumQuickWeakCallback * entry =
        &g_array_index (callbacks, GumQuickWeakCallback, i);
    g_hash_table_remove (core->weak_callbacks, GUINT_TO_POINTER (entry->id));
  }

  g_queue_push_tail (&core->pending_weak_refs, ref);

  if (core->pending_weak_source == NULL)
  {
    GSource * source = g_idle_source_new ();

    g_source_set_callback (source,
        (GSourceFunc) gum_quick_core_invoke_pending_weak_callbacks_in_idle,
        core, NULL);
    g_source_attach (source,
        gum_script_scheduler_get_js_context (core->scheduler));
    g_source_unref (source);

    _gum_quick_core_pin (core);

    core->pending_weak_source = source;
  }
}

static gboolean
gum_quick_core_invoke_pending_weak_callbacks_in_idle (GumQuickCore * self)
{
  GumQuickWeakRef * ref;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, self);

  self->pending_weak_source = NULL;

  while ((ref = g_queue_pop_head (&self->pending_weak_refs)) != NULL)
  {
    GArray * callbacks = ref->callbacks;
    guint i;

    for (i = 0; i != callbacks->len; i++)
    {
      GumQuickWeakCallback * entry =
          &g_array_index (callbacks, GumQuickWeakCallback, i);
      _gum_quick_scope_call_void (&scope, entry->callback, JS_UNDEFINED,
          0, NULL);
      JS_FreeValue (self->ctx, entry->callback);
    }
    g_array_free (callbacks, TRUE);

    g_slice_free (GumQuickWeakRef, ref);
  }

  _gum_quick_core_unpin (self);

  _gum_quick_scope_leave (&scope);

  return FALSE;
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timeout)
{
  GumQuickCore * self = core;

  return gum_quick_core_schedule_callback (self, args, FALSE);
}

GUMJS_DEFINE_FUNCTION (gumjs_set_interval)
{
  GumQuickCore * self = core;

  return gum_quick_core_schedule_callback (self, args, TRUE);
}

GUMJS_DEFINE_FUNCTION (gumjs_clear_timer)
{
  GumQuickCore * self = core;
  gint id;
  GumQuickScheduledCallback * callback;

  if (args->count == 0 || !JS_IsNumber (args->elements[0]))
    goto invalid_handle;

  if (!_gum_quick_args_parse (args, "i", &id))
    return JS_EXCEPTION;

  callback = gum_quick_core_try_steal_scheduled_callback (self, id);
  if (callback != NULL)
  {
    _gum_quick_core_pin (self);
    g_source_destroy (callback->source);
  }

  return JS_NewBool (ctx, callback != NULL);

invalid_handle:
  {
    return JS_NewBool (ctx, FALSE);
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_set_timer_keep_alive)
{
  gint id;
  gboolean keep_alive;
  GumQuickScheduledCallback * callback;

  if (args->count < 2 || !JS_IsNumber (args->elements[0]))
    return JS_NewBool (ctx, FALSE);
  if (!_gum_quick_args_parse (args, "it", &id, &keep_alive))
    return JS_EXCEPTION;

  callback = g_hash_table_lookup (core->scheduled_callbacks,
      GINT_TO_POINTER (id));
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
  GumQjsLogLevel level = GUM_QJS_LOG_INFO;

  if (!_gum_quick_args_parse (args, "ss", &level_str, &text))
    return JS_EXCEPTION;

  if (g_strcmp0 (level_str, "debug") == 0)
    level = GUM_QJS_LOG_DEBUG;
  else if (g_strcmp0 (level_str, "warning") == 0)
    level = GUM_QJS_LOG_WARNING;
  else if (g_strcmp0 (level_str, "error") == 0)
    level = GUM_QJS_LOG_ERROR;

  if (core->log_emitter != NULL)
    core->log_emitter (level, text, core->emitter_data);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_emit_error)
{
  GumQjsErrorInfo info = { 0, };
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
  GumQuickCore * self = core;
  JSValue callback;
  GumQuickExceptionSink * new_sink, * old_sink;

  if (!_gum_quick_args_parse (args, "F?", &callback))
    return JS_EXCEPTION;

  new_sink = !JS_IsNull (callback)
      ? gum_quick_exception_sink_new (callback, self)
      : NULL;

  old_sink = self->unhandled_exception_sink;
  self->unhandled_exception_sink = new_sink;

  if (old_sink != NULL)
    gum_quick_exception_sink_free (old_sink);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_int64_construct)
{
  JSValue wrapper;
  gint64 value;
  JSValue proto;
  GumQuickInt64 * i64;

  if (!_gum_quick_args_parse (args, "q~", &value))
    return JS_EXCEPTION;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->int64_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  i64 = g_slice_new (GumQuickInt64);
  i64->value = value;

  JS_SetOpaque (wrapper, i64);

  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_int64_finalize)
{
  GumQuickInt64 * i;

  i = JS_GetOpaque (val, core->int64_class);
  if (i == NULL)
    return;

  g_slice_free (GumQuickInt64, i);
}

#define GUM_DEFINE_INT64_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_int64_##name) \
    { \
      GumQuickInt64 * self; \
      gint64 lhs, rhs, result; \
      \
      if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      lhs = self->value; \
      \
      if (!_gum_quick_args_parse (args, "q~", &rhs)) \
        return JS_EXCEPTION; \
      \
      result = lhs op rhs; \
      \
      return _gum_quick_int64_new (ctx, result, core); \
    }

GUM_DEFINE_INT64_OP_IMPL (add, +)
GUM_DEFINE_INT64_OP_IMPL (sub, -)
GUM_DEFINE_INT64_OP_IMPL (and, &)
GUM_DEFINE_INT64_OP_IMPL (or,  |)
GUM_DEFINE_INT64_OP_IMPL (xor, ^)
GUM_DEFINE_INT64_OP_IMPL (shr, >>)
GUM_DEFINE_INT64_OP_IMPL (shl, <<)

#define GUM_DEFINE_INT64_UNARY_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_int64_##name) \
    { \
      GumQuickInt64 * self; \
      gint64 result; \
      \
      if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      \
      result = op self->value; \
      \
      return _gum_quick_int64_new (ctx, result, core); \
    }

GUM_DEFINE_INT64_UNARY_OP_IMPL (not, ~)

GUMJS_DEFINE_FUNCTION (gumjs_int64_compare)
{
  GumQuickInt64 * self;
  gint64 lhs, rhs;
  gint result;

  if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  lhs = self->value;

  if (!_gum_quick_args_parse (args, "q~", &rhs))
    return JS_EXCEPTION;

  result = (lhs == rhs) ? 0 : ((lhs < rhs) ? -1 : 1);

  return JS_NewInt32 (ctx, result);
}

GUMJS_DEFINE_FUNCTION (gumjs_int64_to_number)
{
  GumQuickInt64 * self;

  if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewInt64 (ctx, self->value);
}

GUMJS_DEFINE_FUNCTION (gumjs_int64_to_string)
{
  GumQuickInt64 * self;
  gint64 value;
  gint radix;
  gchar str[32];

  if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  value = self->value;

  radix = 10;
  if (!_gum_quick_args_parse (args, "|u", &radix))
    return JS_EXCEPTION;
  if (radix != 10 && radix != 16)
    return _gum_quick_throw_literal (ctx, "unsupported radix");

  if (radix == 10)
    g_sprintf (str, "%" G_GINT64_FORMAT, value);
  else if (value >= 0)
    g_sprintf (str, "%" G_GINT64_MODIFIER "x", value);
  else
    g_sprintf (str, "-%" G_GINT64_MODIFIER "x", (guint64) 0 - (guint64) value);

  return JS_NewString (ctx, str);
}

GUMJS_DEFINE_FUNCTION (gumjs_int64_to_json)
{
  GumQuickInt64 * self;
  gchar str[32];

  if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  g_sprintf (str, "%" G_GINT64_FORMAT, self->value);

  return JS_NewString (ctx, str);
}

GUMJS_DEFINE_FUNCTION (gumjs_int64_value_of)
{
  GumQuickInt64 * self;

  if (!_gum_quick_int64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewInt64 (ctx, self->value);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_uint64_construct)
{
  JSValue wrapper;
  guint64 value;
  JSValue proto;
  GumQuickUInt64 * u64;

  if (!_gum_quick_args_parse (args, "Q~", &value))
    return JS_EXCEPTION;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->uint64_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  u64 = g_slice_new (GumQuickUInt64);
  u64->value = value;

  JS_SetOpaque (wrapper, u64);

  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_uint64_finalize)
{
  GumQuickUInt64 * u;

  u = JS_GetOpaque (val, core->uint64_class);
  if (u == NULL)
    return;

  g_slice_free (GumQuickUInt64, u);
}

#define GUM_DEFINE_UINT64_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_uint64_##name) \
    { \
      GumQuickUInt64 * self; \
      guint64 lhs, rhs, result; \
      \
      if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      lhs = self->value; \
      \
      if (!_gum_quick_args_parse (args, "Q~", &rhs)) \
        return JS_EXCEPTION; \
      \
      result = lhs op rhs; \
      \
      return _gum_quick_uint64_new (ctx, result, core); \
    }

GUM_DEFINE_UINT64_OP_IMPL (add, +)
GUM_DEFINE_UINT64_OP_IMPL (sub, -)
GUM_DEFINE_UINT64_OP_IMPL (and, &)
GUM_DEFINE_UINT64_OP_IMPL (or,  |)
GUM_DEFINE_UINT64_OP_IMPL (xor, ^)
GUM_DEFINE_UINT64_OP_IMPL (shr, >>)
GUM_DEFINE_UINT64_OP_IMPL (shl, <<)

#define GUM_DEFINE_UINT64_UNARY_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_uint64_##name) \
    { \
      GumQuickUInt64 * self; \
      guint64 result; \
      \
      if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      \
      result = op self->value; \
      \
      return _gum_quick_uint64_new (ctx, result, core); \
    }

GUM_DEFINE_UINT64_UNARY_OP_IMPL (not, ~)

GUMJS_DEFINE_FUNCTION (gumjs_uint64_compare)
{
  GumQuickUInt64 * self;
  guint64 lhs, rhs;
  gint result;

  if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  lhs = self->value;

  if (!_gum_quick_args_parse (args, "Q~", &rhs))
    return JS_EXCEPTION;

  result = (lhs == rhs) ? 0 : ((lhs < rhs) ? -1 : 1);

  return JS_NewInt32 (ctx, result);
}

GUMJS_DEFINE_FUNCTION (gumjs_uint64_to_number)
{
  GumQuickUInt64 * self;

  if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewFloat64 (ctx, (double) self->value);
}

GUMJS_DEFINE_FUNCTION (gumjs_uint64_to_string)
{
  GumQuickUInt64 * self;
  guint64 value;
  gint radix;
  gchar str[32];

  if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  value = self->value;

  radix = 10;
  if (!_gum_quick_args_parse (args, "|u", &radix))
    return JS_EXCEPTION;
  if (radix != 10 && radix != 16)
    return _gum_quick_throw_literal (ctx, "unsupported radix");

  if (radix == 10)
    g_sprintf (str, "%" G_GUINT64_FORMAT, value);
  else
    g_sprintf (str, "%" G_GINT64_MODIFIER "x", value);

  return JS_NewString (ctx, str);
}

GUMJS_DEFINE_FUNCTION (gumjs_uint64_to_json)
{
  GumQuickUInt64 * self;
  gchar str[32];

  if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  g_sprintf (str, "%" G_GUINT64_FORMAT, self->value);

  return JS_NewString (ctx, str);
}

GUMJS_DEFINE_FUNCTION (gumjs_uint64_value_of)
{
  GumQuickUInt64 * self;

  if (!_gum_quick_uint64_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewFloat64 (ctx, (double) self->value);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_native_pointer_construct)
{
  JSValue wrapper;
  gpointer ptr;
  JSValue proto;
  GumQuickNativePointer * np;

  if (!_gum_quick_args_parse (args, "p~", &ptr))
    return JS_EXCEPTION;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->native_pointer_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  np = g_slice_new0 (GumQuickNativePointer);
  np->value = ptr;

  JS_SetOpaque (wrapper, np);

  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_native_pointer_finalize)
{
  GumQuickNativePointer * p;

  p = JS_GetOpaque (val, core->native_pointer_class);
  if (p == NULL)
    return;

  g_slice_free (GumQuickNativePointer, p);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_is_null)
{
  GumQuickNativePointer * self;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewBool (ctx, self->value == NULL);
}

#define GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_##name) \
    { \
      GumQuickNativePointer * self; \
      gpointer lhs_ptr, rhs_ptr; \
      gsize lhs_bits, rhs_bits; \
      gpointer result; \
      \
      if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      lhs_ptr = self->value; \
      \
      if (!_gum_quick_args_parse (args, "p~", &rhs_ptr)) \
        return JS_EXCEPTION; \
      \
      lhs_bits = GPOINTER_TO_SIZE (lhs_ptr); \
      rhs_bits = GPOINTER_TO_SIZE (rhs_ptr); \
      \
      result = GSIZE_TO_POINTER (lhs_bits op rhs_bits); \
      \
      return _gum_quick_native_pointer_new (ctx, result, core); \
    }

GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (add, +)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (sub, -)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (and, &)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (or,  |)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (xor, ^)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (shr, >>)
GUM_DEFINE_NATIVE_POINTER_BINARY_OP_IMPL (shl, <<)

#define GUM_DEFINE_NATIVE_POINTER_UNARY_OP_IMPL(name, op) \
    GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_##name) \
    { \
      GumQuickNativePointer * self; \
      gpointer result; \
      \
      if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self)) \
        return JS_EXCEPTION; \
      \
      result = GSIZE_TO_POINTER (op GPOINTER_TO_SIZE (self->value)); \
      \
      return _gum_quick_native_pointer_new (ctx, result, core); \
    }

GUM_DEFINE_NATIVE_POINTER_UNARY_OP_IMPL (not, ~)

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_compare)
{
  GumQuickNativePointer * self;
  gpointer lhs_ptr, rhs_ptr;
  gsize lhs_bits, rhs_bits;
  gint result;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;
  lhs_ptr = self->value;

  if (!_gum_quick_args_parse (args, "p~", &rhs_ptr))
    return JS_EXCEPTION;

  lhs_bits = GPOINTER_TO_SIZE (lhs_ptr);
  rhs_bits = GPOINTER_TO_SIZE (rhs_ptr);

  result = (lhs_bits == rhs_bits) ? 0 : ((lhs_bits < rhs_bits) ? -1 : 1);

  return JS_NewInt32 (ctx, result);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_to_int32)
{
  GumQuickNativePointer * self;
  gint32 result;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  result = (gint32) GPOINTER_TO_SIZE (self->value);

  return JS_NewInt32 (ctx, result);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_to_uint32)
{
  GumQuickNativePointer * self;
  guint32 result;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  result = (guint32) GPOINTER_TO_SIZE (self->value);

  return JS_NewUint32 (ctx, result);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_to_string)
{
  GumQuickNativePointer * self;
  gint radix = 0;
  gboolean radix_specified;
  gsize ptr_bits;
  gchar str[32];

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "|u", &radix))
    return JS_EXCEPTION;

  radix_specified = radix != 0;
  if (!radix_specified)
    radix = 16;
  else if (radix != 10 && radix != 16)
    return _gum_quick_throw_literal (ctx, "unsupported radix");

  ptr_bits = GPOINTER_TO_SIZE (self->value);

  if (radix == 10)
  {
    g_sprintf (str, "%" G_GSIZE_MODIFIER "u", ptr_bits);
  }
  else
  {
    if (radix_specified)
      g_sprintf (str, "%" G_GSIZE_MODIFIER "x", ptr_bits);
    else
      g_sprintf (str, "0x%" G_GSIZE_MODIFIER "x", ptr_bits);
  }

  return JS_NewString (ctx, str);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_pointer_to_json)
{
  GumQuickNativePointer * self;
  gchar str[32];

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  g_sprintf (str, "0x%" G_GSIZE_MODIFIER "x", GPOINTER_TO_SIZE (self->value));

  return JS_NewString (ctx, str);
}

static JSValue
gumjs_native_pointer_handle_read (JSContext * ctx,
                                  JSValueConst this_val,
                                  GumMemoryValueType type,
                                  GumQuickArgs * args,
                                  GumQuickCore * core)
{
  JSValue result = JS_NULL;
  GumQuickNativePointer * self;
  gpointer address;
  gssize length = -1;
  gssize offset = 0;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  switch (type)
  {
    case GUM_MEMORY_VALUE_BYTE_ARRAY:
      if (!_gum_quick_args_parse (args, "Z|z", &length, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_C_STRING:
    case GUM_MEMORY_VALUE_UTF8_STRING:
    case GUM_MEMORY_VALUE_UTF16_STRING:
      if (!_gum_quick_args_parse (args, "|zz", &length, &offset))
        return JS_EXCEPTION;
      break;
    default:
      if (!_gum_quick_args_parse (args, "|z", &offset))
        return JS_EXCEPTION;
      break;
  }

  address = (guint8 *) self->value + offset;

  switch (type)
  {
    case GUM_MEMORY_VALUE_POINTER:
    {
      gpointer v;
      memcpy (&v, address, sizeof (v));
      result = _gum_quick_native_pointer_new (ctx, v, core);
      break;
    }
    case GUM_MEMORY_VALUE_S8:
    {
      gint8 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewInt32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_U8:
    {
      guint8 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewUint32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_S16:
    {
      gint16 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewInt32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_U16:
    {
      guint16 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewUint32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_S32:
    {
      gint32 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewInt32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_U32:
    {
      guint32 v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewUint32 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_S64:
    {
      gint64 v;
      memcpy (&v, address, sizeof (v));
      result = _gum_quick_int64_new (ctx, v, core);
      break;
    }
    case GUM_MEMORY_VALUE_U64:
    {
      guint64 v;
      memcpy (&v, address, sizeof (v));
      result = _gum_quick_uint64_new (ctx, v, core);
      break;
    }
    case GUM_MEMORY_VALUE_LONG:
    {
      glong v;
      memcpy (&v, address, sizeof (v));
      result = _gum_quick_int64_new (ctx, v, core);
      break;
    }
    case GUM_MEMORY_VALUE_ULONG:
    {
      gulong v;
      memcpy (&v, address, sizeof (v));
      result = _gum_quick_uint64_new (ctx, v, core);
      break;
    }
    case GUM_MEMORY_VALUE_FLOAT:
    {
      gfloat v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewFloat64 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_DOUBLE:
    {
      gdouble v;
      memcpy (&v, address, sizeof (v));
      result = JS_NewFloat64 (ctx, v);
      break;
    }
    case GUM_MEMORY_VALUE_BYTE_ARRAY:
    {
      const guint8 * data = address;
      gpointer buffer_data;

      if (data == NULL)
      {
        result = JS_NULL;
        break;
      }

      if (length == 0)
      {
        result = JS_NewArrayBufferCopy (ctx, NULL, 0);
        break;
      }

      buffer_data = g_try_malloc ((gsize) length);
      if (buffer_data == NULL)
      {
        result = _gum_quick_throw_literal (ctx, "out of memory");
        break;
      }

      memcpy (buffer_data, data, (gsize) length);
      result = JS_NewArrayBuffer (ctx, buffer_data, (gsize) length,
          _gum_quick_array_buffer_free, buffer_data, FALSE);
      if (JS_IsException (result))
        g_free (buffer_data);

      break;
    }
    case GUM_MEMORY_VALUE_C_STRING:
    {
      const gchar * data = address;
      gchar * str;

      if (data == NULL)
      {
        result = JS_NULL;
        break;
      }

      str = g_utf8_make_valid (data, length);
      result = JS_NewString (ctx, str);
      g_free (str);

      break;
    }
    case GUM_MEMORY_VALUE_UTF8_STRING:
    {
      const gchar * data = address;
      const gchar * end;

      if (data == NULL)
      {
        result = JS_NULL;
        break;
      }

      if (g_utf8_validate (data, length, &end))
      {
        result = JS_NewStringLen (ctx, data, end - data);
      }
      else
      {
        result = _gum_quick_throw (ctx,
            "can't decode byte 0x%02x in position %u",
            (guint8) *end, (guint) (end - data));
      }

      break;
    }
    case GUM_MEMORY_VALUE_UTF16_STRING:
    {
      const gunichar2 * str_utf16 = address;
      gchar * str_utf8;
      glong size = 0;

      if (str_utf16 == NULL)
      {
        result = JS_NULL;
        break;
      }

      str_utf8 = g_utf16_to_utf8 (str_utf16, length, NULL, &size, NULL);

      if (str_utf8 != NULL)
        result = JS_NewStringLen (ctx, str_utf8, (size_t) size);
      else
        result = _gum_quick_throw_literal (ctx, "invalid string");

      g_free (str_utf8);

      break;
    }
    default:
      g_assert_not_reached ();
  }

  return result;
}

static JSValue
gumjs_native_pointer_handle_write (JSContext * ctx,
                                   JSValueConst this_val,
                                   GumMemoryValueType type,
                                   GumQuickArgs * args,
                                   GumQuickCore * core)
{
  JSValue result = JS_UNDEFINED;
  GumQuickNativePointer * self;
  gpointer address = NULL;
  gpointer pointer = NULL;
  gssize s = 0;
  gsize u = 0;
  gint64 s64 = 0;
  guint64 u64 = 0;
  gdouble number = 0;
  GBytes * bytes = NULL;
  const gchar * str = NULL;
  glong utf16_units = 0;
  gunichar2 * str_utf16 = NULL;
  gssize offset = 0;

  if (!_gum_quick_native_pointer_unwrap (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  switch (type)
  {
    case GUM_MEMORY_VALUE_POINTER:
      if (!_gum_quick_args_parse (args, "p|z", &pointer, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_S8:
    case GUM_MEMORY_VALUE_S16:
    case GUM_MEMORY_VALUE_S32:
      if (!_gum_quick_args_parse (args, "z|z", &s, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_U8:
    case GUM_MEMORY_VALUE_U16:
    case GUM_MEMORY_VALUE_U32:
      if (!_gum_quick_args_parse (args, "Z|z", &u, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_S64:
    case GUM_MEMORY_VALUE_LONG:
      if (!_gum_quick_args_parse (args, "q|z", &s64, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_U64:
    case GUM_MEMORY_VALUE_ULONG:
      if (!_gum_quick_args_parse (args, "Q|z", &u64, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_FLOAT:
    case GUM_MEMORY_VALUE_DOUBLE:
      if (!_gum_quick_args_parse (args, "n|z", &number, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_BYTE_ARRAY:
      if (!_gum_quick_args_parse (args, "B|z", &bytes, &offset))
        return JS_EXCEPTION;
      break;
    case GUM_MEMORY_VALUE_UTF8_STRING:
    case GUM_MEMORY_VALUE_UTF16_STRING:
      if (!_gum_quick_args_parse (args, "s|z", &str, &offset))
        return JS_EXCEPTION;

      if (type == GUM_MEMORY_VALUE_UTF16_STRING)
      {
        GError * error = NULL;

        str_utf16 = g_utf8_to_utf16 (str, -1, NULL, &utf16_units, &error);
        if (str_utf16 == NULL)
          return _gum_quick_throw_error (ctx, &error);
      }
      break;
    default:
      g_assert_not_reached ();
  }

  address = (guint8 *) self->value + offset;

  switch (type)
  {
    case GUM_MEMORY_VALUE_POINTER:
      memcpy (address, &pointer, sizeof (pointer));
      break;
    case GUM_MEMORY_VALUE_S8:
    {
      gint8 v = (gint8) s;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_U8:
    {
      guint8 v = (guint8) u;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_S16:
    {
      gint16 v = (gint16) s;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_U16:
    {
      guint16 v = (guint16) u;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_S32:
    {
      gint32 v = (gint32) s;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_U32:
    {
      guint32 v = (guint32) u;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_S64:
      memcpy (address, &s64, sizeof (s64));
      break;
    case GUM_MEMORY_VALUE_U64:
      memcpy (address, &u64, sizeof (u64));
      break;
    case GUM_MEMORY_VALUE_LONG:
    {
      glong v = (glong) s64;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_ULONG:
    {
      gulong v = (gulong) u64;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_FLOAT:
    {
      gfloat v = (gfloat) number;
      memcpy (address, &v, sizeof (v));
      break;
    }
    case GUM_MEMORY_VALUE_DOUBLE:
      memcpy (address, &number, sizeof (number));
      break;
    case GUM_MEMORY_VALUE_BYTE_ARRAY:
    {
      gconstpointer data;
      gsize size;

      data = g_bytes_get_data (bytes, &size);
      if (size > 0)
        memcpy (address, data, size);
      break;
    }
    case GUM_MEMORY_VALUE_UTF8_STRING:
      memcpy (address, str, strlen (str) + 1);
      break;
    case GUM_MEMORY_VALUE_UTF16_STRING:
      memcpy (address, str_utf16, ((gsize) utf16_units + 1) * sizeof (gunichar2));
      break;
    default:
      g_assert_not_reached ();
  }

  if (JS_IsUndefined (result))
    result = JS_DupValue (ctx, this_val);

  g_free (str_utf16);

  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_array_buffer_wrap)
{
  gpointer address;
  gsize size;

  if (!_gum_quick_args_parse (args, "pZ", &address, &size))
    return JS_EXCEPTION;

  return JS_NewArrayBuffer (ctx, address, size, NULL, NULL, FALSE);
}

GUMJS_DEFINE_FUNCTION (gumjs_array_buffer_unwrap)
{
  uint8_t * address;
  size_t size;

  address = JS_GetArrayBuffer (ctx, &size, this_val);
  if (address == NULL && JS_HasException (ctx))
    return JS_EXCEPTION;

  return _gum_quick_native_pointer_new (ctx, address, core);
}

GUMJS_DEFINE_FINALIZER (gumjs_native_resource_finalize)
{
  GumQuickNativeResource * r;

  r = JS_GetOpaque (val, core->native_resource_class);
  if (r == NULL)
    return;

  _gum_quick_native_resource_unref (r);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_native_function_construct)
{
  JSValue wrapper = JS_NULL;
  GumQuickFFIFunctionParams p = GUM_QUICK_FFI_FUNCTION_PARAMS_EMPTY;
  JSValue proto;
  GumQuickFFIFunction * func;

  if (!gum_quick_ffi_function_params_init (&p, GUM_QUICK_RETURN_PLAIN, args))
    goto propagate_exception;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->native_function_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  func = gumjs_ffi_function_new (ctx, &p, core);
  if (func == NULL)
    goto propagate_exception;

  JS_SetOpaque (wrapper, func);

  gum_quick_ffi_function_params_destroy (&p);

  return wrapper;

propagate_exception:
  {
    JS_FreeValue (ctx, wrapper);
    gum_quick_ffi_function_params_destroy (&p);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FINALIZER (gumjs_native_function_finalize)
{
  GumQuickFFIFunction * f;

  f = JS_GetOpaque (val, core->native_function_class);
  if (f == NULL)
    return;

  gum_quick_ffi_function_finalize (f);
}

GUMJS_DEFINE_CALL_HANDLER (gumjs_native_function_invoke)
{
  return gumjs_ffi_function_invoke (ctx, func_obj, core->native_function_class,
      args, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_function_call)
{
  return gumjs_ffi_function_call (ctx, this_val, core->native_function_class,
      args, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_native_function_apply)
{
  return gumjs_ffi_function_apply (ctx, this_val, core->native_function_class,
      args, core);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_system_function_construct)
{
  JSValue wrapper = JS_NULL;
  GumQuickFFIFunctionParams p = GUM_QUICK_FFI_FUNCTION_PARAMS_EMPTY;
  JSValue proto;
  GumQuickFFIFunction * func;

  if (!gum_quick_ffi_function_params_init (&p, GUM_QUICK_RETURN_DETAILED, args))
    goto propagate_exception;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->system_function_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  func = gumjs_ffi_function_new (ctx, &p, core);
  if (func == NULL)
    goto propagate_exception;

  JS_SetOpaque (wrapper, func);

  gum_quick_ffi_function_params_destroy (&p);

  return wrapper;

propagate_exception:
  {
    JS_FreeValue (ctx, wrapper);
    gum_quick_ffi_function_params_destroy (&p);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FINALIZER (gumjs_system_function_finalize)
{
  GumQuickFFIFunction * f;

  f = JS_GetOpaque (val, core->system_function_class);
  if (f == NULL)
    return;

  gum_quick_ffi_function_finalize (f);
}

GUMJS_DEFINE_CALL_HANDLER (gumjs_system_function_invoke)
{
  return gumjs_ffi_function_invoke (ctx, func_obj, core->system_function_class,
      args, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_system_function_call)
{
  return gumjs_ffi_function_call (ctx, this_val, core->system_function_class,
      args, core);
}

GUMJS_DEFINE_FUNCTION (gumjs_system_function_apply)
{
  return gumjs_ffi_function_apply (ctx, this_val, core->system_function_class,
      args, core);
}

static GumQuickFFIFunction *
gumjs_ffi_function_new (JSContext * ctx,
                        const GumQuickFFIFunctionParams * params,
                        GumQuickCore * core)
{
  GumQuickFFIFunction * func;
  GumQuickNativePointer * ptr;
  ffi_type * rtype;
  JSValue val = JS_UNDEFINED;
  guint nargs_fixed, nargs_total, length, i;
  gboolean is_variadic;
  ffi_abi abi;

  func = g_slice_new0 (GumQuickFFIFunction);
  ptr = &func->native_pointer;
  ptr->value = GUM_FUNCPTR_TO_POINTER (params->implementation);
  func->implementation = params->implementation;
  func->scheduling = params->scheduling;
  func->return_shape = params->return_shape;

  if (!gum_quick_ffi_type_get (ctx, params->return_type, core, &rtype,
      &func->data))
    goto invalid_return_type;

  if (!_gum_quick_array_get_length (ctx, params->argument_types, core, &length))
    goto invalid_argument_array;

  nargs_fixed = nargs_total = length;
  is_variadic = FALSE;

  func->atypes = g_new (ffi_type *, nargs_total);

  for (i = 0; i != nargs_total; i++)
  {
    gboolean is_marker;

    val = JS_GetPropertyUint32 (ctx, params->argument_types, i);
    if (JS_IsException (val))
      goto invalid_argument_array;

    if (JS_IsString (val))
    {
      const char * str = JS_ToCString (ctx, val);
      is_marker = strcmp (str, "...") == 0;
      JS_FreeCString (ctx, str);
    }
    else
    {
      is_marker = FALSE;
    }

    if (is_marker)
    {
      if (i == 0 || is_variadic)
        goto unexpected_marker;

      nargs_fixed = i;
      is_variadic = TRUE;
    }
    else
    {
      ffi_type ** atype;

      atype = &func->atypes[is_variadic ? i - 1 : i];

      if (!gum_quick_ffi_type_get (ctx, val, core, atype, &func->data))
        goto invalid_argument_type;

      if (is_variadic)
        *atype = gum_ffi_maybe_promote_variadic (*atype);
    }

    JS_FreeValue (ctx, val);
    val = JS_UNDEFINED;
  }

  if (is_variadic)
    nargs_total--;

  if (params->abi_name != NULL)
  {
    if (!gum_quick_ffi_abi_get (ctx, params->abi_name, &abi))
      goto invalid_abi;
  }
  else
  {
    abi = GUM_DEFAULT_FFI_ABI;
  }

  if (is_variadic)
  {
    if (ffi_prep_cif_var (&func->cif, abi, (guint) nargs_fixed,
        (guint) nargs_total, rtype, func->atypes) != FFI_OK)
      goto compilation_failed;
  }
  else
  {
    if (ffi_prep_cif (&func->cif, abi, (guint) nargs_total, rtype,
        func->atypes) != FFI_OK)
      goto compilation_failed;
  }

  func->is_variadic = nargs_fixed < nargs_total;
  func->nargs_fixed = nargs_fixed;
  func->abi = abi;

  for (i = 0; i != nargs_total; i++)
  {
    ffi_type * t = func->atypes[i];
    gsize align = MAX (t->alignment, G_ALIGNOF (GumFFIArg));

    func->arglist_size = GUM_ALIGN_SIZE (func->arglist_size, align);
    func->arglist_size += MAX (t->size, sizeof (GumFFIArg));
  }

  return func;

invalid_return_type:
invalid_argument_array:
invalid_argument_type:
invalid_abi:
  {
    JS_FreeValue (ctx, val);
    gum_quick_ffi_function_finalize (func);

    return NULL;
  }
unexpected_marker:
  {
    JS_FreeValue (ctx, val);
    gum_quick_ffi_function_finalize (func);

    _gum_quick_throw_literal (ctx, "only one variadic marker may be specified, "
        "and can not be the first argument");
    return NULL;
  }
compilation_failed:
  {
    gum_quick_ffi_function_finalize (func);

    _gum_quick_throw_literal (ctx, "failed to compile function call interface");
    return NULL;
  }
}

static void
gum_quick_ffi_function_finalize (GumQuickFFIFunction * func)
{
  while (func->data != NULL)
  {
    GSList * head = func->data;
    g_free (head->data);
    func->data = g_slist_delete_link (func->data, head);
  }
  g_free (func->atypes);

  g_slice_free (GumQuickFFIFunction, func);
}

static JSValue
gum_quick_ffi_function_invoke (GumQuickFFIFunction * self,
                               JSContext * ctx,
                               GCallback implementation,
                               guint argc,
                               JSValueConst * argv,
                               GumQuickCore * core)
{
  JSValue result;
  ffi_cif * cif;
  guint nargs, nargs_fixed;
  gboolean is_variadic;
  ffi_type * rtype;
  ffi_type ** atypes;
  gsize rsize, ralign;
  gpointer rvalue;
  void ** avalue;
  guint8 * avalues;
  guint8 * heap_avalues = NULL;
  ffi_cif tmp_cif;
  GumQuickSchedulingBehavior scheduling;
  GumQuickReturnValueShape return_shape;
  gint system_error;

  cif = &self->cif;
  nargs = cif->nargs;
  nargs_fixed = self->nargs_fixed;
  is_variadic = self->is_variadic;

  if ((is_variadic && argc < nargs_fixed) || (!is_variadic && argc != nargs))
    return _gum_quick_throw_literal (ctx, "bad argument count");

  rtype = cif->rtype;
  atypes = cif->arg_types;
  rsize = MAX (rtype->size, sizeof (gsize));
  ralign = MAX (rtype->alignment, sizeof (gsize));
  rvalue = g_alloca (rsize + ralign - 1);
  rvalue = GUM_ALIGN_POINTER (gpointer, rvalue, ralign);

  if (argc > 0)
  {
    gsize arglist_size, arglist_alignment, offset, i;

    avalue = g_newa (void *, argc);

    arglist_size = self->arglist_size;
    if (is_variadic && argc != nargs)
    {
      if (argc > nargs)
      {
        gsize type_idx;

        atypes = g_newa (ffi_type *, argc);
        memcpy (atypes, cif->arg_types, nargs * sizeof (void *));
        for (i = nargs, type_idx = nargs_fixed; i != argc; i++)
        {
          ffi_type * t = cif->arg_types[type_idx];
          gsize align = MAX (t->alignment, G_ALIGNOF (GumFFIArg));

          atypes[i] = t;
          arglist_size = GUM_ALIGN_SIZE (arglist_size, align);
          arglist_size += MAX (t->size, sizeof (GumFFIArg));

          if (++type_idx >= nargs)
            type_idx = nargs_fixed;
        }
      }

      cif = &tmp_cif;
      if (ffi_prep_cif_var (cif, self->abi, (guint) nargs_fixed,
          (guint) argc, rtype, atypes) != FFI_OK)
      {
        return _gum_quick_throw_literal (ctx,
            "failed to compile function call interface");
      }
    }

    arglist_alignment = G_ALIGNOF (GumFFIArg);
    for (i = 0; i != argc; i++)
      arglist_alignment = MAX (arglist_alignment, atypes[i]->alignment);

    if (arglist_size + arglist_alignment <= 65536)
    {
      avalues = g_alloca (arglist_size + arglist_alignment - 1);
    }
    else
    {
      heap_avalues = g_try_malloc (arglist_size + arglist_alignment - 1);
      if (heap_avalues == NULL)
        return _gum_quick_throw_literal (ctx, "out of memory");
      avalues = heap_avalues;
    }
    avalues = GUM_ALIGN_POINTER (guint8 *, avalues, arglist_alignment);

    /* Prefill with zero to clear high bits of values smaller than a pointer. */
    memset (avalues, 0, arglist_size);

    offset = 0;
    for (i = 0; i != argc; i++)
    {
      ffi_type * t;
      gsize align;
      GumFFIArg * v;

      t = atypes[i];
      align = MAX (t->alignment, G_ALIGNOF (GumFFIArg));
      offset = GUM_ALIGN_SIZE (offset, align);
      v = (GumFFIArg *) (avalues + offset);

      if (!gum_quick_value_to_ffi (ctx, argv[i], t, core, v))
      {
        g_free (heap_avalues);
        return JS_EXCEPTION;
      }
      avalue[i] = v;

      offset += MAX (t->size, sizeof (GumFFIArg));
    }
  }
  else
  {
    avalue = NULL;
  }

  scheduling = self->scheduling;
  return_shape = self->return_shape;
  system_error = -1;

  {
    GumQuickScope scope = GUM_QUICK_SCOPE_INIT (core);

    if (scheduling == GUM_QUICK_SCHEDULING_COOPERATIVE)
      _gum_quick_scope_suspend (&scope);

    ffi_call (cif, implementation, rvalue, avalue);

    if (return_shape == GUM_QUICK_RETURN_DETAILED)
      system_error = gum_thread_get_system_error ();

    if (scheduling == GUM_QUICK_SCHEDULING_COOPERATIVE)
      _gum_quick_scope_resume (&scope);
  }

  g_free (heap_avalues);

  result = gum_quick_value_from_ffi (ctx, gum_ffi_ret_value (rtype, rvalue),
      rtype, core);

  if (return_shape == GUM_QUICK_RETURN_DETAILED)
  {
    JSValue d = JS_NewObject (ctx);
    JS_DefinePropertyValue (ctx, d,
        GUM_QUICK_CORE_ATOM (core, value),
        result,
        JS_PROP_C_W_E);
    JS_DefinePropertyValue (ctx, d,
        GUM_QUICK_CORE_ATOM (core, system_error),
        JS_NewInt32 (ctx, system_error),
        JS_PROP_C_W_E);
    return d;
  }
  else
  {
    return result;
  }
}

static JSValue
gumjs_ffi_function_invoke (JSContext * ctx,
                           JSValueConst func_obj,
                           JSClassID klass,
                           GumQuickArgs * args,
                           GumQuickCore * core)
{
  GumQuickFFIFunction * self;

  if (!_gum_quick_unwrap (ctx, func_obj, klass, core, (gpointer *) &self))
    return JS_EXCEPTION;

  return gum_quick_ffi_function_invoke (self, ctx, self->implementation,
      args->count, args->elements, core);
}

static JSValue
gumjs_ffi_function_call (JSContext * ctx,
                         JSValueConst func_obj,
                         JSClassID klass,
                         GumQuickArgs * args,
                         GumQuickCore * core)
{
  const int argc = args->count;
  JSValueConst * argv = args->elements;
  JSValue receiver;
  GumQuickFFIFunction * func;
  GCallback impl;

  if (argc == 0 || JS_IsNull (argv[0]) || JS_IsUndefined (argv[0]))
  {
    receiver = JS_NULL;
  }
  else if (JS_IsObject (argv[0]))
  {
    receiver = argv[0];
  }
  else
  {
    return _gum_quick_throw_literal (ctx, "invalid receiver");
  }

  if (!gumjs_ffi_function_get (ctx, func_obj, receiver, klass, core, &func,
      &impl))
  {
    return JS_EXCEPTION;
  }

  return gum_quick_ffi_function_invoke (func, ctx, impl, MAX (argc - 1, 0),
      argv + 1, core);
}

static JSValue
gumjs_ffi_function_apply (JSContext * ctx,
                          JSValueConst func_obj,
                          JSClassID klass,
                          GumQuickArgs * args,
                          GumQuickCore * core)
{
  const int argc = args->count;
  JSValueConst * argv = args->elements;
  JSValue receiver;
  GumQuickFFIFunction * func;
  GCallback impl;
  guint n, i;
  JSValue * values;

  if (argc == 0 || JS_IsNull (argv[0]) || JS_IsUndefined (argv[0]))
  {
    receiver = JS_NULL;
  }
  else if (JS_IsObject (argv[0]))
  {
    receiver = argv[0];
  }
  else
  {
    return _gum_quick_throw_literal (ctx, "invalid receiver");
  }

  if (!gumjs_ffi_function_get (ctx, func_obj, receiver, klass, core, &func,
      &impl))
  {
    return JS_EXCEPTION;
  }

  if (argc < 2 || JS_IsNull (argv[1]) || JS_IsUndefined (argv[1]))
  {
    return gum_quick_ffi_function_invoke (func, ctx, impl, 0, NULL, core);
  }
  else
  {
    JSValueConst elements = argv[1];
    JSValue result;

    if (!_gum_quick_array_get_length (ctx, elements, core, &n))
      return JS_EXCEPTION;

    if (n > 4096)
      return _gum_quick_throw_literal (ctx, "too many arguments");

    values = g_newa (JSValue, n);

    for (i = 0; i != n; i++)
    {
      values[i] = JS_GetPropertyUint32 (ctx, elements, i);
      if (JS_IsException (values[i]))
        goto invalid_argument_value;
    }

    result = gum_quick_ffi_function_invoke (func, ctx, impl, n, values, core);

    for (i = 0; i != n; i++)
      JS_FreeValue (ctx, values[i]);

    return result;
  }

invalid_argument_value:
  {
    n = i;
    for (i = 0; i != n; i++)
      JS_FreeValue (ctx, values[i]);

    return JS_EXCEPTION;
  }
}

static gboolean
gumjs_ffi_function_get (JSContext * ctx,
                        JSValueConst func_obj,
                        JSValueConst receiver,
                        JSClassID klass,
                        GumQuickCore * core,
                        GumQuickFFIFunction ** func,
                        GCallback * implementation)
{
  GumQuickFFIFunction * f;

  if (_gum_quick_try_unwrap (func_obj, klass, core, (gpointer *) &f))
  {
    *func = f;

    if (!JS_IsNull (receiver))
    {
      gpointer impl;
      if (!_gum_quick_native_pointer_get (ctx, receiver, core, &impl))
        return FALSE;
      *implementation = GUM_POINTER_TO_FUNCPTR (GCallback, impl);
    }
    else
    {
      *implementation = f->implementation;
    }
  }
  else
  {
    if (!_gum_quick_unwrap (ctx, receiver, klass, core, (gpointer *) &f))
      return FALSE;

    *func = f;
    *implementation = f->implementation;
  }

  return TRUE;
}

static gboolean
gum_quick_ffi_function_params_init (GumQuickFFIFunctionParams * params,
                                    GumQuickReturnValueShape return_shape,
                                    GumQuickArgs * args)
{
  JSContext * ctx = args->ctx;
  JSValueConst abi_or_options;
  JSValue val;

  params->ctx = ctx;

  abi_or_options = JS_UNDEFINED;
  if (!_gum_quick_args_parse (args, "pVA|V", &params->implementation,
      &params->return_type, &params->argument_types, &abi_or_options))
  {
    return FALSE;
  }
  params->abi_name = NULL;
  params->scheduling = GUM_QUICK_SCHEDULING_COOPERATIVE;
  params->return_shape = return_shape;

  if (JS_IsString (abi_or_options))
  {
    JSValueConst abi = abi_or_options;

    params->abi_name = JS_ToCString (ctx, abi);
  }
  else if (JS_IsObject (abi_or_options))
  {
    JSValueConst options = abi_or_options;
    GumQuickCore * core = args->core;

    val = JS_GetProperty (ctx, options, GUM_QUICK_CORE_ATOM (core, abi));
    if (JS_IsException (val))
      goto invalid_value;
    if (!JS_IsUndefined (val))
    {
      params->abi_name = JS_ToCString (ctx, val);
      if (params->abi_name == NULL)
        goto invalid_value;
      JS_FreeValue (ctx, val);
    }

    val = JS_GetProperty (ctx, options, GUM_QUICK_CORE_ATOM (core, scheduling));
    if (JS_IsException (val))
      goto invalid_value;
    if (!JS_IsUndefined (val))
    {
      if (!gum_quick_scheduling_behavior_get (ctx, val, &params->scheduling))
        goto invalid_value;
      JS_FreeValue (ctx, val);
    }
  }
  else if (!JS_IsUndefined (abi_or_options))
  {
    _gum_quick_throw_literal (ctx,
        "expected string or object containing options");
    return FALSE;
  }

  return TRUE;

invalid_value:
  {
    JS_FreeValue (ctx, val);
    JS_FreeCString (ctx, params->abi_name);
    params->abi_name = NULL;

    return FALSE;
  }
}

static void
gum_quick_ffi_function_params_destroy (GumQuickFFIFunctionParams * params)
{
  JSContext * ctx = params->ctx;

  JS_FreeCString (ctx, params->abi_name);
}

static gboolean
gum_quick_scheduling_behavior_get (JSContext * ctx,
                                   JSValueConst val,
                                   GumQuickSchedulingBehavior * behavior)
{
  const char * str;

  str = JS_ToCString (ctx, val);
  if (str == NULL)
    return FALSE;

  if (strcmp (str, "cooperative") == 0)
    *behavior = GUM_QUICK_SCHEDULING_COOPERATIVE;
  else if (strcmp (str, "exclusive") == 0)
    *behavior = GUM_QUICK_SCHEDULING_EXCLUSIVE;
  else
    goto invalid_value;

  JS_FreeCString (ctx, str);

  return TRUE;

invalid_value:
  {
    JS_FreeCString (ctx, str);

    _gum_quick_throw_literal (ctx, "invalid scheduling behavior value");
    return FALSE;
  }
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_native_callback_construct)
{
  JSValue wrapper = JS_NULL;
  JSValue func, rtype_value, atypes_array, proto;
  gchar * abi_str = NULL;
  GumQuickNativeCallback * cb = NULL;
  GumQuickNativePointer * ptr;
  ffi_type * rtype;
  guint nargs, i;
  JSValue val = JS_NULL;
  ffi_abi abi;

  if (!_gum_quick_args_parse (args, "FVA|s", &func, &rtype_value, &atypes_array,
      &abi_str))
    goto propagate_exception;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->native_callback_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  cb = g_slice_new0 (GumQuickNativeCallback);
  ptr = &cb->native_pointer;
  cb->wrapper = wrapper;
  cb->func = func;
  cb->core = core;

  if (!gum_quick_ffi_type_get (ctx, rtype_value, core, &rtype, &cb->data))
    goto propagate_exception;

  if (!_gum_quick_array_get_length (ctx, atypes_array, core, &nargs))
    goto propagate_exception;

  cb->atypes = g_new (ffi_type *, nargs);

  for (i = 0; i != nargs; i++)
  {
    ffi_type ** atype;

    val = JS_GetPropertyUint32 (ctx, atypes_array, i);
    if (JS_IsException (val))
      goto propagate_exception;

    atype = &cb->atypes[i];

    if (!gum_quick_ffi_type_get (ctx, val, core, atype, &cb->data))
      goto propagate_exception;

    JS_FreeValue (ctx, val);
    val = JS_NULL;
  }

  if (abi_str != NULL)
  {
    if (!gum_quick_ffi_abi_get (ctx, abi_str, &abi))
      goto propagate_exception;
  }
  else
  {
    abi = GUM_DEFAULT_FFI_ABI;
  }

  cb->closure = ffi_closure_alloc (sizeof (ffi_closure), &ptr->value);
  if (cb->closure == NULL)
    goto alloc_failed;

  if (ffi_prep_cif (&cb->cif, abi, (guint) nargs, rtype, cb->atypes) != FFI_OK)
    goto compilation_failed;

  if (ffi_prep_closure_loc (cb->closure, &cb->cif,
      gum_quick_native_callback_invoke, cb, ptr->value) != FFI_OK)
    goto prepare_failed;

  JS_SetOpaque (wrapper, cb);
  JS_DefinePropertyValue (ctx, wrapper,
      GUM_QUICK_CORE_ATOM (core, resource),
      JS_DupValue (ctx, func),
      0);

  return wrapper;

alloc_failed:
  {
    _gum_quick_throw_literal (ctx, "failed to allocate closure");
    goto propagate_exception;
  }
compilation_failed:
  {
    _gum_quick_throw_literal (ctx, "failed to compile function call interface");
    goto propagate_exception;
  }
prepare_failed:
  {
    _gum_quick_throw_literal (ctx, "failed to prepare closure");
    goto propagate_exception;
  }
propagate_exception:
  {
    JS_FreeValue (ctx, val);
    if (cb != NULL)
      gum_quick_native_callback_finalize (cb);
    JS_FreeValue (ctx, wrapper);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FINALIZER (gumjs_native_callback_finalize)
{
  GumQuickNativeCallback * c;

  c = JS_GetOpaque (val, core->native_callback_class);
  if (c == NULL)
    return;

  gum_quick_native_callback_finalize (c);
}

static void
gum_quick_native_callback_finalize (GumQuickNativeCallback * callback)
{
  g_clear_pointer (&callback->closure, ffi_closure_free);

  while (callback->data != NULL)
  {
    GSList * head = callback->data;
    g_free (head->data);
    callback->data = g_slist_delete_link (callback->data, head);
  }
  g_free (callback->atypes);

  g_slice_free (GumQuickNativeCallback, callback);
}

static void
gum_quick_native_callback_invoke (ffi_cif * cif,
                                  void * return_value,
                                  void ** args,
                                  void * user_data)
{
  GumQuickNativeCallback * self = user_data;
  GumQuickCore * core = self->core;
  gint saved_system_error;
  GumQuickScope scope;
  JSContext * ctx = core->ctx;
  ffi_type * rtype = cif->rtype;
  GumFFIArg * tmp_value;
  GumFFIArg * retval = gum_ffi_ret_value (rtype, return_value);
  JSValue this_obj;
  GumQuickCallbackContext * jcc = NULL;
  int argc, i;
  JSValue * argv;
  JSValue result;

  tmp_value = g_alloca (MAX (rtype->size, sizeof (GumFFIArg)));

  saved_system_error = gum_thread_get_system_error ();

  _gum_quick_scope_enter (&scope, core);

  JS_DupValue (ctx, self->wrapper);

  if (rtype != &ffi_type_void)
    memset (return_value, 0, MAX (rtype->size, sizeof (ffi_arg)));

  this_obj = gum_quick_callback_context_new (core, &saved_system_error, &jcc);

  argc = cif->nargs;
  argv = g_newa (JSValue, argc);

  for (i = 0; i != argc; i++)
  {
    argv[i] = gum_quick_value_from_ffi (ctx, args[i], cif->arg_types[i],
        core);
  }

  result = _gum_quick_scope_call (&scope, self->func, this_obj, argc, argv);

  for (i = 0; i != argc; i++)
    JS_FreeValue (ctx, argv[i]);

  if (jcc != NULL)
  {
    jcc->active = FALSE;
    jcc->system_error = NULL;
    JS_FreeValue (ctx, jcc->wrapper);
  }

  if (!JS_IsException (result) && cif->rtype != &ffi_type_void)
  {
    if (gum_quick_value_to_ffi (ctx, result, cif->rtype, core, tmp_value))
    {
      /* libffi closures require integral returns smaller than ffi_arg to fill the full word. */
      if (rtype == &ffi_type_sint8)
        *((ffi_sarg *) return_value) = tmp_value->v_sint8;
      else if (rtype == &ffi_type_uint8)
        *((ffi_arg *) return_value) = tmp_value->v_uint8;
      else if (rtype == &ffi_type_sint16)
        *((ffi_sarg *) return_value) = tmp_value->v_sint16;
      else if (rtype == &ffi_type_uint16)
        *((ffi_arg *) return_value) = tmp_value->v_uint16;
      else if (rtype == &ffi_type_sint32)
        *((ffi_sarg *) return_value) = tmp_value->v_sint32;
      else if (rtype == &ffi_type_uint32)
        *((ffi_arg *) return_value) = tmp_value->v_uint32;
      else
        memcpy (retval, tmp_value, rtype->size);
    }
    else
    {
      _gum_quick_scope_catch_and_emit (&scope);
    }
  }
  JS_FreeValue (ctx, result);

  JS_FreeValue (ctx, self->wrapper);

  _gum_quick_scope_leave (&scope);

  gum_thread_set_system_error (saved_system_error);
}

GUMJS_DEFINE_FINALIZER (gumjs_callback_context_finalize)
{
  GumQuickCallbackContext * c;

  c = JS_GetOpaque (val, core->callback_context_class);
  if (c == NULL)
    return;

  g_slice_free (GumQuickCallbackContext, c);
}

static JSValue
gum_quick_callback_context_new (GumQuickCore * core,
                                gint * system_error,
                                GumQuickCallbackContext ** context)
{
  JSValue wrapper;
  GumQuickCallbackContext * jcc;
  JSContext * ctx = core->ctx;

  wrapper = JS_NewObjectClass (ctx, core->callback_context_class);

  jcc = g_slice_new (GumQuickCallbackContext);
  jcc->wrapper = wrapper;
  jcc->active = TRUE;
  jcc->system_error = system_error;

  JS_SetOpaque (wrapper, jcc);

  *context = jcc;

  return wrapper;
}

GUMJS_DEFINE_GETTER (gumjs_callback_context_get_system_error)
{
  GumQuickCallbackContext * self;

  if (!gum_quick_callback_context_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewInt32 (ctx, *self->system_error);
}

GUMJS_DEFINE_SETTER (gumjs_callback_context_set_system_error)
{
  GumQuickCallbackContext * self;
  gint value;

  if (!gum_quick_callback_context_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_int_get (ctx, val, &value))
    return JS_EXCEPTION;

  *self->system_error = value;

  return JS_UNDEFINED;
}

static gboolean
gum_quick_callback_context_get (JSContext * ctx,
                                JSValueConst val,
                                GumQuickCore * core,
                                GumQuickCallbackContext ** cc)
{
  GumQuickCallbackContext * c;

  if (!_gum_quick_unwrap (ctx, val, core->callback_context_class, core,
        (gpointer *) &c))
    return FALSE;

  if (!c->active)
  {
    _gum_quick_throw_literal (ctx, "invalid operation");
    return FALSE;
  }

  *cc = c;
  return TRUE;
}

static gboolean
gum_quick_source_map_get (JSContext * ctx,
                          JSValueConst val,
                          GumQuickCore * core,
                          GumSourceMap ** source_map)
{
  return _gum_quick_unwrap (ctx, val, core->source_map_class, core,
      (gpointer *) source_map);
}

static JSValue
gumjs_source_map_new (const gchar * json,
                      GumQuickCore * core)
{
  JSValue result;
  JSContext * ctx = core->ctx;
  JSValue json_val;

  json_val = JS_NewString (ctx, json);

  result = JS_CallConstructor (ctx, core->source_map_ctor, 1, &json_val);

  JS_FreeValue (ctx, json_val);

  return result;
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_source_map_construct)
{
  JSValue wrapper = JS_NULL;
  const gchar * json;
  JSValue proto;
  GumSourceMap * map;

  if (!_gum_quick_args_parse (args, "s", &json))
    goto propagate_exception;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  wrapper = JS_NewObjectProtoClass (ctx, proto, core->source_map_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    goto propagate_exception;

  map = gum_source_map_new (ctx, json);
  if (map == NULL)
    goto invalid_source_map;

  JS_SetOpaque (wrapper, map);

  return wrapper;

invalid_source_map:
  {
    if (!JS_HasException (ctx))
      _gum_quick_throw_literal (ctx, "invalid source map");
    goto propagate_exception;
  }
propagate_exception:
  {
    JS_FreeValue (ctx, wrapper);

    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FINALIZER (gumjs_source_map_finalize)
{
  GumSourceMap * m;

  m = JS_GetOpaque (val, core->source_map_class);
  if (m == NULL)
    return;

  g_object_unref (m);
}

GUMJS_DEFINE_FUNCTION (gumjs_source_map_resolve)
{
  GumSourceMap * self;
  guint line, column;
  const gchar * source, * name;

  if (!gum_quick_source_map_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (args->count == 1)
  {
    if (!_gum_quick_args_parse (args, "u", &line))
      return JS_EXCEPTION;
    column = G_MAXUINT;
  }
  else
  {
    if (!_gum_quick_args_parse (args, "uu", &line, &column))
      return JS_EXCEPTION;
  }

  if (gum_source_map_resolve (self, &line, &column, &source, &name))
  {
    JSValue pos;
    const int fl = JS_PROP_C_W_E;

    pos = JS_NewArray (ctx);
    JS_DefinePropertyValueUint32 (ctx, pos, 0,
        (source != NULL) ? JS_NewString (ctx, source) : JS_NULL, fl);
    JS_DefinePropertyValueUint32 (ctx, pos, 1, JS_NewUint32 (ctx, line), fl);
    JS_DefinePropertyValueUint32 (ctx, pos, 2, JS_NewUint32 (ctx, column), fl);
    JS_DefinePropertyValueUint32 (ctx, pos, 3,
        (name != NULL) ? JS_NewString (ctx, name) : JS_NULL, fl);

    return pos;
  }
  else
  {
    return JS_NULL;
  }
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

  id = self->next_callback_id++;
  if (delay == 0)
    source = g_idle_source_new ();
  else
    source = g_timeout_source_new (delay > G_MAXUINT ? G_MAXUINT : (guint) delay);

  callback = gum_scheduled_callback_new (id, func, repeat, keep_alive, source,
      self);
  g_source_set_callback (source, (GSourceFunc) gum_scheduled_callback_invoke,
      callback, (GDestroyNotify) gum_scheduled_callback_free);

  g_hash_table_insert (self->scheduled_callbacks, GINT_TO_POINTER (id),
      callback);
  if (keep_alive)
    self->active_keepalive_timers++;
  g_queue_push_tail (&self->current_scope->scheduled_sources, source);

  return JS_NewUint32 (self->ctx, id);
}

static GumQuickScheduledCallback *
gum_quick_core_try_steal_scheduled_callback (GumQuickCore * self,
                                             gint id)
{
  GumQuickScheduledCallback * callback;
  gpointer raw_id;

  raw_id = GINT_TO_POINTER (id);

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

static gboolean
gum_quick_ffi_type_get_depth (JSContext * ctx,
                              JSValueConst val,
                              GumQuickCore * core,
                              ffi_type ** type,
                              GSList ** data,
                              guint depth)
{
  gboolean success = FALSE;
  JSValue field_value = JS_UNDEFINED;

  if (depth > 16)
  {
    _gum_quick_throw_literal (ctx, "struct type nesting too deep");
    return FALSE;
  }

  if (JS_IsString (val))
  {
    const gchar * type_name = JS_ToCString (ctx, val);
    if (type_name == NULL)
      return FALSE;
    success = gum_ffi_try_get_type_by_name (type_name, type);
    JS_FreeCString (ctx, type_name);
    if (success && depth > 0 && *type == &ffi_type_void)
      success = FALSE;
  }
  else if (JS_IsArray (val))
  {
    guint length, i;
    ffi_type ** fields, * struct_type;

    if (!_gum_quick_array_get_length (ctx, val, core, &length))
      return FALSE;

    if (length == 0 || length > 1024)
    {
      _gum_quick_throw_literal (ctx, "invalid struct field count");
      return FALSE;
    }

    fields = g_new (ffi_type *, length + 1);
    *data = g_slist_prepend (*data, fields);

    for (i = 0; i != length; i++)
    {
      field_value = JS_GetPropertyUint32 (ctx, val, i);
      if (JS_IsException (field_value))
        return FALSE;

      if (!gum_quick_ffi_type_get_depth (ctx, field_value, core, &fields[i],
          data, depth + 1))
        goto invalid_field_value;

      JS_FreeValue (ctx, field_value);
    }

    fields[length] = NULL;

    struct_type = g_new0 (ffi_type, 1);
    struct_type->type = FFI_TYPE_STRUCT;
    struct_type->elements = fields;
    *data = g_slist_prepend (*data, struct_type);

    *type = struct_type;
    success = TRUE;
  }

  if (!success)
    _gum_quick_throw_literal (ctx, "invalid type specified");

  return success;

invalid_field_value:
  {
    JS_FreeValue (ctx, field_value);

    return FALSE;
  }
}

static gboolean
gum_quick_ffi_type_get (JSContext * ctx,
                        JSValueConst val,
                        GumQuickCore * core,
                        ffi_type ** type,
                        GSList ** data)
{
  return gum_quick_ffi_type_get_depth (ctx, val, core, type, data, 0);
}

static gboolean
gum_quick_ffi_abi_get (JSContext * ctx,
                       const gchar * name,
                       ffi_abi * abi)
{
  if (gum_ffi_try_get_abi_by_name (name, abi))
    return TRUE;

  _gum_quick_throw_literal (ctx, "invalid abi specified");
  return FALSE;
}

static gboolean
gum_quick_value_to_ffi (JSContext * ctx,
                        JSValueConst sval,
                        const ffi_type * type,
                        GumQuickCore * core,
                        gpointer val)
{
  /* Write scalars via aligned union + memcpy so struct fields at 1/2/4-byte offsets avoid UB */
  GumFFIArg arg = { 0 };
  gint i;
  guint u;
  gint64 i64;
  guint64 u64;
  gdouble d;

  if (type == &ffi_type_void)
  {
    arg.v_pointer = NULL;
    memcpy (val, &arg.v_pointer, sizeof (arg.v_pointer));
    return TRUE;
  }
  else if (type == &ffi_type_pointer)
  {
    if (!_gum_quick_native_pointer_get (ctx, sval, core, &arg.v_pointer))
      return FALSE;
  }
  else if (type == &ffi_type_sint8)
  {
    if (!_gum_quick_int_get (ctx, sval, &i))
      return FALSE;
    arg.v_sint8 = i;
  }
  else if (type == &ffi_type_uint8)
  {
    if (!_gum_quick_uint_get (ctx, sval, &u))
      return FALSE;
    arg.v_uint8 = u;
  }
  else if (type == &ffi_type_sint16)
  {
    if (!_gum_quick_int_get (ctx, sval, &i))
      return FALSE;
    arg.v_sint16 = i;
  }
  else if (type == &ffi_type_uint16)
  {
    if (!_gum_quick_uint_get (ctx, sval, &u))
      return FALSE;
    arg.v_uint16 = u;
  }
  else if (type == &ffi_type_sint32)
  {
    if (!_gum_quick_int_get (ctx, sval, &i))
      return FALSE;
    arg.v_sint32 = i;
  }
  else if (type == &ffi_type_uint32)
  {
    if (!_gum_quick_uint_get (ctx, sval, &u))
      return FALSE;
    arg.v_uint32 = u;
  }
  else if (type == &ffi_type_sint64)
  {
    if (!_gum_quick_int64_get (ctx, sval, core, &i64))
      return FALSE;
    arg.v_sint64 = i64;
  }
  else if (type == &ffi_type_uint64)
  {
    if (!_gum_quick_uint64_get (ctx, sval, core, &u64))
      return FALSE;
    arg.v_uint64 = u64;
  }
  else if (type == &gum_ffi_type_size_t)
  {
    if (!_gum_quick_uint64_get (ctx, sval, core, &u64))
      return FALSE;

    switch (type->size)
    {
      case 8:
        arg.v_uint64 = u64;
        break;
      case 4:
        arg.v_uint32 = u64;
        break;
      case 2:
        arg.v_uint16 = u64;
        break;
      default:
        g_assert_not_reached ();
    }
  }
  else if (type == &gum_ffi_type_ssize_t)
  {
    if (!_gum_quick_int64_get (ctx, sval, core, &i64))
      return FALSE;

    switch (type->size)
    {
      case 8:
        arg.v_sint64 = i64;
        break;
      case 4:
        arg.v_sint32 = i64;
        break;
      case 2:
        arg.v_sint16 = i64;
        break;
      default:
        g_assert_not_reached ();
    }
  }
  else if (type == &ffi_type_float)
  {
    if (!_gum_quick_float64_get (ctx, sval, &d))
      return FALSE;
    arg.v_float = d;
  }
  else if (type == &ffi_type_double)
  {
    if (!_gum_quick_float64_get (ctx, sval, &d))
      return FALSE;
    arg.v_double = d;
  }
  else if (type->type == FFI_TYPE_STRUCT)
  {
    ffi_type ** const field_types = type->elements, ** t;
    guint length, expected_length, field_index;
    guint8 * field_values;
    gsize offset;

    if (!_gum_quick_array_get_length (ctx, sval, core, &length))
      return FALSE;

    expected_length = 0;
    for (t = field_types; *t != NULL; t++)
      expected_length++;

    if (length != expected_length)
    {
      _gum_quick_throw_literal (ctx,
          "provided array length does not match number of fields");
      return FALSE;
    }

    field_values = (guint8 *) val;
    offset = 0;

    for (field_index = 0; field_index != length; field_index++)
    {
      const ffi_type * field_type = field_types[field_index];
      JSValue field_sval;
      gboolean valid;

      offset = GUM_ALIGN_SIZE (offset, field_type->alignment);

      field_sval = JS_GetPropertyUint32 (ctx, sval, field_index);
      if (JS_IsException (field_sval))
        return FALSE;

      valid = gum_quick_value_to_ffi (ctx, field_sval, field_type, core,
          field_values + offset);

      JS_FreeValue (ctx, field_sval);

      if (!valid)
        return FALSE;

      offset += field_type->size;
    }

    return TRUE;
  }
  else
  {
    g_assert_not_reached ();
  }

  memcpy (val, &arg, type->size);
  return TRUE;
}

static JSValue
gum_quick_value_from_ffi (JSContext * ctx,
                          gconstpointer val,
                          const ffi_type * type,
                          GumQuickCore * core)
{
  GumFFIArg arg = { 0 };

  if (type == &ffi_type_void)
    return JS_UNDEFINED;

  if (type->type == FFI_TYPE_STRUCT)
  {
    ffi_type ** const field_types = type->elements, ** t;
    guint length, i;
    const guint8 * field_values;
    gsize offset;
    JSValue field_svalues;

    length = 0;
    for (t = field_types; *t != NULL; t++)
      length++;

    field_values = (const guint8 *) val;
    offset = 0;

    field_svalues = JS_NewArray (ctx);

    for (i = 0; i != length; i++)
    {
      const ffi_type * field_type = field_types[i];
      JSValue field_sval;

      offset = GUM_ALIGN_SIZE (offset, field_type->alignment);

      field_sval = gum_quick_value_from_ffi (ctx, field_values + offset,
          field_type, core);

      JS_DefinePropertyValueUint32 (ctx, field_svalues, i, field_sval,
          JS_PROP_C_W_E);

      offset += field_type->size;
    }

    return field_svalues;
  }

  memcpy (&arg, val, type->size);

  if (type == &ffi_type_pointer)
  {
    return _gum_quick_native_pointer_new (ctx, arg.v_pointer, core);
  }
  else if (type == &ffi_type_sint8)
  {
    return JS_NewInt32 (ctx, arg.v_sint8);
  }
  else if (type == &ffi_type_uint8)
  {
    return JS_NewUint32 (ctx, arg.v_uint8);
  }
  else if (type == &ffi_type_sint16)
  {
    return JS_NewInt32 (ctx, arg.v_sint16);
  }
  else if (type == &ffi_type_uint16)
  {
    return JS_NewUint32 (ctx, arg.v_uint16);
  }
  else if (type == &ffi_type_sint32)
  {
    return JS_NewInt32 (ctx, arg.v_sint32);
  }
  else if (type == &ffi_type_uint32)
  {
    return JS_NewUint32 (ctx, arg.v_uint32);
  }
  else if (type == &ffi_type_sint64)
  {
    return _gum_quick_int64_new (ctx, arg.v_sint64, core);
  }
  else if (type == &ffi_type_uint64)
  {
    return _gum_quick_uint64_new (ctx, arg.v_uint64, core);
  }
  else if (type == &gum_ffi_type_size_t)
  {
    guint64 u64;

    switch (type->size)
    {
      case 8:
        u64 = arg.v_uint64;
        break;
      case 4:
        u64 = arg.v_uint32;
        break;
      case 2:
        u64 = arg.v_uint16;
        break;
      default:
        u64 = 0;
        g_assert_not_reached ();
    }

    return _gum_quick_uint64_new (ctx, u64, core);
  }
  else if (type == &gum_ffi_type_ssize_t)
  {
    gint64 i64;

    switch (type->size)
    {
      case 8:
        i64 = arg.v_sint64;
        break;
      case 4:
        i64 = arg.v_sint32;
        break;
      case 2:
        i64 = arg.v_sint16;
        break;
      default:
        i64 = 0;
        g_assert_not_reached ();
    }

    return _gum_quick_int64_new (ctx, i64, core);
  }
  else if (type == &ffi_type_float)
  {
    return JS_NewFloat64 (ctx, arg.v_float);
  }
  else if (type == &ffi_type_double)
  {
    return JS_NewFloat64 (ctx, arg.v_double);
  }
  else
  {
    g_assert_not_reached ();
  }
}

static void
gum_quick_core_setup_atoms (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;

#define GUM_SETUP_ATOM(id) \
    GUM_SETUP_ATOM_NAMED (id, G_STRINGIFY (id))
#define GUM_SETUP_ATOM_NAMED(id, name) \
    GUM_QUICK_CORE_ATOM (self, id) = JS_NewAtom (ctx, name)

  GUM_SETUP_ATOM (abi);
  GUM_SETUP_ATOM (autoClose);
  GUM_SETUP_ATOM_NAMED (cachedInput, "$i");
  GUM_SETUP_ATOM_NAMED (cachedOutput, "$o");
  GUM_SETUP_ATOM (handle);
  GUM_SETUP_ATOM (ip);
  GUM_SETUP_ATOM (length);
  GUM_SETUP_ATOM (path);
  GUM_SETUP_ATOM (port);
  GUM_SETUP_ATOM (prototype);
  GUM_SETUP_ATOM_NAMED (resource, "$r");
  GUM_SETUP_ATOM (scheduling);
  GUM_SETUP_ATOM_NAMED (system_error,
      gum_quick_core_system_error_field_name ());
  GUM_SETUP_ATOM (value);

#undef GUM_SETUP_ATOM
}

static const gchar *
gum_quick_core_system_error_field_name (void)
{
#ifdef G_OS_WIN32
  return "lastError";
#else
  return "errno";
#endif
}

static void
gum_quick_core_teardown_atoms (GumQuickCore * self)
{
  JSContext * ctx = self->ctx;

#define GUM_TEARDOWN_ATOM(id) \
    JS_FreeAtom (ctx, GUM_QUICK_CORE_ATOM (self, id)); \
    GUM_QUICK_CORE_ATOM (self, id) = JS_ATOM_NULL

  GUM_TEARDOWN_ATOM (abi);
  GUM_TEARDOWN_ATOM (autoClose);
  GUM_TEARDOWN_ATOM (cachedInput);
  GUM_TEARDOWN_ATOM (cachedOutput);
  GUM_TEARDOWN_ATOM (handle);
  GUM_TEARDOWN_ATOM (ip);
  GUM_TEARDOWN_ATOM (length);
  GUM_TEARDOWN_ATOM (path);
  GUM_TEARDOWN_ATOM (port);
  GUM_TEARDOWN_ATOM (prototype);
  GUM_TEARDOWN_ATOM (resource);
  GUM_TEARDOWN_ATOM (scheduling);
  GUM_TEARDOWN_ATOM (system_error);
  GUM_TEARDOWN_ATOM (value);

#undef GUM_TEARDOWN_ATOM
}
