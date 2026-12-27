/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 * Copyright (C) 2020 Francesco Tamagni <mrmacete@protonmail.ch>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QJS_BACKEND_PRIV_H__
#define __GUM_QJS_BACKEND_PRIV_H__

#include "gumqjsbackend.h"

#include <quickjs.h>

G_BEGIN_DECLS

typedef struct _GumESProgram GumESProgram;
typedef struct _GumESAsset GumESAsset;

typedef void (* GumRuntimeLoadedFunc) (JSValue error, gpointer user_data);

struct _GumESProgram
{
  GArray * entrypoints;

  GumESAsset * runtime;
  GHashTable * es_assets;

  gchar * global_filename;
  gchar * global_source_map;
};

struct _GumESAsset
{
  gint ref_count;

  const gchar * name;

  gconstpointer data;
  gsize data_size;
  GDestroyNotify data_destroy;
};

G_GNUC_INTERNAL GumESProgram * gum_qjs_backend_compile_program (
    GumQjsBackend * self, JSContext * ctx, const gchar * name,
    const gchar * source, GError ** error);
G_GNUC_INTERNAL GumESProgram * gum_qjs_backend_read_program (
    GumQjsBackend * self, JSContext * ctx, GBytes * bytecode, GError ** error);
G_GNUC_INTERNAL GRecMutex * gum_qjs_backend_get_scope_mutex (
    GumQjsBackend * self);
G_GNUC_INTERNAL void gum_qjs_backend_restore_module_loader (JSContext * ctx,
    GumESProgram * program);
G_GNUC_INTERNAL gchar * _gum_qjs_strip_shebang (const gchar * source);
G_GNUC_INTERNAL void _gum_qjs_populate_import_meta (JSContext * ctx,
    JSModuleDef * mod, const gchar * name);

G_GNUC_INTERNAL void gum_es_program_free (GumESProgram * program,
    JSContext * ctx);
G_GNUC_INTERNAL gboolean gum_es_program_is_esm (GumESProgram * self);
G_GNUC_INTERNAL void gum_es_program_load_runtime (GumESProgram * self,
    JSContext * ctx, GumRuntimeLoadedFunc func, gpointer data,
    GDestroyNotify data_destroy);
G_GNUC_INTERNAL GumESAsset * gum_es_asset_new (const gchar * name,
    gconstpointer data, gsize data_size, GDestroyNotify data_destroy);
G_GNUC_INTERNAL GumESAsset * gum_es_asset_ref (GumESAsset * asset);
G_GNUC_INTERNAL void gum_es_asset_unref (GumESAsset * asset);

G_END_DECLS

#endif
