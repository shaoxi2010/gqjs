/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — internal VM state & hooks shared across core/ and bindings/
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#ifndef __GUM_QUICK_VM_PRIV_H__
#define __GUM_QUICK_VM_PRIV_H__

#include "gumquickcore.h"

G_BEGIN_DECLS

typedef struct _GumQuickVmBuiltins GumQuickVmBuiltins;
typedef struct _GumLogHandlerBox GumLogHandlerBox;
typedef struct _GumErrorHandlerBox GumErrorHandlerBox;
typedef struct _GumSignalHandlerBox GumSignalHandlerBox;
typedef struct _GumQuickUserDataBox GumQuickUserDataBox;

#define GUM_QUICK_VM_SIGNAL_SLOTS 6
typedef struct _GumQuickHostEntry GumQuickHostEntry;
typedef struct _GumQuickBindingEntry GumQuickBindingEntry;
typedef struct _GumQuickCancelLink GumQuickCancelLink;

typedef void (* GumVmOpFunc) (GumQuickVm * vm, gpointer data);

struct _GumQuickUserDataBox
{
  gpointer data;
  GDestroyNotify destroy;
};

struct _GumQuickHostEntry
{
  GumQuickVm * vm;
  gchar * name;
  GumQuickFunc func;
  gpointer user_data;
};

struct _GumQuickBindingEntry
{
  GumQuickBindingDef def;
  gpointer user_data;
  gboolean flushed;
  gboolean disposed;
};

struct _GumQuickCallback
{
  gint ref_count;
  GWeakRef vm_ref;
  JSValue func;
};

struct _GumQuickVm
{
  GObject parent;

  GMainContext * js_context;      /* reffed for VM lifetime; safe for quit() */
  gpointer owner_thread;          /* atomic GThread* currently driving js_context */

  JSRuntime * rt;
  JSContext * ctx;
  GumESProgram * program;
  GRecMutex scope_mutex;
  GumQuickCore core;
  GumQuickVmBuiltins * builtins;  /* opaque built-in bindings owned by gumquickvm.c */

  gint loaded;                    /* atomic: JS context initialized & active */
  gint unloading;                 /* atomic: flush/unload started */
  gint unloaded;                  /* atomic: JS context destroyed */
  gint closing;                   /* atomic: teardown started */
  gint closed;                    /* atomic: teardown complete */
  gint quit_requested;            /* atomic flag for gum_quick_vm_run / quit */
  gint interrupt_state;           /* atomic: low 2 bits = kind, bit 2 = executing */

  GMutex unload_mutex;
  GCond unload_cond;

  GMutex handler_mutex;
  GumLogHandlerBox * log_box;
  GumErrorHandlerBox * error_box;

  GMutex process_mutex;
  gchar ** script_args;
  gchar * script_path;
  GHashTable * env_overrides;     /* gchar* name -> gchar* val (NULL = unset) */
  gint exit_code;                 /* atomic */
  gint exit_requested;            /* atomic boolean */

  GMutex state_mutex;
  GCond activity_cond;
  guint active_activity_queries;
  gboolean flushed;               /* protected by state_mutex */
  GumSignalHandlerBox * signal_unhandled[GUM_QUICK_VM_SIGNAL_SLOTS];
  guint signal_pending_deliveries[GUM_QUICK_VM_SIGNAL_SLOTS];
  GPtrArray * user_data_boxes;
  GPtrArray * bindings;
  GHashTable * callbacks;
  GArray * deferred_free_vals;          /* JSValue handles awaiting JS-thread free */
  GPtrArray * pending_sync_sources;     /* reffed GSource* for cross-thread run_sync */

  JSClassID async_call_box_class;
  JSClassID host_entry_box_class;
  JSClassID host_ctor_class;

  GumQuickNativeModulePolicy native_module_policy; /* protected by state_mutex */
  GPtrArray * native_module_dirs;                  /* canonical dir paths */
  GHashTable * native_module_defs;                 /* JSModuleDef* -> GumQuickNativeReg* */
  GHashTable * native_module_exports;              /* gchar* realpath -> JSValue* */
  GHashTable * native_module_aliases;              /* gchar* name -> gchar* realpath */
};

/* ── Internal hooks provided by gumquickvm.c ─────────────────────────────── */

G_GNUC_INTERNAL gboolean _gum_quick_vm_is_live (GumQuickVm * self);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_on_js_thread (GumQuickVm * self);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_live_in_scope (GumQuickVm * self);
G_GNUC_INTERNAL gboolean _gum_quick_vm_is_in_scope (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_run_on_js_context (GumQuickVm * self,
    GumVmOpFunc func, gpointer data);
G_GNUC_INTERNAL void _gum_quick_vm_post_job (GumQuickVm * self,
    GumVmOpFunc func, gpointer data, GDestroyNotify destroy);
G_GNUC_INTERNAL gboolean _gum_quick_vm_run_sync (GumQuickVm * self,
    GumVmOpFunc func, gpointer data);

G_GNUC_INTERNAL void _gum_quick_vm_on_scope_entered (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_on_scope_left (GumQuickVm * self);

G_GNUC_INTERNAL gchar * _gum_quick_vm_getenv (GumQuickVm * self,
    const gchar * name);
G_GNUC_INTERNAL gboolean _gum_quick_vm_setenv (GumQuickVm * self,
    const gchar * name, const gchar * value, gboolean overwrite);
G_GNUC_INTERNAL void _gum_quick_vm_unsetenv (GumQuickVm * self,
    const gchar * name);
G_GNUC_INTERNAL gchar ** _gum_quick_vm_listenv (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_vm_apply_env_overrides (GumQuickVm * self,
    GSubprocessLauncher * launcher);

/* ── Internal hooks provided by gumquickeval.c ───────────────────────────── */

G_GNUC_INTERNAL void _gum_quick_eval_register_classes (JSRuntime * rt,
    GumQuickVm * self);
G_GNUC_INTERNAL gchar * _gum_quick_canonicalize_path (const gchar * path,
    gboolean require_existing);
G_GNUC_INTERNAL void _gum_quick_set_error_from_exception (JSContext * ctx,
    JSValueConst exception, GError ** error);
G_GNUC_INTERNAL GVariant * _gum_quick_vm_call_internal (GumQuickVm * self,
    const gchar * func_path, GumQuickCallback * cb_handle, GVariant * args,
    GError ** error);
G_GNUC_INTERNAL void _gum_quick_vm_call_async_internal (GumQuickVm * self,
    const gchar * func_path, GumQuickCallback * cb_handle, GVariant * args,
    GumQuickAsyncCallReady callback, gpointer user_data,
    GDestroyNotify destroy);
G_GNUC_INTERNAL void _gum_quick_deliver_async_fields (GMainContext * reply_ctx,
    GumQuickAsyncCallReady cb, gpointer ud, GDestroyNotify destroy,
    GVariant * result, GError * error);

/* ── Internal hooks provided by gumquickhost.c ───────────────────────────── */

G_GNUC_INTERNAL void _gum_quick_host_register_classes (JSRuntime * rt,
    JSContext * ctx, JSValue global_obj, GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_host_flush_state (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_host_dispose_bindings (GumQuickVm * self);
G_GNUC_INTERNAL void _gum_quick_user_data_box_free (GumQuickUserDataBox * box);
G_GNUC_INTERNAL void _gum_quick_binding_entry_free (
    GumQuickBindingEntry * entry);
G_GNUC_INTERNAL void _gum_quick_native_reg_free (gpointer data);
G_GNUC_INTERNAL gboolean _gum_quick_is_safe_module_subpath (
    const gchar * subpath);
G_GNUC_INTERNAL gboolean _gum_quick_is_native_module_path (
    const gchar * path);
G_GNUC_INTERNAL gboolean _gum_quick_host_allows_native_modules (
    GumQuickVm * self);
G_GNUC_INTERNAL gchar * _gum_quick_host_resolve_native_path (
    const gchar * candidate, gboolean try_dir_index);
G_GNUC_INTERNAL gchar * _gum_quick_host_resolve_native_specifier (
    GumQuickVm * self, const gchar * base_name, const gchar * specifier);
G_GNUC_INTERNAL gboolean _gum_quick_host_is_preloaded_native (GumQuickVm * self,
    const gchar * module_name);
G_GNUC_INTERNAL JSModuleDef * _gum_quick_host_load_native_esm (
    GumQuickVm * self, JSContext * ctx, const gchar * module_name);

G_END_DECLS

#endif
