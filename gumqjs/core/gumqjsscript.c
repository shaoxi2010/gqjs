/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2026 Thanos Petsas <thanpetsas@gmail.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumqjsscript.h"

#include "gumqjsbackend-priv.h"
#include "gumqjsbackend.h"
#include "gumqjsscript-priv.h"
#include "gumquickchecksum.h"
#include "gumquickcore.h"
#include "gumquickdbus.h"
#include "gumquickfile.h"
#include "gumquickfilemonitor.h"
#include "gumquickfs.h"
#include "gumquickglib.h"
#include "gumquickmemory.h"
#include "gumquickmodule.h"
#include "gumquicksocket.h"
#include "gumquickstream.h"
#include "gumquicksubprocess.h"
#include "gumscripttask.h"
#ifdef HAVE_SQLITE
# include "gumquickdatabase.h"
#endif

typedef guint GumScriptState;
typedef guint GumInterruptState;
typedef struct _GumUnloadNotifyCallback GumUnloadNotifyCallback;
typedef void (* GumUnloadNotifyFunc) (GumQjsScript * self,
    gpointer user_data);
typedef struct _GumLogDispatch GumLogDispatch;
typedef struct _GumErrorDispatch GumErrorDispatch;
typedef struct _GumLogHandlerBox GumLogHandlerBox;
typedef struct _GumErrorHandlerBox GumErrorHandlerBox;

struct _GumLogHandlerBox
{
  gint ref_count;
  GumQjsLogHandler handler;
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumErrorHandlerBox
{
  gint ref_count;
  GumQjsErrorHandler handler;
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumQjsScript
{
  GObject parent;

  gchar * name;
  gchar * source;
  GBytes * bytecode;
  GMainContext * main_context;
  GumQjsBackend * backend;

  GumScriptState state;
  GRecMutex interrupt_mutex;
  gint interrupt_state;  /* atomic: low 2 bits = GumInterruptState, bit 2 = executing */
  GSList * on_unload;
  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  GumQuickCore core;
  GumQuickMemory memory;
  GumQuickModule module;
  GumQuickFile file;
  GumQuickFs fs;
  GumQuickFileMonitorModule file_monitor;
  GumQuickChecksum checksum;
  GumQuickStream stream;
  GumQuickSocket socket;
#ifdef HAVE_SQLITE
  GumQuickDatabase database;
#endif
  GumQuickGlib glib;
  GumQuickSubprocess subprocess;
  GumQuickDBus dbus;

  GMutex handler_mutex;
  GumLogHandlerBox * log_box;
  GumErrorHandlerBox * error_box;

  GMutex process_mutex;
  gchar ** script_args;
  gchar * script_path;
  gint exit_code;        /* atomic */
  gint exit_requested;   /* atomic boolean */
  GumQjsExitNotify exit_notify;
  gpointer exit_notify_data;

  gboolean context_flushing_emitted;
  gboolean context_disposing_emitted;
};

enum
{
  CONTEXT_FLUSHING,
  CONTEXT_DISPOSING,
  LAST_SIGNAL
};

static guint gum_qjs_script_signals[LAST_SIGNAL] = { 0, };

enum
{
  PROP_0,
  PROP_NAME,
  PROP_SOURCE,
  PROP_BYTECODE,
  PROP_MAIN_CONTEXT,
  PROP_BACKEND
};

enum _GumScriptState
{
  GUM_SCRIPT_STATE_CREATED,
  GUM_SCRIPT_STATE_LOADING,
  GUM_SCRIPT_STATE_LOADED,
  GUM_SCRIPT_STATE_UNLOADING,
  GUM_SCRIPT_STATE_UNLOADED
};

enum _GumInterruptState
{
  GUM_INTERRUPT_NONE = 0,
  GUM_INTERRUPT_ONCE = 1,
  GUM_INTERRUPT_FOREVER = 2
};

#define GUM_INTERRUPT_STATE_MASK 0x03
#define GUM_INTERRUPT_EXECUTING  0x04

struct _GumUnloadNotifyCallback
{
  GumUnloadNotifyFunc func;
  gpointer data;
  GDestroyNotify data_destroy;
};

struct _GumLogDispatch
{
  GumQjsScript * script;
  GumQjsLogLevel level;
  gchar * text;
};

struct _GumErrorDispatch
{
  GumQjsScript * script;
  gchar * message;
  gchar * stack;
  gchar * file_name;
  gint line_number;
  gint column_number;
};

static void gum_load_task_box_finalize (JSRuntime * rt, JSValue val);

static const JSClassDef gum_load_task_box_def =
{
  .class_name = "GumLoadTaskBox",
  .finalizer = gum_load_task_box_finalize,
};

static void gum_qjs_script_dispose (GObject * object);
static void gum_qjs_script_finalize (GObject * object);
static void gum_qjs_script_get_property (GObject * object, guint property_id,
    GValue * value, GParamSpec * pspec);
static void gum_qjs_script_set_property (GObject * object, guint property_id,
    const GValue * value, GParamSpec * pspec);
static void gum_qjs_script_destroy_context (GumQjsScript * self);

static void gum_qjs_script_do_load (GumScriptTask * task,
    GumQjsScript * self, gpointer task_data, GCancellable * cancellable);
static void gum_qjs_script_execute_runtime (GumQjsScript * self,
    GumScriptTask * task);
static void gum_qjs_script_on_runtime_loaded (JSValue error,
    gpointer user_data);
static void gum_qjs_script_execute_entrypoints (GumQjsScript * self,
    GumScriptTask * task);
static JSValue gum_qjs_script_on_entrypoints_executed (JSContext * ctx,
    JSValueConst this_val, int argc, JSValueConst * argv, int magic,
    JSValue * func_data);
static void gum_qjs_script_schedule_load_task_completion (
    GumQjsScript * self, GumScriptTask * task);
static gboolean gum_qjs_script_complete_load_task (GumScriptTask * task);
static void gum_qjs_script_do_unload (GumScriptTask * task,
    GumQjsScript * self, gpointer task_data, GCancellable * cancellable);
static void gum_qjs_script_complete_unload_task (GumQjsScript * self,
    GumScriptTask * task);
static void gum_qjs_script_try_unload (GumQjsScript * self);
static void gum_qjs_script_once_unloaded (GumQjsScript * self,
    GumUnloadNotifyFunc func, gpointer data, GDestroyNotify data_destroy);

static int gum_qjs_script_interrupt_handler (JSRuntime * runtime,
    void * opaque);
static void gum_qjs_register_interrupt_handler (GumQjsScript * script);
static void gum_qjs_remove_interrupt_handler (GumQjsScript * script);

static void gum_qjs_script_emit_log (GumQjsLogLevel level, const gchar * text,
    gpointer user_data);
static gboolean gum_qjs_script_do_emit_log (GumLogDispatch * d);
static void gum_qjs_log_dispatch_free (GumLogDispatch * d);

static void gum_qjs_script_emit_error (const GumQjsErrorInfo * info,
    gpointer user_data);
static gboolean gum_qjs_script_do_emit_error (GumErrorDispatch * d);
static void gum_qjs_error_dispatch_free (GumErrorDispatch * d);

G_DEFINE_TYPE (GumQjsScript, gum_qjs_script, G_TYPE_OBJECT)

static void
gum_qjs_script_class_init (GumQjsScriptClass * klass)
{
  GObjectClass * object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = gum_qjs_script_dispose;
  object_class->finalize = gum_qjs_script_finalize;
  object_class->get_property = gum_qjs_script_get_property;
  object_class->set_property = gum_qjs_script_set_property;

  g_object_class_install_property (object_class, PROP_NAME,
      g_param_spec_string ("name", "Name", "Name", NULL,
      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (object_class, PROP_SOURCE,
      g_param_spec_string ("source", "Source", "Source code", NULL,
      G_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (object_class, PROP_BYTECODE,
      g_param_spec_boxed ("bytecode", "Bytecode", "Bytecode", G_TYPE_BYTES,
      G_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (object_class, PROP_MAIN_CONTEXT,
      g_param_spec_boxed ("main-context", "MainContext",
      "MainContext being used", G_TYPE_MAIN_CONTEXT,
      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (object_class, PROP_BACKEND,
      g_param_spec_object ("backend", "Backend", "Backend being used",
      GUM_TYPE_QJS_BACKEND,
      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));

  gum_qjs_script_signals[CONTEXT_FLUSHING] = g_signal_new ("context-flushing",
      G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_FIRST, 0, NULL, NULL,
      g_cclosure_marshal_VOID__POINTER, G_TYPE_NONE, 1, G_TYPE_POINTER);
  gum_qjs_script_signals[CONTEXT_DISPOSING] = g_signal_new ("context-disposing",
      G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_FIRST, 0, NULL, NULL,
      g_cclosure_marshal_VOID__POINTER, G_TYPE_NONE, 1, G_TYPE_POINTER);
}

static void
gum_qjs_script_init (GumQjsScript * self)
{
  self->name = g_strdup ("agent");

  g_rec_mutex_init (&self->interrupt_mutex);
  g_mutex_init (&self->handler_mutex);
  g_mutex_init (&self->process_mutex);
  self->state = GUM_SCRIPT_STATE_CREATED;
  self->interrupt_state = GUM_INTERRUPT_NONE;
  self->exit_code = 0;
  self->exit_requested = FALSE;
  self->on_unload = NULL;
}

static void
gum_qjs_script_dispose (GObject * object)
{
  GumQjsScript * self = GUM_QJS_SCRIPT (object);
  GumScriptState state;
  gboolean has_ctx;

  gum_qjs_script_set_log_handler (self, NULL, NULL, NULL);
  gum_qjs_script_set_error_handler (self, NULL, NULL, NULL);
  gum_qjs_script_set_exit_notify (self, NULL, NULL);

  g_rec_mutex_lock (&self->interrupt_mutex);
  state = self->state;
  has_ctx = self->ctx != NULL;
  g_rec_mutex_unlock (&self->interrupt_mutex);

  if (state == GUM_SCRIPT_STATE_LOADED)
  {
    /* dispose() will be triggered again at the end of unload() */
    gum_qjs_script_unload (self, NULL, NULL, NULL);
  }
  else
  {
    /* Release interrupt_mutex before destroy_context to preserve scope -> interrupt lock order. */
    if (state == GUM_SCRIPT_STATE_CREATED && has_ctx)
      gum_qjs_script_destroy_context (self);

    g_clear_pointer (&self->main_context, g_main_context_unref);
    g_clear_pointer (&self->backend, g_object_unref);
  }

  G_OBJECT_CLASS (gum_qjs_script_parent_class)->dispose (object);
}

static void
gum_qjs_script_finalize (GObject * object)
{
  GumQjsScript * self = GUM_QJS_SCRIPT (object);

  g_rec_mutex_clear (&self->interrupt_mutex);
  g_mutex_clear (&self->handler_mutex);
  g_mutex_clear (&self->process_mutex);

  g_strfreev (self->script_args);
  g_free (self->script_path);
  g_free (self->name);
  g_free (self->source);
  g_bytes_unref (self->bytecode);

  G_OBJECT_CLASS (gum_qjs_script_parent_class)->finalize (object);
}

static void
gum_qjs_script_get_property (GObject * object,
                             guint property_id,
                             GValue * value,
                             GParamSpec * pspec)
{
  GumQjsScript * self = GUM_QJS_SCRIPT (object);

  switch (property_id)
  {
    case PROP_NAME:
      g_value_set_string (value, self->name);
      break;
    case PROP_MAIN_CONTEXT:
      g_value_set_boxed (value, self->main_context);
      break;
    case PROP_BACKEND:
      g_value_set_object (value, self->backend);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
  }
}

static void
gum_qjs_script_set_property (GObject * object,
                             guint property_id,
                             const GValue * value,
                             GParamSpec * pspec)
{
  GumQjsScript * self = GUM_QJS_SCRIPT (object);

  switch (property_id)
  {
    case PROP_NAME:
      g_free (self->name);
      self->name = g_value_dup_string (value);
      break;
    case PROP_SOURCE:
      g_free (self->source);
      self->source = g_value_dup_string (value);
      break;
    case PROP_BYTECODE:
      g_bytes_unref (self->bytecode);
      self->bytecode = g_value_dup_boxed (value);
      break;
    case PROP_MAIN_CONTEXT:
      if (self->main_context != NULL)
        g_main_context_unref (self->main_context);
      self->main_context = g_value_dup_boxed (value);
      break;
    case PROP_BACKEND:
      if (self->backend != NULL)
        g_object_unref (self->backend);
      self->backend = GUM_QJS_BACKEND (g_value_dup_object (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
  }
}

gboolean
gum_qjs_script_create_context (GumQjsScript * self,
                               GError ** error)
{
  GumQuickCore * core = &self->core;
  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  JSValue global_obj;
  GumQuickScope scope = { core, NULL, };

  g_assert (self->ctx == NULL);

  rt = JS_NewRuntime ();
  JS_SetRuntimeOpaque (rt, core);

  ctx = JS_NewContext (rt);
  JS_SetContextOpaque (ctx, core);

  if (self->bytecode != NULL)
  {
    program = gum_qjs_backend_read_program (self->backend, ctx,
        self->bytecode, error);
  }
  else
  {
    program = gum_qjs_backend_compile_program (self->backend, ctx,
        self->name, self->source, error);
  }
  if (program == NULL)
    goto malformed_program;

  self->rt = rt;
  self->ctx = ctx;
  self->program = program;

  global_obj = JS_GetGlobalObject (ctx);

  _gum_quick_core_init (core, self, ctx, global_obj,
      gum_qjs_backend_get_scope_mutex (self->backend),
      program, gum_qjs_script_emit_log, gum_qjs_script_emit_error, self,
      gum_qjs_backend_get_scheduler (self->backend));

  core->current_scope = &scope;

  _gum_quick_memory_init (&self->memory, global_obj, core);
  _gum_quick_module_init (&self->module, global_obj, core);
  _gum_quick_file_init (&self->file, global_obj, core);
  _gum_quick_checksum_init (&self->checksum, global_obj, core);
  _gum_quick_stream_init (&self->stream, global_obj, core);
  _gum_quick_socket_init (&self->socket, global_obj, &self->stream, core);
#ifdef HAVE_SQLITE
  _gum_quick_database_init (&self->database, global_obj, core);
#endif
  _gum_quick_glib_init (&self->glib, global_obj, core);
  _gum_quick_fs_init (&self->fs, global_obj, core);
  _gum_quick_file_monitor_init (&self->file_monitor, global_obj, core);
  _gum_quick_subprocess_init (&self->subprocess, global_obj, core);
  _gum_quick_dbus_init (&self->dbus, global_obj, core);

  JS_FreeValue (ctx, global_obj);

  core->current_scope = NULL;

  g_free (self->source);
  self->source = NULL;

  g_bytes_unref (self->bytecode);
  self->bytecode = NULL;

  gum_qjs_register_interrupt_handler (self);

  return TRUE;

malformed_program:
  {
    JS_FreeContext (ctx);
    JS_FreeRuntime (rt);

    return FALSE;
  }
}

static void
gum_qjs_script_emit_context_flushing (GumQjsScript * self)
{
  if (!self->context_flushing_emitted && self->ctx != NULL)
  {
    self->context_flushing_emitted = TRUE;
    g_signal_emit (self, gum_qjs_script_signals[CONTEXT_FLUSHING], 0,
        self->ctx);
  }
}

static void
gum_qjs_script_emit_context_disposing (GumQjsScript * self)
{
  gum_qjs_script_emit_context_flushing (self);
  if (!self->context_disposing_emitted && self->ctx != NULL)
  {
    self->context_disposing_emitted = TRUE;
    g_signal_emit (self, gum_qjs_script_signals[CONTEXT_DISPOSING], 0,
        self->ctx);
  }
}

gpointer
gum_qjs_script_get_quickjs_context (GumQjsScript * self)
{
  return self->ctx;
}

gpointer
gum_qjs_script_get_quickjs_runtime (GumQjsScript * self)
{
  return self->rt;
}

gpointer
gum_qjs_script_enter_scope (GumQjsScript * self)
{
  GumQuickScope * scope = g_new0 (GumQuickScope, 1);
  _gum_quick_scope_enter (scope, &self->core);
  return scope;
}

void
gum_qjs_script_leave_scope (GumQjsScript * self,
                            gpointer scope_handle)
{
  GumQuickScope * scope = (GumQuickScope *) scope_handle;
  (void) self;
  _gum_quick_scope_leave (scope);
  g_free (scope);
}

gboolean
gum_qjs_script_has_pending_activity (GumQjsScript * self)
{
  GRecMutex * scope_mutex;
  GumQuickCore * core;
  gboolean active = FALSE;

  if (self == NULL || self->backend == NULL)
    return FALSE;

  scope_mutex = gum_qjs_backend_get_scope_mutex (self->backend);
  g_rec_mutex_lock (scope_mutex);

  g_rec_mutex_lock (&self->interrupt_mutex);
  if (self->ctx == NULL || self->state != GUM_SCRIPT_STATE_LOADED)
  {
    g_rec_mutex_unlock (&self->interrupt_mutex);
    g_rec_mutex_unlock (scope_mutex);
    return FALSE;
  }
  g_rec_mutex_unlock (&self->interrupt_mutex);

  core = &self->core;

  if (core->usage_count > 0 ||
      (core->scheduled_callbacks != NULL &&
          g_hash_table_size (core->scheduled_callbacks) > 0) ||
      (self->dbus.exports != NULL && self->dbus.exports->len > 0) ||
      (self->dbus.subscriptions != NULL && self->dbus.subscriptions->len > 0) ||
      (self->dbus.owned_names != NULL && self->dbus.owned_names->len > 0) ||
      (self->file_monitor.monitors != NULL &&
          g_hash_table_size (self->file_monitor.monitors) > 0) ||
      (self->glib.signal_sources != NULL &&
          g_hash_table_size (self->glib.signal_sources) > 0) ||
      (self->rt != NULL && JS_IsJobPending (self->rt)))
  {
    active = TRUE;
  }

  g_rec_mutex_unlock (scope_mutex);

  return active;
}

static void
gum_qjs_script_destroy_context (GumQjsScript * self)
{
  GumQuickCore * core = &self->core;

  g_assert (self->ctx != NULL);

  {
    GumQuickScope scope;

    _gum_quick_scope_enter (&scope, core);

    gum_qjs_script_emit_context_disposing (self);

    _gum_quick_dbus_dispose (&self->dbus);
    _gum_quick_subprocess_dispose (&self->subprocess);
    _gum_quick_file_monitor_dispose (&self->file_monitor);
    _gum_quick_fs_dispose (&self->fs);
    _gum_quick_glib_dispose (&self->glib);
#ifdef HAVE_SQLITE
    _gum_quick_database_dispose (&self->database);
#endif
    _gum_quick_socket_dispose (&self->socket);
    _gum_quick_stream_dispose (&self->stream);
    _gum_quick_checksum_dispose (&self->checksum);
    _gum_quick_file_dispose (&self->file);
    _gum_quick_module_dispose (&self->module);
    _gum_quick_memory_dispose (&self->memory);
    _gum_quick_core_dispose (core);

    _gum_quick_scope_leave (&scope);
  }

  {
    GumQuickScope scope = { core, NULL, };

    core->current_scope = &scope;

    gum_es_program_free (self->program, self->ctx);
    self->program = NULL;

    JS_FreeContext (self->ctx);
    self->ctx = NULL;

    gum_qjs_remove_interrupt_handler (self);
    g_atomic_int_set (&self->interrupt_state, GUM_INTERRUPT_NONE);
    /*
     * NOTE: interrupt_mutex is NOT cleared here. dispose() locks it after
     * destroy_context runs (via unload), so it must remain valid until
     * finalize().
     */

    JS_FreeRuntime (self->rt);
    self->rt = NULL;

    core->current_scope = NULL;
  }

  _gum_quick_dbus_finalize (&self->dbus);
  _gum_quick_subprocess_finalize (&self->subprocess);
  _gum_quick_file_monitor_finalize (&self->file_monitor);
  _gum_quick_fs_finalize (&self->fs);
  _gum_quick_glib_finalize (&self->glib);
#ifdef HAVE_SQLITE
  _gum_quick_database_finalize (&self->database);
#endif
  _gum_quick_socket_finalize (&self->socket);
  _gum_quick_stream_finalize (&self->stream);
  _gum_quick_checksum_finalize (&self->checksum);
  _gum_quick_file_finalize (&self->file);
  _gum_quick_module_finalize (&self->module);
  _gum_quick_memory_finalize (&self->memory);
  _gum_quick_core_finalize (core);
}

void
gum_qjs_script_load (GumQjsScript * self,
                     GCancellable * cancellable,
                     GAsyncReadyCallback callback,
                     gpointer user_data)
{
  GumScriptTask * task;

  task = gum_script_task_new ((GumScriptTaskFunc) gum_qjs_script_do_load,
      self, cancellable, callback, user_data);
  gum_script_task_run_in_js_thread (task,
      gum_qjs_backend_get_scheduler (self->backend));
  g_object_unref (task);
}

void
gum_qjs_script_load_finish (GumQjsScript * self,
                            GAsyncResult * result)
{
  (void) self;
  gum_script_task_propagate_pointer (GUM_SCRIPT_TASK (result), NULL);
}

void
gum_qjs_script_load_sync (GumQjsScript * self,
                          GCancellable * cancellable)
{
  GumScriptTask * task;

  task = gum_script_task_new ((GumScriptTaskFunc) gum_qjs_script_do_load,
      self, cancellable, NULL, NULL);
  gum_script_task_run_in_js_thread_sync (task,
      gum_qjs_backend_get_scheduler (self->backend));
  gum_script_task_propagate_pointer (task, NULL);
  g_object_unref (task);
}

static void
gum_qjs_script_do_load (GumScriptTask * task,
                        GumQjsScript * self,
                        gpointer task_data,
                        GCancellable * cancellable)
{
  (void) task_data;
  (void) cancellable;

  g_rec_mutex_lock (&self->interrupt_mutex);
  if (self->state != GUM_SCRIPT_STATE_CREATED)
  {
    g_rec_mutex_unlock (&self->interrupt_mutex);
    goto invalid_operation;
  }

  self->state = GUM_SCRIPT_STATE_LOADING;
  g_rec_mutex_unlock (&self->interrupt_mutex);

  gum_qjs_script_execute_runtime (self, task);

  return;

invalid_operation:
  {
    gum_script_task_return_error (task,
        g_error_new_literal (
          GUM_ERROR,
          GUM_ERROR_NOT_SUPPORTED,
          "Invalid operation"));
  }
}

static void
gum_qjs_script_execute_runtime (GumQjsScript * self,
                                GumScriptTask * task)
{
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, &self->core);

  gum_es_program_load_runtime (self->program, self->ctx,
      gum_qjs_script_on_runtime_loaded, g_object_ref (task),
      g_object_unref);

  _gum_quick_scope_leave (&scope);
}

static void
gum_qjs_script_on_runtime_loaded (JSValue error,
                                  gpointer user_data)
{
  GumScriptTask * task = user_data;
  GumQjsScript * self;

  self = GUM_QJS_SCRIPT (
      g_async_result_get_source_object (G_ASYNC_RESULT (task)));

  if (JS_IsNull (error))
  {
    gum_qjs_script_execute_entrypoints (self, task);
  }
  else
  {
    _gum_quick_core_on_unhandled_exception (&self->core, error);
    gum_qjs_script_schedule_load_task_completion (self, task);
  }

  g_object_unref (self);
}

static void
gum_qjs_script_execute_entrypoints (GumQjsScript * self,
                                    GumScriptTask * task)
{
  GumQuickScope scope = GUM_QUICK_SCOPE_INIT (&self->core);
  JSContext * ctx = self->ctx;
  GArray * entrypoints;
  guint i;

  entrypoints = self->program->entrypoints;

  if (gum_es_program_is_esm (self->program))
  {
    JSValue pending;
    guint num_results;
    JSValue global_obj, promise_class, all_settled, loaded_promise, then;
    JSValue task_obj, on_loaded, val;

    pending = JS_NewArray (ctx);
    num_results = 0;
    for (i = 0; i != entrypoints->len; i++)
    {
      JSValue result;

      result = JS_EvalFunction (ctx, g_array_index (entrypoints, JSValue, i));
      if (JS_IsException (result))
      {
        _gum_quick_scope_catch_and_emit (&scope);
      }
      else
      {
        JS_DefinePropertyValueUint32 (ctx, pending, num_results++, result,
            JS_PROP_C_W_E);
      }
    }

    global_obj = JS_GetGlobalObject (ctx);
    promise_class = JS_GetPropertyStr (ctx, global_obj, "Promise");
    all_settled = JS_GetPropertyStr (ctx, promise_class, "allSettled");

    loaded_promise = JS_Call (ctx, all_settled, promise_class, 1, &pending);

    then = JS_GetPropertyStr (ctx, loaded_promise, "then");

    {
      JSClassID box_class = 0;

      JS_NewClassID (self->rt, &box_class);
      JS_NewClass (self->rt, box_class, &gum_load_task_box_def);
      task_obj = JS_NewObjectClass (ctx, box_class);
      JS_SetOpaque (task_obj, g_object_ref (task));
    }

    on_loaded = JS_NewCFunctionData (ctx,
        gum_qjs_script_on_entrypoints_executed, 1, 0, 1, &task_obj);

    val = JS_Call (ctx, then, loaded_promise, 1, &on_loaded);

    JS_FreeValue (ctx, val);
    JS_FreeValue (ctx, on_loaded);
    JS_FreeValue (ctx, task_obj);
    JS_FreeValue (ctx, then);
    JS_FreeValue (ctx, loaded_promise);
    JS_FreeValue (ctx, all_settled);
    JS_FreeValue (ctx, promise_class);
    JS_FreeValue (ctx, global_obj);
    JS_FreeValue (ctx, pending);
  }
  else
  {
    for (i = 0; i != entrypoints->len; i++)
    {
      JSValue result;

      result = JS_EvalFunction (ctx, g_array_index (entrypoints, JSValue, i));
      if (JS_IsException (result))
        _gum_quick_scope_catch_and_emit (&scope);

      JS_FreeValue (ctx, result);
    }

    gum_qjs_script_schedule_load_task_completion (self, task);
  }

  g_array_set_size (entrypoints, 0);
}

static void
gum_load_task_box_finalize (JSRuntime * rt,
                            JSValue val)
{
  GumScriptTask * task;

  (void) rt;

  task = JS_GetOpaque (val, JS_GetClassID (val));
  if (task != NULL)
  {
    JS_SetOpaque (val, NULL);
    g_object_unref (task);
  }
}

static JSValue
gum_qjs_script_on_entrypoints_executed (JSContext * ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst * argv,
                                        int magic,
                                        JSValue * func_data)
{
  JSValueConst results = argv[0];
  GumScriptTask * task;
  GumQjsScript * self;
  GumQuickCore * core;
  guint n, i;

  (void) this_val;
  (void) argc;
  (void) magic;

  task = JS_GetOpaque (func_data[0], JS_GetClassID (func_data[0]));
  if (task == NULL)
    return JS_UNDEFINED;
  JS_SetOpaque (func_data[0], NULL);
  self = GUM_QJS_SCRIPT (
      g_async_result_get_source_object (G_ASYNC_RESULT (task)));
  core = &self->core;

  _gum_quick_array_get_length (ctx, results, core, &n);
  for (i = 0; i != n; i++)
  {
    JSValue result, reason;

    result = JS_GetPropertyUint32 (ctx, results, i);

    reason = JS_GetPropertyStr (ctx, result, "reason");
    if (!JS_IsUndefined (reason))
      _gum_quick_core_on_unhandled_exception (core, reason);

    JS_FreeValue (ctx, reason);
    JS_FreeValue (ctx, result);
  }

  gum_qjs_script_schedule_load_task_completion (self, task);

  g_object_unref (self);
  g_object_unref (task);

  return JS_UNDEFINED;
}

static void
gum_qjs_script_schedule_load_task_completion (GumQjsScript * self,
                                              GumScriptTask * task)
{
  GumQuickCore * core = &self->core;
  GSource * source;

  source = g_idle_source_new ();
  g_source_set_callback (source,
      (GSourceFunc) gum_qjs_script_complete_load_task,
      g_object_ref (task), g_object_unref);
  g_source_attach (source,
      gum_script_scheduler_get_js_context (core->scheduler));
  g_source_unref (source);

  _gum_quick_core_pin (core);
}

static gboolean
gum_qjs_script_complete_load_task (GumScriptTask * task)
{
  GumQjsScript * self;
  GumQuickCore * core;
  GumQuickScope scope;
  gboolean terminating;

  self = GUM_QJS_SCRIPT (
      g_async_result_get_source_object (G_ASYNC_RESULT (task)));
  core = &self->core;

  _gum_quick_scope_enter (&scope, core);
  _gum_quick_core_unpin (core);
  _gum_quick_scope_leave (&scope);

  g_rec_mutex_lock (&self->interrupt_mutex);
  self->state = GUM_SCRIPT_STATE_LOADED;
  terminating = (g_atomic_int_get (&self->interrupt_state) &
      GUM_INTERRUPT_STATE_MASK) == GUM_INTERRUPT_FOREVER;
  g_rec_mutex_unlock (&self->interrupt_mutex);

  gum_script_task_return_pointer (task, NULL, NULL);

  if (terminating)
    gum_qjs_script_unload (self, NULL, NULL, NULL);

  g_object_unref (self);

  return G_SOURCE_REMOVE;
}

void
gum_qjs_script_unload (GumQjsScript * self,
                       GCancellable * cancellable,
                       GAsyncReadyCallback callback,
                       gpointer user_data)
{
  GumScriptTask * task;

  task = gum_script_task_new ((GumScriptTaskFunc) gum_qjs_script_do_unload,
      self, cancellable, callback, user_data);
  gum_script_task_run_in_js_thread (task,
      gum_qjs_backend_get_scheduler (self->backend));
  g_object_unref (task);
}

void
gum_qjs_script_unload_finish (GumQjsScript * self,
                              GAsyncResult * result)
{
  (void) self;
  gum_script_task_propagate_pointer (GUM_SCRIPT_TASK (result), NULL);
}

void
gum_qjs_script_unload_sync (GumQjsScript * self,
                            GCancellable * cancellable)
{
  GumScriptTask * task;

  task = gum_script_task_new ((GumScriptTaskFunc) gum_qjs_script_do_unload,
      self, cancellable, NULL, NULL);
  gum_script_task_run_in_js_thread_sync (task,
      gum_qjs_backend_get_scheduler (self->backend));
  gum_script_task_propagate_pointer (task, NULL);
  g_object_unref (task);
}

static void
gum_qjs_script_do_unload (GumScriptTask * task,
                          GumQjsScript * self,
                          gpointer task_data,
                          GCancellable * cancellable)
{
  GumScriptState state;

  (void) task_data;
  (void) cancellable;

  g_rec_mutex_lock (&self->interrupt_mutex);
  state = self->state;
  if (state == GUM_SCRIPT_STATE_LOADED)
  {
    self->state = GUM_SCRIPT_STATE_UNLOADING;
    g_atomic_int_set (&self->interrupt_state, GUM_INTERRUPT_NONE);
  }
  g_rec_mutex_unlock (&self->interrupt_mutex);

  if (state == GUM_SCRIPT_STATE_UNLOADED)
  {
    gum_script_task_return_pointer (task, NULL, NULL);
    return;
  }

  if (state == GUM_SCRIPT_STATE_UNLOADING)
  {
    /* Wait for an in-flight unload (e.g. triggered by terminate()) to finish. */
    gum_qjs_script_once_unloaded (self,
        (GumUnloadNotifyFunc) gum_qjs_script_complete_unload_task,
        g_object_ref (task), g_object_unref);
    return;
  }

  if (state != GUM_SCRIPT_STATE_LOADED)
    goto invalid_operation;

  gum_qjs_script_once_unloaded (self,
      (GumUnloadNotifyFunc) gum_qjs_script_complete_unload_task,
      g_object_ref (task), g_object_unref);

  gum_qjs_script_try_unload (self);

  return;

invalid_operation:
  {
    gum_script_task_return_error (task,
        g_error_new_literal (
          GUM_ERROR,
          GUM_ERROR_NOT_SUPPORTED,
          "Invalid operation"));
  }
}

static void
gum_qjs_script_complete_unload_task (GumQjsScript * self,
                                     GumScriptTask * task)
{
  (void) self;
  gum_script_task_return_pointer (task, NULL, NULL);
}

static void
gum_qjs_script_try_unload (GumQjsScript * self)
{
  GumQuickScope scope;
  gboolean success;

  g_assert (self->state == GUM_SCRIPT_STATE_UNLOADING);

  _gum_quick_scope_enter (&scope, &self->core);

  gum_qjs_script_emit_context_flushing (self);

  _gum_quick_dbus_flush (&self->dbus);
  _gum_quick_subprocess_flush (&self->subprocess);
  _gum_quick_file_monitor_flush (&self->file_monitor);
  _gum_quick_glib_flush (&self->glib);
  _gum_quick_file_flush (&self->file);
  _gum_quick_socket_flush (&self->socket);
  _gum_quick_stream_flush (&self->stream);
  success = _gum_quick_core_flush (&self->core,
      (GumQuickFlushNotify) gum_qjs_script_try_unload,
      g_object_ref (self), g_object_unref);

  _gum_quick_scope_leave (&scope);

  if (success)
  {
    gum_qjs_script_destroy_context (self);

    g_rec_mutex_lock (&self->interrupt_mutex);
    self->state = GUM_SCRIPT_STATE_UNLOADED;
    g_rec_mutex_unlock (&self->interrupt_mutex);

    while (self->on_unload != NULL)
    {
      GSList * link = self->on_unload;
      GumUnloadNotifyCallback * callback = link->data;

      callback->func (self, callback->data);
      if (callback->data_destroy != NULL)
        callback->data_destroy (callback->data);
      g_slice_free (GumUnloadNotifyCallback, callback);

      self->on_unload = g_slist_delete_link (self->on_unload, link);
    }
  }
}

static void
gum_qjs_script_once_unloaded (GumQjsScript * self,
                              GumUnloadNotifyFunc func,
                              gpointer data,
                              GDestroyNotify data_destroy)
{
  GumUnloadNotifyCallback * callback;

  callback = g_slice_new (GumUnloadNotifyCallback);
  callback->func = func;
  callback->data = data;
  callback->data_destroy = data_destroy;

  self->on_unload = g_slist_append (self->on_unload, callback);
}

static void
gum_qjs_script_set_interrupt_forever (GumQjsScript * self)
{
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_FOREVER;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

void
gum_qjs_script_interrupt (GumQjsScript * self)
{
  gint old_val, new_val;

  /* Single-word atomic CAS: sets ONCE only while executing bit is held. */
  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    if ((old_val & GUM_INTERRUPT_EXECUTING) == 0 ||
        (old_val & GUM_INTERRUPT_STATE_MASK) != GUM_INTERRUPT_NONE)
      return;
    new_val = (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_ONCE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

void
gum_qjs_script_terminate (GumQjsScript * self)
{
  gum_qjs_script_set_interrupt_forever (self);

  g_rec_mutex_lock (&self->interrupt_mutex);
  if (self->state == GUM_SCRIPT_STATE_LOADED)
    gum_qjs_script_unload (self, NULL, NULL, NULL);
  g_rec_mutex_unlock (&self->interrupt_mutex);
}

void
_gum_quick_script_on_scope_entered (GumQuickCore * core)
{
  GumQjsScript * self = core->script;
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val | GUM_INTERRUPT_EXECUTING;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

void
_gum_quick_script_on_scope_left (GumQuickCore * core)
{
  GumQjsScript * self = core->script;
  gint old_val, new_val;

  do
  {
    old_val = g_atomic_int_get (&self->interrupt_state);
    new_val = old_val & ~GUM_INTERRUPT_EXECUTING;
    if ((new_val & GUM_INTERRUPT_STATE_MASK) == GUM_INTERRUPT_ONCE)
      new_val = (new_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE;
  }
  while (!g_atomic_int_compare_and_exchange (&self->interrupt_state,
      old_val, new_val));
}

static int
gum_qjs_script_interrupt_handler (JSRuntime * runtime,
                                  void * opaque)
{
  GumQjsScript * script = opaque;
  gint old_val;

  (void) runtime;

  do
  {
    gint kind;

    old_val = g_atomic_int_get (&script->interrupt_state);
    kind = old_val & GUM_INTERRUPT_STATE_MASK;
    if (kind == GUM_INTERRUPT_NONE)
      return 0;
    if (kind == GUM_INTERRUPT_FOREVER)
      return 1;
  }
  while (!g_atomic_int_compare_and_exchange (&script->interrupt_state,
      old_val, (old_val & ~GUM_INTERRUPT_STATE_MASK) | GUM_INTERRUPT_NONE));

  return 1;
}

static void
gum_qjs_register_interrupt_handler (GumQjsScript * script)
{
  g_assert ((g_atomic_int_get (&script->interrupt_state) &
      GUM_INTERRUPT_STATE_MASK) == GUM_INTERRUPT_NONE);

  JS_SetInterruptHandler (script->rt, gum_qjs_script_interrupt_handler,
      script);
}

static void
gum_qjs_remove_interrupt_handler (GumQjsScript * script)
{
  JS_SetInterruptHandler (script->rt, NULL, NULL);
}

GumQuickCore *
_gum_qjs_script_get_core (GumQjsScript * self)
{
  return &self->core;
}

gboolean
_gum_qjs_script_is_loaded (GumQjsScript * self)
{
  gboolean loaded;

  g_rec_mutex_lock (&self->interrupt_mutex);
  loaded = self->state == GUM_SCRIPT_STATE_LOADED && self->ctx != NULL;
  g_rec_mutex_unlock (&self->interrupt_mutex);

  return loaded;
}

static GumLogHandlerBox *
gum_log_handler_box_ref (GumLogHandlerBox * box)
{
  if (box != NULL)
    g_atomic_int_inc (&box->ref_count);
  return box;
}

static void
gum_log_handler_box_unref (GumLogHandlerBox * box)
{
  if (box == NULL || !g_atomic_int_dec_and_test (&box->ref_count))
    return;
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_slice_free (GumLogHandlerBox, box);
}

static GumErrorHandlerBox *
gum_error_handler_box_ref (GumErrorHandlerBox * box)
{
  if (box != NULL)
    g_atomic_int_inc (&box->ref_count);
  return box;
}

static void
gum_error_handler_box_unref (GumErrorHandlerBox * box)
{
  if (box == NULL || !g_atomic_int_dec_and_test (&box->ref_count))
    return;
  if (box->destroy != NULL)
    box->destroy (box->data);
  g_slice_free (GumErrorHandlerBox, box);
}

void
gum_qjs_script_set_log_handler (GumQjsScript * self,
                                GumQjsLogHandler handler,
                                gpointer data,
                                GDestroyNotify data_destroy)
{
  GumLogHandlerBox * next = NULL;
  GumLogHandlerBox * prev;

  if (handler != NULL)
  {
    next = g_slice_new (GumLogHandlerBox);
    next->ref_count = 1;
    next->handler = handler;
    next->data = data;
    next->destroy = data_destroy;
  }
  else if (data_destroy != NULL)
  {
    data_destroy (data);
  }

  g_mutex_lock (&self->handler_mutex);
  prev = self->log_box;
  self->log_box = next;
  g_mutex_unlock (&self->handler_mutex);

  gum_log_handler_box_unref (prev);
}

void
gum_qjs_script_set_error_handler (GumQjsScript * self,
                                  GumQjsErrorHandler handler,
                                  gpointer data,
                                  GDestroyNotify data_destroy)
{
  GumErrorHandlerBox * next = NULL;
  GumErrorHandlerBox * prev;

  if (handler != NULL)
  {
    next = g_slice_new (GumErrorHandlerBox);
    next->ref_count = 1;
    next->handler = handler;
    next->data = data;
    next->destroy = data_destroy;
  }
  else if (data_destroy != NULL)
  {
    data_destroy (data);
  }

  g_mutex_lock (&self->handler_mutex);
  prev = self->error_box;
  self->error_box = next;
  g_mutex_unlock (&self->handler_mutex);

  gum_error_handler_box_unref (prev);
}

void
gum_qjs_script_set_args (GumQjsScript * self,
                         gint argc,
                         const gchar * const * argv)
{
  gchar ** copy = NULL;

  if (argv != NULL)
  {
    if (argc < 0)
    {
      copy = g_strdupv ((gchar **) argv);
    }
    else if (argc > 0)
    {
      copy = g_new0 (gchar *, (gsize) argc + 1);
      for (gint i = 0; i < argc; i++)
        copy[i] = g_strdup (argv[i] != NULL ? argv[i] : "");
    }
  }

  g_mutex_lock (&self->process_mutex);
  g_strfreev (self->script_args);
  self->script_args = copy;
  g_mutex_unlock (&self->process_mutex);
}

gchar **
gum_qjs_script_dup_args (GumQjsScript * self)
{
  gchar ** copy;

  g_mutex_lock (&self->process_mutex);
  copy = (self->script_args != NULL) ? g_strdupv (self->script_args) : NULL;
  g_mutex_unlock (&self->process_mutex);

  return copy;
}

void
gum_qjs_script_set_script_path (GumQjsScript * self,
                                const gchar * path)
{
  gchar * copy = g_strdup (path);

  g_mutex_lock (&self->process_mutex);
  g_free (self->script_path);
  self->script_path = copy;
  g_mutex_unlock (&self->process_mutex);
}

gchar *
gum_qjs_script_dup_script_path (GumQjsScript * self)
{
  gchar * copy;

  g_mutex_lock (&self->process_mutex);
  copy = g_strdup (self->script_path);
  g_mutex_unlock (&self->process_mutex);

  return copy;
}

void
gum_qjs_script_set_exit_notify (GumQjsScript * self,
                                GumQjsExitNotify notify,
                                gpointer user_data)
{
  g_mutex_lock (&self->process_mutex);
  self->exit_notify = notify;
  self->exit_notify_data = user_data;
  g_mutex_unlock (&self->process_mutex);
}

void
gum_qjs_script_set_exit_code (GumQjsScript * self,
                              gint code)
{
  g_atomic_int_set (&self->exit_code, code);
}

gint
gum_qjs_script_get_exit_code (GumQjsScript * self,
                              gboolean * out_has_exited)
{
  if (out_has_exited != NULL)
    *out_has_exited = g_atomic_int_get (&self->exit_requested);
  return g_atomic_int_get (&self->exit_code);
}

void
gum_qjs_script_request_exit (GumQjsScript * self,
                             gint code)
{
  GumQjsExitNotify notify;
  gpointer ud;

  g_atomic_int_set (&self->exit_code, code);
  g_atomic_int_set (&self->exit_requested, TRUE);
  gum_qjs_script_set_interrupt_forever (self);

  g_mutex_lock (&self->process_mutex);
  notify = self->exit_notify;
  ud = self->exit_notify_data;
  g_mutex_unlock (&self->process_mutex);

  if (notify != NULL)
    notify (code, ud);
}

gboolean
gum_qjs_script_is_exit_requested (GumQjsScript * self)
{
  return self != NULL && g_atomic_int_get (&self->exit_requested);
}

static void
gum_qjs_script_emit_log (GumQjsLogLevel level,
                         const gchar * text,
                         gpointer user_data)
{
  GumQjsScript * self = user_data;
  GumScriptScheduler * sched = gum_qjs_backend_get_scheduler (self->backend);

  if (!gum_script_scheduler_is_background_thread_enabled (sched))
  {
    GumLogHandlerBox * box;

    g_mutex_lock (&self->handler_mutex);
    box = gum_log_handler_box_ref (self->log_box);
    g_mutex_unlock (&self->handler_mutex);

    if (box != NULL)
    {
      box->handler (level, text, box->data);
      gum_log_handler_box_unref (box);
    }
    return;
  }

  GumLogDispatch * d = g_slice_new (GumLogDispatch);
  d->script = g_object_ref (self);
  d->level = level;
  d->text = g_strdup (text);

  GSource * source = g_idle_source_new ();
  g_source_set_callback (source, (GSourceFunc) gum_qjs_script_do_emit_log,
      d, (GDestroyNotify) gum_qjs_log_dispatch_free);
  g_source_attach (source, self->main_context);
  g_source_unref (source);
}

static gboolean
gum_qjs_script_do_emit_log (GumLogDispatch * d)
{
  GumQjsScript * self = d->script;
  GumLogHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_log_handler_box_ref (self->log_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    box->handler (d->level, d->text, box->data);
    gum_log_handler_box_unref (box);
  }

  return FALSE;
}

static void
gum_qjs_log_dispatch_free (GumLogDispatch * d)
{
  g_free (d->text);
  g_object_unref (d->script);
  g_slice_free (GumLogDispatch, d);
}

static void
gum_qjs_script_emit_error (const GumQjsErrorInfo * info,
                           gpointer user_data)
{
  GumQjsScript * self = user_data;
  GumScriptScheduler * sched = gum_qjs_backend_get_scheduler (self->backend);

  if (!gum_script_scheduler_is_background_thread_enabled (sched))
  {
    GumErrorHandlerBox * box;

    g_mutex_lock (&self->handler_mutex);
    box = gum_error_handler_box_ref (self->error_box);
    g_mutex_unlock (&self->handler_mutex);

    if (box != NULL)
    {
      box->handler (info, box->data);
      gum_error_handler_box_unref (box);
    }
    return;
  }

  GumErrorDispatch * d = g_slice_new (GumErrorDispatch);
  d->script = g_object_ref (self);
  d->message = g_strdup (info->message);
  d->stack = g_strdup (info->stack);
  d->file_name = g_strdup (info->file_name);
  d->line_number = info->line_number;
  d->column_number = info->column_number;

  GSource * source = g_idle_source_new ();
  g_source_set_callback (source, (GSourceFunc) gum_qjs_script_do_emit_error,
      d, (GDestroyNotify) gum_qjs_error_dispatch_free);
  g_source_attach (source, self->main_context);
  g_source_unref (source);
}

static gboolean
gum_qjs_script_do_emit_error (GumErrorDispatch * d)
{
  GumQjsScript * self = d->script;
  GumErrorHandlerBox * box;

  g_mutex_lock (&self->handler_mutex);
  box = gum_error_handler_box_ref (self->error_box);
  g_mutex_unlock (&self->handler_mutex);

  if (box != NULL)
  {
    GumQjsErrorInfo info = {
      .message = d->message,
      .stack = d->stack,
      .file_name = d->file_name,
      .line_number = d->line_number,
      .column_number = d->column_number,
    };
    box->handler (&info, box->data);
    gum_error_handler_box_unref (box);
  }

  return FALSE;
}

static void
gum_qjs_error_dispatch_free (GumErrorDispatch * d)
{
  g_free (d->message);
  g_free (d->stack);
  g_free (d->file_name);
  g_object_unref (d->script);
  g_slice_free (GumErrorDispatch, d);
}

JSValue
_gum_quick_script_rethrow_parse_error_with_decorations (GumQjsScript * self,
                                                        JSContext * ctx,
                                                        const gchar * name)
{
  JSValue exception_val, message_val, line_val;
  const char * message;
  uint32_t line;

  exception_val = JS_GetException (ctx);
  message_val = JS_GetPropertyStr (ctx, exception_val, "message");
  line_val = JS_GetPropertyStr (ctx, exception_val, "lineNumber");

  message = JS_ToCString (ctx, message_val);
  JS_ToUint32 (ctx, &line, line_val);

  _gum_quick_throw (self->ctx, "could not parse '%s' line %u: %s",
      name, line, message);

  JS_FreeCString (ctx, message);
  JS_FreeValue (ctx, line_val);
  JS_FreeValue (ctx, message_val);
  JS_FreeValue (ctx, exception_val);

  return JS_EXCEPTION;
}
