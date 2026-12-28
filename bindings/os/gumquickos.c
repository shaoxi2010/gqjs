/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — OS-specific bindings coordinator (Os.Unix)
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickos.h"

void
_gum_quick_os_init (GumQuickOs * self,
                    JSValue ns,
                    GumQuickStream * stream,
                    GumQuickSocket * socket,
                    GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue os_obj;

  self->core = core;
  self->socket = socket;
  _gum_quick_core_store_module_data (core, "os", self);
  _gum_quick_object_manager_init (&self->objects, self, core);

  os_obj = JS_NewObject (ctx);
#ifdef G_OS_UNIX
  _gum_quick_unix_init (self, os_obj, stream, socket, core);
#else
  (void) stream;
  (void) socket;
#endif
  JS_DefinePropertyValueStr (ctx, ns, "Os", os_obj, JS_PROP_C_W_E);
}

void
_gum_quick_os_flush (GumQuickOs * self)
{
  _gum_quick_unix_signal_flush (self);
  _gum_quick_object_manager_flush (&self->objects);
}

void
_gum_quick_os_dispose (GumQuickOs * self)
{
  _gum_quick_unix_signal_flush (self);
  _gum_quick_object_manager_free (&self->objects);
  if (self->socket != NULL)
  {
    _gum_quick_socket_set_unix_ops (self->socket, NULL);
    self->socket = NULL;
  }
}

void
_gum_quick_os_finalize (GumQuickOs * self)
{
  _gum_quick_unix_signal_finalize (self);
}

gboolean
_gum_quick_os_has_pending_activity (GumQuickOs * self)
{
  return _gum_quick_unix_signal_has_pending_activity (self);
}

gboolean
_gum_quick_os_has_signal_handler (GumQuickOs * self,
                                  gint signum,
                                  guint * out_dispatch_count)
{
  return _gum_quick_unix_signal_has_handler (self, signum, out_dispatch_count);
}

gint
_gum_quick_os_signal_slot_index (gint signum)
{
  return _gum_quick_unix_signal_slot_index (signum);
}

void
_gum_quick_os_set_external_signal (GumQuickOs * self,
                                   gint signum,
                                   gboolean external)
{
  _gum_quick_unix_signal_set_external (self, signum, external);
}

void
_gum_quick_os_sync_signal_source (GumQuickOs * self,
                                  gint signum)
{
  _gum_quick_unix_signal_sync_source (self, signum);
}

gboolean
_gum_quick_os_dispatch_signal (GumQuickOs * self,
                               gint signum)
{
  return _gum_quick_unix_signal_dispatch (self, signum);
}
