/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gum.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef __linux__
# include <sys/syscall.h>
#endif

static GMutex g_init_mutex;
static gboolean g_gum_initialized = FALSE;
static gboolean g_atexit_registered = FALSE;
static GPtrArray * g_early_destructors = NULL;
static GPtrArray * g_destructors = NULL;

GQuark
gum_error_quark (void)
{
  return g_quark_from_static_string ("gum-error-quark");
}

void
gum_panic (const gchar * format, ...)
{
  va_list args;
  va_start (args, format);
  vfprintf (stderr, format, args);
  fputc ('\n', stderr);
  va_end (args);
  abort ();
}

static void
run_destructor_array (GPtrArray ** arr)
{
  if (*arr == NULL)
    return;
  GPtrArray * list = g_steal_pointer (arr);
  for (gint i = (gint) list->len - 1; i >= 0; i--)
  {
    GumDestructorFunc fn = (GumDestructorFunc) g_ptr_array_index (list, i);
    if (fn != NULL)
      fn ();
  }
  g_ptr_array_unref (list);
}

void
gum_init_embedded (void)
{
  g_mutex_lock (&g_init_mutex);
  if (!g_gum_initialized)
  {
    g_gum_initialized = TRUE;
    g_early_destructors = g_ptr_array_new ();
    g_destructors = g_ptr_array_new ();
    if (!g_atexit_registered)
    {
      g_atexit_registered = TRUE;
      atexit (gum_deinit_embedded);
    }
  }
  g_mutex_unlock (&g_init_mutex);
}

void
gum_deinit_embedded (void)
{
  g_mutex_lock (&g_init_mutex);
  if (!g_gum_initialized)
  {
    g_mutex_unlock (&g_init_mutex);
    return;
  }
  g_gum_initialized = FALSE;
  GPtrArray * early = g_steal_pointer (&g_early_destructors);
  GPtrArray * late = g_steal_pointer (&g_destructors);
  g_mutex_unlock (&g_init_mutex);

  run_destructor_array (&early);
  run_destructor_array (&late);
}

void
_gum_register_early_destructor (GumDestructorFunc destructor)
{
  g_mutex_lock (&g_init_mutex);
  if (g_early_destructors != NULL)
    g_ptr_array_add (g_early_destructors, (gpointer) destructor);
  g_mutex_unlock (&g_init_mutex);
}

void
_gum_register_destructor (GumDestructorFunc destructor)
{
  g_mutex_lock (&g_init_mutex);
  if (g_destructors != NULL)
    g_ptr_array_add (g_destructors, (gpointer) destructor);
  g_mutex_unlock (&g_init_mutex);
}

guint
gum_process_get_id (void)
{
  return (guint) getpid ();
}

GumThreadId
gum_process_get_current_thread_id (void)
{
#ifdef __linux__
  return (GumThreadId) syscall (SYS_gettid);
#else
  return (GumThreadId) (gsize) g_thread_self ();
#endif
}
