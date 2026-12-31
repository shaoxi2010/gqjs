/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_ESM_H__
#define __GUM_QUICK_ESM_H__

#include "gumquickcore.h"

/* quickjs-ng v0.19.0 BC_VERSION */
#define GUM_QUICKJS_BYTECODE_MAGIC 30

G_BEGIN_DECLS

struct _GumQuickEsmState
{
  GHashTable * es_assets;            /* gchar* name -> GumESAsset* (private in esm.c) */
  GHashTable * pending_module_inits; /* GumQuickModuleInitOperation* set */
};

G_GNUC_INTERNAL void _gum_quick_esm_init (GumQuickEsmState * self,
    GumQuickCore * core, JSContext * ctx);
G_GNUC_INTERNAL void _gum_quick_esm_populate_bootstrap (
    GumQuickEsmState * self, JSContext * ctx, JSValue prim);
G_GNUC_INTERNAL gboolean _gum_quick_esm_load_runtime (GumQuickEsmState * self,
    JSContext * ctx, JSValue prim, GError ** error);
G_GNUC_INTERNAL void _gum_quick_esm_flush (GumQuickEsmState * self);
G_GNUC_INTERNAL void _gum_quick_esm_dispose (GumQuickEsmState * self);
G_GNUC_INTERNAL void _gum_quick_esm_finalize (GumQuickEsmState * self);

G_GNUC_INTERNAL GBytes * _gum_quick_esm_compile_bytecode (const gchar * name,
    const gchar * source, GError ** error);
G_GNUC_INTERNAL JSValue _gum_quick_compile_source (JSContext * ctx,
    const gchar * source, gsize source_len, const gchar * filename,
    gboolean * out_is_module);
G_GNUC_INTERNAL void _gum_quick_populate_import_meta (JSContext * ctx,
    JSModuleDef * mod, const gchar * name);

G_END_DECLS

#endif
