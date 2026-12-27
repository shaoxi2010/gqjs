/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickobject.h"

#include "gumquickmacros.h"

typedef struct _GumQuickTryScheduleIfIdleOperation
    GumQuickTryScheduleIfIdleOperation;

struct _GumQuickTryScheduleIfIdleOperation
{
  GumQuickObjectOperation parent;
  GumQuickObjectOperation * blocked_operation;
};

static void gum_quick_object_free (GumQuickObject * self);

static void gum_quick_object_operation_free (GumQuickObjectOperation * self);
static void gum_quick_object_operation_try_schedule_when_idle (
    GumQuickObjectOperation * self);
static void gum_quick_try_schedule_if_idle_operation_perform (
    GumQuickTryScheduleIfIdleOperation * self);

static void gum_quick_module_operation_free (GumQuickModuleOperation * self);

static void
gum_quick_cancel_propagate (GCancellable * source,
                            gpointer user_data)
{
  (void) source;
  g_cancellable_cancel (G_CANCELLABLE (user_data));
}

static void
gum_quick_cancel_link_init (GumQuickCancelLink * link,
                            GCancellable * parent)
{
  link->op_cancellable = g_object_ref (parent);
  link->parent_cancellable = NULL;
  link->user_cancellable = NULL;
  link->parent_handler_id = 0;
  link->user_handler_id = 0;
}

static void
gum_quick_cancel_link_attach (GumQuickCancelLink * link,
                              GCancellable * user)
{
  GCancellable * parent;
  GCancellable * child;

  if (user == NULL)
    return;

  g_return_if_fail (link->parent_cancellable == NULL);

  parent = link->op_cancellable;
  child = g_cancellable_new ();

  link->parent_cancellable = parent;
  link->user_cancellable = g_object_ref (user);
  link->op_cancellable = child;

  link->parent_handler_id = g_cancellable_connect (parent,
      G_CALLBACK (gum_quick_cancel_propagate), g_object_ref (child),
      g_object_unref);
  link->user_handler_id = g_cancellable_connect (user,
      G_CALLBACK (gum_quick_cancel_propagate), g_object_ref (child),
      g_object_unref);
}

static void
gum_quick_cancel_link_clear (GumQuickCancelLink * link)
{
  if (link->parent_handler_id != 0)
  {
    g_cancellable_disconnect (link->parent_cancellable,
        link->parent_handler_id);
    link->parent_handler_id = 0;
  }
  if (link->user_handler_id != 0)
  {
    g_cancellable_disconnect (link->user_cancellable, link->user_handler_id);
    link->user_handler_id = 0;
  }
  g_clear_object (&link->parent_cancellable);
  g_clear_object (&link->user_cancellable);
  g_clear_object (&link->op_cancellable);
}

void
_gum_quick_object_manager_init (GumQuickObjectManager * self,
                                gpointer module,
                                GumQuickCore * core)
{
  self->module = module;
  self->core = core;
  self->object_by_handle = g_hash_table_new (NULL, NULL);
  self->cancellable = g_cancellable_new ();
  self->handle_destroy = g_object_unref;
}

void
_gum_quick_object_manager_flush (GumQuickObjectManager * self)
{
  GPtrArray * cancellables;
  GHashTableIter iter;
  GumQuickObject * object;

  cancellables = g_ptr_array_new_full (
      g_hash_table_size (self->object_by_handle), g_object_unref);
  g_hash_table_iter_init (&iter, self->object_by_handle);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &object))
  {
    g_ptr_array_add (cancellables, g_object_ref (object->cancellable));
  }
  for (guint i = 0; i < cancellables->len; i++)
    g_cancellable_cancel (g_ptr_array_index (cancellables, i));
  g_ptr_array_unref (cancellables);

  g_cancellable_cancel (self->cancellable);
}

void
_gum_quick_object_manager_free (GumQuickObjectManager * self)
{
  GHashTableIter iter;
  GumQuickObject * object;

  if (self->object_by_handle != NULL)
  {
    g_hash_table_iter_init (&iter, self->object_by_handle);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &object))
    {
      object->manager = NULL;
    }
    g_hash_table_remove_all (self->object_by_handle);
  }

  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->object_by_handle, g_hash_table_unref);
}

gpointer
_gum_quick_object_manager_add (GumQuickObjectManager * self,
                               JSContext * ctx,
                               JSValue wrapper,
                               gpointer handle)
{
  GumQuickCore * core = self->core;
  GumQuickObject * object;

  (void) ctx;
  g_assert (!g_hash_table_contains (self->object_by_handle, handle));

  object = g_slice_new (GumQuickObject);
  object->wrapper = wrapper;
  object->handle = handle;
  object->cancellable = g_cancellable_new ();
  object->handle_destroy = self->handle_destroy;

  object->core = core;

  object->manager = self;
  object->num_active_operations = 0;
  object->pending_operations = g_queue_new ();

  g_hash_table_insert (self->object_by_handle, handle, object);

  JS_SetOpaque (wrapper, object);

  return object;
}

void
_gum_quick_object_finalize (JSRuntime * rt,
                            JSValue val)
{
  GumQuickObject * object = JS_GetOpaque (val, JS_GetClassID (val));

  (void) rt;
  if (object != NULL)
    gum_quick_object_free (object);
}

gpointer
_gum_quick_object_manager_lookup (GumQuickObjectManager * self,
                                  gpointer handle)
{
  return g_hash_table_lookup (self->object_by_handle, handle);
}

static void
gum_quick_object_free (GumQuickObject * self)
{
  if (self->manager != NULL)
    g_hash_table_remove (self->manager->object_by_handle, self->handle);

  g_assert (self->num_active_operations == 0);
  g_assert (g_queue_is_empty (self->pending_operations));
  g_queue_free (self->pending_operations);

  g_object_unref (self->cancellable);
  if (self->handle_destroy != NULL)
    self->handle_destroy (self->handle);

  g_slice_free (GumQuickObject, self);
}

typedef struct _GumQuickOpDispatch GumQuickOpDispatch;

struct _GumQuickOpDispatch
{
  GMainContext * js_context;
  void (* perform) (gpointer op);
  gpointer op;
};

static gboolean
gum_quick_op_dispatch_invoke (GumQuickOpDispatch * d)
{
  g_main_context_push_thread_default (d->js_context);
  d->perform (d->op);
  g_main_context_pop_thread_default (d->js_context);
  return G_SOURCE_REMOVE;
}

static void
gum_quick_op_dispatch_free (GumQuickOpDispatch * d)
{
  g_main_context_unref (d->js_context);
  g_slice_free (GumQuickOpDispatch, d);
}

static void
gum_quick_dispatch_on_js_context (GMainContext * js_context,
                                  void (* perform) (gpointer op),
                                  gpointer op)
{
  if (g_main_context_is_owner (js_context))
  {
    g_main_context_push_thread_default (js_context);
    perform (op);
    g_main_context_pop_thread_default (js_context);
  }
  else
  {
    GumQuickOpDispatch * d = g_slice_new (GumQuickOpDispatch);
    GSource * source = g_idle_source_new ();

    d->js_context = g_main_context_ref (js_context);
    d->perform = perform;
    d->op = op;

    g_source_set_callback (source,
        (GSourceFunc) gum_quick_op_dispatch_invoke,
        d, (GDestroyNotify) gum_quick_op_dispatch_free);
    g_source_attach (source, js_context);
    g_source_unref (source);
  }
}

gpointer
_gum_quick_object_operation_alloc (gsize size,
                                   GumQuickObject * object,
                                   JSValue callback,
                                   GumQuickObjectOperationFunc perform,
                                   GumQuickObjectOperationFunc dispose)
{
  GumQuickCore * core = object->core;
  JSContext * ctx = core->ctx;
  GumQuickObjectOperation * op;

  op = g_slice_alloc (size);

  op->object = object;
  gum_quick_cancel_link_init (&op->cancel_link, object->cancellable);
  op->cancellable = op->cancel_link.op_cancellable;
  op->callback = JS_DupValue (ctx, callback);

  op->core = core;

  op->wrapper = JS_DupValue (ctx, object->wrapper);
  op->perform = perform;
  op->pending_dependencies = NULL;
  op->size = size;
  op->dispose = dispose;

  _gum_quick_core_pin (core);

  return op;
}

static void
gum_quick_object_operation_free (GumQuickObjectOperation * self)
{
  GumQuickObject * object = self->object;
  GumQuickCore * core = object->core;
  JSContext * ctx = core->ctx;
  GumQuickObjectOperation * next = NULL;
  GumQuickScope scope;

  g_assert (self->pending_dependencies == NULL);

  if (self->dispose != NULL)
    self->dispose (self);

  gum_quick_cancel_link_clear (&self->cancel_link);
  self->cancellable = NULL;

  _gum_quick_scope_enter (&scope, core);

  if (--object->num_active_operations == 0)
  {
    next = g_queue_pop_head (object->pending_operations);
    if (next != NULL)
      next->object->num_active_operations++;
  }

  JS_FreeValue (ctx, self->wrapper);
  JS_FreeValue (ctx, self->callback);

  _gum_quick_core_unpin (core);

  _gum_quick_scope_leave (&scope);

  g_slice_free1 (self->size, self);

  if (next != NULL)
  {
    gum_quick_dispatch_on_js_context (next->core->js_context,
        (void (*) (gpointer)) next->perform, next);
  }
}

void
_gum_quick_object_operation_set_cancellable (GumQuickObjectOperation * self,
                                             GCancellable * user_cancellable)
{
  gum_quick_cancel_link_attach (&self->cancel_link, user_cancellable);
  self->cancellable = self->cancel_link.op_cancellable;
}

void
_gum_quick_object_operation_schedule (gpointer self)
{
  GumQuickObjectOperation * op = self;

  op->object->num_active_operations++;
  gum_quick_dispatch_on_js_context (op->core->js_context,
      (void (*) (gpointer)) op->perform, op);
}

void
_gum_quick_object_operation_schedule_when_idle (gpointer self,
                                                GPtrArray * dependencies)
{
  GumQuickObjectOperation * op = self;

  if (dependencies != NULL)
  {
    guint i;

    for (i = 0; i != dependencies->len; i++)
    {
      GumQuickObject * dependency = g_ptr_array_index (dependencies, i);

      if (dependency->num_active_operations > 0)
      {
        GumQuickTryScheduleIfIdleOperation * try_schedule;

        try_schedule = _gum_quick_object_operation_new (
            GumQuickTryScheduleIfIdleOperation, dependency, JS_NULL,
            gum_quick_try_schedule_if_idle_operation_perform, NULL);
        try_schedule->blocked_operation = op;
        op->pending_dependencies =
            g_slist_prepend (op->pending_dependencies, try_schedule);
        _gum_quick_object_operation_schedule_when_idle (try_schedule, NULL);
      }
    }
  }

  gum_quick_object_operation_try_schedule_when_idle (op);
}

static void
gum_quick_object_operation_try_schedule_when_idle (
    GumQuickObjectOperation * self)
{
  GumQuickObject * object = self->object;

  if (self->pending_dependencies != NULL)
    return;

  if (object->num_active_operations == 0)
    _gum_quick_object_operation_schedule (self);
  else
    g_queue_push_tail (object->pending_operations, self);
}

static void
gum_quick_try_schedule_if_idle_operation_perform (
    GumQuickTryScheduleIfIdleOperation * self)
{
  GumQuickObjectOperation * op = GUM_QUICK_OBJECT_OPERATION (self);
  GumQuickObjectOperation * blocked = self->blocked_operation;
  GumQuickScope scope;

  _gum_quick_scope_enter (&scope, op->core);

  blocked->pending_dependencies =
      g_slist_remove (blocked->pending_dependencies, self);
  gum_quick_object_operation_try_schedule_when_idle (blocked);

  _gum_quick_scope_leave (&scope);

  _gum_quick_object_operation_finish (op);
}

void
_gum_quick_object_operation_finish (GumQuickObjectOperation * self)
{
  gum_quick_object_operation_free (self);
}

gpointer
_gum_quick_module_operation_alloc (gsize size,
                                   gpointer module,
                                   GumQuickObjectManager * manager,
                                   JSValue callback,
                                   GumQuickModuleOperationFunc perform,
                                   GumQuickModuleOperationFunc dispose)
{
  GumQuickCore * core = manager->core;
  GumQuickModuleOperation * op;

  op = g_slice_alloc (size);

  op->module = module;
  gum_quick_cancel_link_init (&op->cancel_link, manager->cancellable);
  op->cancellable = op->cancel_link.op_cancellable;
  op->callback = JS_DupValue (core->ctx, callback);

  op->core = core;

  op->perform = perform;
  op->size = size;
  op->dispose = dispose;

  _gum_quick_core_pin (core);

  return op;
}

static void
gum_quick_module_operation_free (GumQuickModuleOperation * self)
{
  GumQuickCore * core = self->core;
  GumQuickScope scope;

  if (self->dispose != NULL)
    self->dispose (self);

  gum_quick_cancel_link_clear (&self->cancel_link);
  self->cancellable = NULL;

  _gum_quick_scope_enter (&scope, core);

  JS_FreeValue (core->ctx, self->callback);
  _gum_quick_core_unpin (core);

  _gum_quick_scope_leave (&scope);

  g_slice_free1 (self->size, self);
}

void
_gum_quick_module_operation_set_cancellable (GumQuickModuleOperation * self,
                                             GCancellable * user_cancellable)
{
  gum_quick_cancel_link_attach (&self->cancel_link, user_cancellable);
  self->cancellable = self->cancel_link.op_cancellable;
}

void
_gum_quick_module_operation_schedule (gpointer self)
{
  GumQuickModuleOperation * op = self;

  gum_quick_dispatch_on_js_context (op->core->js_context,
      (void (*) (gpointer)) op->perform, op);
}

void
_gum_quick_module_operation_finish (GumQuickModuleOperation * self)
{
  gum_quick_module_operation_free (self);
}
