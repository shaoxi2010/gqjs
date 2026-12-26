/*
 * Copyright (C) 2015-2021 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumscriptscheduler.h"

struct _GumScriptScheduler
{
  GObject parent;

  gboolean disposed;

  GMutex mutex;
  gboolean enable_background_thread;
  GThread * js_thread;
  GMainLoop * js_loop;
  GMainContext * js_context;
  volatile gint start_request_seqno;

  GThreadPool * thread_pool;
};

struct _GumScriptJob
{
  GumScriptJobFunc func;
  gpointer data;
  GDestroyNotify data_destroy;

  GumScriptScheduler * scheduler;
  GMainContext * js_context;
};

static void gum_script_scheduler_dispose (GObject * obj);
static void gum_script_scheduler_finalize (GObject * obj);

static gboolean gum_script_scheduler_perform_js_job (
    GumScriptJob * job);
static void gum_script_scheduler_perform_pool_job (GumScriptJob * job,
    GumScriptScheduler * self);

typedef struct _GumJsLoopStartData GumJsLoopStartData;

struct _GumJsLoopStartData
{
  GumScriptScheduler * scheduler;
  GMainContext * js_context;
  GMainLoop * js_loop;
};

static gpointer gum_script_scheduler_run_js_loop (GumJsLoopStartData * data);

G_DEFINE_TYPE (GumScriptScheduler, gum_script_scheduler, G_TYPE_OBJECT)

static void
gum_script_scheduler_class_init (GumScriptSchedulerClass * klass)
{
  GObjectClass * object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = gum_script_scheduler_dispose;
  object_class->finalize = gum_script_scheduler_finalize;
}

static void
gum_script_scheduler_init (GumScriptScheduler * self)
{
  g_mutex_init (&self->mutex);
  self->enable_background_thread = TRUE;

  self->js_context = g_main_context_new ();
}

static void
gum_script_scheduler_dispose (GObject * obj)
{
  GumScriptScheduler * self = GUM_SCRIPT_SCHEDULER (obj);
  gboolean should_dispose = FALSE;

  g_mutex_lock (&self->mutex);
  if (!self->disposed)
  {
    self->disposed = TRUE;
    should_dispose = TRUE;
  }
  g_mutex_unlock (&self->mutex);

  if (should_dispose)
  {
    GThreadPool * pool;

    /* Stop JS thread first so no running JS job can push new thread-pool work. */
    gum_script_scheduler_stop (self);

    g_mutex_lock (&self->mutex);
    pool = g_steal_pointer (&self->thread_pool);
    g_mutex_unlock (&self->mutex);

    if (pool != NULL)
      g_thread_pool_free (pool, FALSE, TRUE);

    g_clear_pointer (&self->js_context, g_main_context_unref);
  }

  G_OBJECT_CLASS (gum_script_scheduler_parent_class)->dispose (obj);
}

static void
gum_script_scheduler_finalize (GObject * obj)
{
  GumScriptScheduler * self = GUM_SCRIPT_SCHEDULER (obj);

  g_mutex_clear (&self->mutex);

  G_OBJECT_CLASS (gum_script_scheduler_parent_class)->finalize (obj);
}

GumScriptScheduler *
gum_script_scheduler_new (void)
{
  return g_object_new (GUM_TYPE_SCRIPT_SCHEDULER, NULL);
}

GumScriptScheduler *
gum_script_scheduler_new_with_context (GMainContext * js_context)
{
  GumScriptScheduler * self;

  self = g_object_new (GUM_TYPE_SCRIPT_SCHEDULER, NULL);
  gum_script_scheduler_set_js_context (self, js_context);

  return self;
}

void
gum_script_scheduler_set_js_context (GumScriptScheduler * self,
                                     GMainContext * js_context)
{
  GMainContext * target;

  gum_script_scheduler_disable_background_thread (self);

  target = (js_context != NULL) ? js_context : g_main_context_default ();
  if (target == self->js_context)
    return;

  g_main_context_ref (target);
  g_clear_pointer (&self->js_context, g_main_context_unref);
  self->js_context = target;
}

void
gum_script_scheduler_enable_background_thread (GumScriptScheduler * self)
{
  self->enable_background_thread = TRUE;

  gum_script_scheduler_start (self);
}

void
gum_script_scheduler_disable_background_thread (GumScriptScheduler * self)
{
  gum_script_scheduler_stop (self);

  self->enable_background_thread = FALSE;
}

gboolean
gum_script_scheduler_is_background_thread_enabled (GumScriptScheduler * self)
{
  return self->enable_background_thread;
}

gboolean
gum_script_scheduler_is_js_thread (GumScriptScheduler * self)
{
  GThread * js_thread = g_atomic_pointer_get (&self->js_thread);

  if (js_thread != NULL)
    return g_thread_self () == js_thread;

  if (!self->enable_background_thread && self->js_context != NULL)
    return g_main_context_is_owner (self->js_context);

  return FALSE;
}

void
gum_script_scheduler_start (GumScriptScheduler * self)
{
  if (self->enable_background_thread &&
      g_atomic_pointer_get (&self->js_thread) == NULL &&
      g_atomic_int_add (&self->start_request_seqno, 1) == 0)
  {
    g_mutex_lock (&self->mutex);
    if (!self->disposed && self->js_thread == NULL)
    {
      GumJsLoopStartData * start_data = g_slice_new (GumJsLoopStartData);
      self->js_loop = g_main_loop_new (self->js_context, TRUE);
      start_data->scheduler = self;
      start_data->js_context = g_main_context_ref (self->js_context);
      start_data->js_loop = g_main_loop_ref (self->js_loop);
      g_atomic_pointer_set (&self->js_thread,
          g_thread_new ("gum-js-loop",
              (GThreadFunc) gum_script_scheduler_run_js_loop, start_data));
    }
    g_mutex_unlock (&self->mutex);
  }
}

void
gum_script_scheduler_stop (GumScriptScheduler * self)
{
  GThread * js_thread;
  GMainLoop * loop;

  g_mutex_lock (&self->mutex);
  js_thread = g_atomic_pointer_get (&self->js_thread);
  if (js_thread == NULL)
  {
    g_mutex_unlock (&self->mutex);
    return;
  }
  loop = g_steal_pointer (&self->js_loop);
  g_atomic_pointer_set (&self->js_thread, NULL);
  g_mutex_unlock (&self->mutex);

  if (g_thread_self () == js_thread)
  {
    /* Avoid EDEADLK self-join when dispose runs on the JS thread itself */
    g_main_loop_quit (loop);
    g_main_loop_unref (loop);
    g_thread_unref (js_thread);
  }
  else
  {
    gum_script_scheduler_push_job_on_js_thread (self, G_PRIORITY_LOW,
        (GumScriptJobFunc) g_main_loop_quit, g_main_loop_ref (loop),
        (GDestroyNotify) g_main_loop_unref);
    g_thread_join (js_thread);
    g_main_loop_unref (loop);
  }

  g_atomic_int_set (&self->start_request_seqno, 0);
}

GMainContext *
gum_script_scheduler_get_js_context (GumScriptScheduler * self)
{
  return self->js_context;
}

void
gum_script_scheduler_push_job_on_js_thread (GumScriptScheduler * self,
                                            gint priority,
                                            GumScriptJobFunc func,
                                            gpointer data,
                                            GDestroyNotify data_destroy)
{
  GumScriptJob * job;
  GSource * source;

  job = gum_script_job_new (self, func, data, data_destroy);

  source = g_idle_source_new ();
  g_source_set_priority (source, priority);
  g_source_set_callback (source,
      (GSourceFunc) gum_script_scheduler_perform_js_job,
      job,
      (GDestroyNotify) gum_script_job_free);
  g_source_attach (source, self->js_context);
  g_source_unref (source);

  gum_script_scheduler_start (self);
}

void
gum_script_scheduler_push_job_on_thread_pool (GumScriptScheduler * self,
                                              GumScriptJobFunc func,
                                              gpointer data,
                                              GDestroyNotify data_destroy)
{
  g_mutex_lock (&self->mutex);
  if (self->disposed)
  {
    g_mutex_unlock (&self->mutex);
    if (data_destroy != NULL)
      data_destroy (data);
    return;
  }

  if (self->thread_pool == NULL)
  {
    self->thread_pool = g_thread_pool_new (
        (GFunc) gum_script_scheduler_perform_pool_job,
        self,
        4,
        FALSE,
        NULL);
  }
  g_thread_pool_push (self->thread_pool,
      gum_script_job_new (self, func, data, data_destroy),
      NULL);
  g_mutex_unlock (&self->mutex);
}

static gboolean
gum_script_scheduler_perform_js_job (GumScriptJob * job)
{
  GMainContext * js_context = job->js_context;

  /* Bind thread-default context so GIO async ops land on custom embedder loops. */
  g_main_context_push_thread_default (js_context);
  job->func (job->data);
  g_main_context_pop_thread_default (js_context);

  return FALSE;
}

static void
gum_script_scheduler_perform_pool_job (GumScriptJob * job,
                                       GumScriptScheduler * self)
{
  job->func (job->data);

  gum_script_job_free (job);
}

static gpointer
gum_script_scheduler_run_js_loop (GumJsLoopStartData * data)
{
  GumScriptScheduler * self = data->scheduler;
  GMainContext * ctx = data->js_context;
  GMainLoop * loop = data->js_loop;

  g_slice_free (GumJsLoopStartData, data);

  /* Publication barrier: wait until start() releases mutex after setting js_thread. */
  g_mutex_lock (&self->mutex);
  g_mutex_unlock (&self->mutex);

  g_main_context_push_thread_default (ctx);
  g_main_loop_run (loop);
  g_main_context_pop_thread_default (ctx);

  g_main_loop_unref (loop);
  g_main_context_unref (ctx);

  return NULL;
}

GumScriptJob *
gum_script_job_new (GumScriptScheduler * scheduler,
                    GumScriptJobFunc func,
                    gpointer data,
                    GDestroyNotify data_destroy)
{
  GumScriptJob * job;

  job = g_slice_new (GumScriptJob);
  job->func = func;
  job->data = data;
  job->data_destroy = data_destroy;

  job->scheduler = scheduler;
  job->js_context = g_main_context_ref (scheduler->js_context);

  return job;
}

void
gum_script_job_free (GumScriptJob * job)
{
  if (job->data_destroy != NULL)
    job->data_destroy (job->data);

  g_clear_pointer (&job->js_context, g_main_context_unref);
  g_slice_free (GumScriptJob, job);
}

void
gum_script_job_start_on_js_thread (GumScriptJob * job)
{
  GMainContext * js_context = job->js_context;

  if (g_main_context_is_owner (js_context))
  {
    g_main_context_push_thread_default (js_context);
    job->func (job->data);
    g_main_context_pop_thread_default (js_context);
  }
  else
  {
    GSource * source;

    source = g_idle_source_new ();
    g_source_set_callback (source,
        (GSourceFunc) gum_script_scheduler_perform_js_job,
        job,
        NULL);
    g_source_attach (source, js_context);
    g_source_unref (source);

    gum_script_scheduler_start (job->scheduler);
  }
}
