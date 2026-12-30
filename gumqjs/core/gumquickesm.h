/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_ESM_H__
#define __GUM_QUICK_ESM_H__

#include <glib.h>
#include <quickjs.h>

/* quickjs-ng v0.19.0 BC_VERSION */
#define GUM_QUICKJS_BYTECODE_MAGIC 30
#define GUM_QUICK_RUNTIME_PREFIX "/gumqjs/runtime"

G_BEGIN_DECLS

typedef struct _GumESProgram GumESProgram;
typedef struct _GumESAsset GumESAsset;

struct _GumESProgram
{
  GHashTable * es_assets;
  gboolean allow_runtime_load;
};

struct _GumESAsset
{
  gint ref_count;

  const gchar * name;

  gconstpointer data;
  gsize data_size;
  GDestroyNotify data_destroy;
};

G_GNUC_INTERNAL GumESProgram * gum_es_program_new_runtime (JSContext * ctx);
G_GNUC_INTERNAL gboolean gum_es_program_load_runtime (GumESProgram * self,
    JSContext * ctx, GError ** error);
G_GNUC_INTERNAL GHashTable * gum_es_program_ensure_assets (
    GumESProgram * self);
G_GNUC_INTERNAL void gum_es_program_free (GumESProgram * program);

G_GNUC_INTERNAL GBytes * gum_es_compile_bytecode (const gchar * name,
    const gchar * source, GError ** error);

G_GNUC_INTERNAL JSValue _gum_quick_compile_source (JSContext * ctx,
    const gchar * source, gsize source_len, const gchar * filename,
    gboolean * out_is_module);
G_GNUC_INTERNAL void _gum_quick_populate_import_meta (JSContext * ctx,
    JSModuleDef * mod, const gchar * name);

G_GNUC_INTERNAL GumESAsset * gum_es_asset_new (const gchar * name,
    gconstpointer data, gsize data_size, GDestroyNotify data_destroy);
G_GNUC_INTERNAL GumESAsset * gum_es_asset_ref (GumESAsset * asset);
G_GNUC_INTERNAL void gum_es_asset_unref (GumESAsset * asset);

G_END_DECLS

#endif
