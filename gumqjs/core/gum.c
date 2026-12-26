/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gum.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
# include <sys/syscall.h>
#endif

struct _GumModule
{
  GObject parent;

  gchar * name;
  gchar * path;
  gpointer handle;
  gboolean owns_handle;
};

G_DEFINE_TYPE (GumModule, gum_module, G_TYPE_OBJECT)

static GMutex g_init_mutex;
static gboolean g_gum_initialized = FALSE;
static gboolean g_atexit_registered = FALSE;
static GPtrArray * g_early_destructors = NULL;
static GPtrArray * g_destructors = NULL;

static void
gum_module_finalize (GObject * object)
{
  GumModule * self = GUM_MODULE (object);

  if (self->owns_handle && self->handle != NULL)
    dlclose (self->handle);

  g_free (self->name);
  g_free (self->path);

  G_OBJECT_CLASS (gum_module_parent_class)->finalize (object);
}

static void
gum_module_class_init (GumModuleClass * klass)
{
  G_OBJECT_CLASS (klass)->finalize = gum_module_finalize;
}

static void
gum_module_init (GumModule * self)
{
  (void) self;
}

static GumModule *
gum_module_new_internal (const gchar * path,
                         gpointer handle,
                         gboolean owns_handle)
{
  GumModule * m = g_object_new (GUM_TYPE_MODULE, NULL);
  m->path = g_strdup (path ? path : "");
  m->name = (path != NULL && path[0] != '\0')
      ? g_path_get_basename (path)
      : g_strdup ("");
  m->handle = handle;
  m->owns_handle = owns_handle;
  return m;
}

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

GumModule *
gum_module_load (const gchar * module_name,
                 GError ** error)
{
  /* RTLD_NODELETE keeps mapped code valid if JS GC collects a Module wrapper while NativeFunctions remain live. */
  int flags = RTLD_LAZY | RTLD_LOCAL
#ifdef RTLD_NODELETE
      | RTLD_NODELETE
#endif
      ;
  void * handle = dlopen (module_name, flags);
  if (handle == NULL)
  {
    const char * err = dlerror ();
    g_set_error (error, GUM_ERROR, GUM_ERROR_NOT_FOUND,
        "%s", err != NULL ? err : "Unable to load module");
    return NULL;
  }
  return gum_module_new_internal (module_name, handle, TRUE);
}

GumAddress
gum_module_find_global_export_by_name (const gchar * symbol_name)
{
  if (symbol_name == NULL)
    return 0;
  return GUM_ADDRESS (dlsym (RTLD_DEFAULT, symbol_name));
}

const gchar *
gum_module_get_name (GumModule * self)
{
  return self->name;
}

const gchar *
gum_module_get_path (GumModule * self)
{
  return self->path;
}

GumAddress
gum_module_find_export_by_name (GumModule * self,
                                const gchar * symbol_name)
{
  if (symbol_name == NULL)
    return 0;
  return GUM_ADDRESS (
      dlsym (self->handle != NULL ? self->handle : RTLD_DEFAULT, symbol_name));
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

gint
gum_thread_get_system_error (void)
{
  return errno;
}

void
gum_thread_set_system_error (gint value)
{
  errno = value;
}
