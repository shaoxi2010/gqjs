/*
 * Copyright (C) 2020 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_STREAM_H__
#define __GUM_QUICK_STREAM_H__

#include "gumquickasync.h"

G_BEGIN_DECLS

typedef struct _GumQuickStream GumQuickStream;

struct _GumQuickStream
{
  GumQuickCore * core;

  JSClassID io_stream_class;
  JSValue io_stream_proto;
  JSClassID input_stream_class;
  JSValue input_stream_proto;
  JSClassID output_stream_class;
  JSValue output_stream_proto;
  JSAtom cached_input_atom;
  JSAtom cached_output_atom;
};

G_GNUC_INTERNAL void _gum_quick_stream_init (GumQuickStream * self,
    JSValue ns, GumQuickCore * core);
G_GNUC_INTERNAL void _gum_quick_stream_flush (GumQuickStream * self);
G_GNUC_INTERNAL void _gum_quick_stream_dispose (GumQuickStream * self);
G_GNUC_INTERNAL void _gum_quick_stream_finalize (GumQuickStream * self);

G_GNUC_INTERNAL JSValue _gum_quick_stream_wrap_input (GumQuickCore * core,
    GInputStream * stream, GumQuickResource * parent);
G_GNUC_INTERNAL JSValue _gum_quick_stream_wrap_output (GumQuickCore * core,
    GOutputStream * stream, GumQuickResource * parent);

G_GNUC_INTERNAL const GumQuickResourceOps * _gum_quick_io_stream_get_ops (void);
G_GNUC_INTERNAL const GumQuickResourceOps * _gum_quick_input_stream_get_ops (void);
G_GNUC_INTERNAL const GumQuickResourceOps * _gum_quick_output_stream_get_ops (void);

G_END_DECLS

#endif
