/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 08 (C Host): Embedded libgumqjs modular D-Bus daemon sharing the EXACT
 * same `services/<name>.js` (`export function init(ctx)`) plugins as `main.js`.
 *
 * Highlights libgumqjs's "1 thread + N isolated VMs on 1 GMainLoop" sweet spot:
 *  - Zero worker threads & zero mutexes for C host control APIs (`HostCtl`)
 *  - 100% plugin-compatible with pure-JS `main.js`: loads identical `services/<name>.js`
 *    via `export async function init(ctx)` with matching `ctx` primitives
 *  - True per-service JSRuntime isolation: hot-reload / delete / quarantine calls
 *    `gum_quick_vm_close(vm)` to reclaim 100% of timers, globals, closures & D-Bus exports
 *  - All VMs share the process-wide GDBusConnection under one Bus Name (`/org/gumqjs/Daemon`)
 *  - Native C `ctx.host.readHardwareTemp()` returns a real `GumQuickPromise`, while
 *    `ctx.on`/`ctx.emit` & `ctx.setMetric`/`ctx.getMetrics` bridge across VMs lock-free
 *  - Per-VM `gum_quick_vm_set_error_handler()` attributes even raw `setInterval` crashes
 *    and quarantines flapping VMs; `Process.exit()` only exits that single VM
 *
 * Build standalone (after `meson install`):
 *   gcc examples/08_modular_daemon/main.c \
 *       $(pkg-config --cflags --libs gumqjs gio-unix-2.0) -o modular_daemon_c
 *
 * Run self-test (loads the shared `examples/08_modular_daemon/services/`):
 *   dbus-run-session -- ./modular_daemon_c \
 *       --services-dir examples/08_modular_daemon/services
 *
 * Run persistent daemon:
 *   dbus-run-session -- ./modular_daemon_c --serve \
 *       --services-dir examples/08_modular_daemon/services
 */

#include <gumquick.h>
#include <glib/gstdio.h>
#include <glib-unix.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BASE_PATH            "/org/gumqjs/Daemon"
#define DAEMON_IFACE         "org.gumqjs.Daemon1"
#define DEFAULT_MAX_FAULTS   3
#define WATCH_DEBOUNCE_MS    40
#define EXIT_SWEEP_MS        50
#define STARTUP_WAIT_MS      3000
#define EXIT_HOOK_TIMEOUT_MS 1000

static const gchar k_daemon_xml[] =
    "<node>"
    "  <interface name='" DAEMON_IFACE "'>"
    "    <method name='ListServices'>"
    "      <arg type='as' name='services' direction='out'/>"
    "    </method>"
    "    <method name='GetStatus'>"
    "      <arg type='a{sv}' name='status' direction='out'/>"
    "    </method>"
    "    <method name='GetServiceInfo'>"
    "      <arg type='s' name='name' direction='in'/>"
    "      <arg type='a{sv}' name='info' direction='out'/>"
    "    </method>"
    "    <method name='StopService'>"
    "      <arg type='s' name='name' direction='in'/>"
    "      <arg type='b' name='stopped' direction='out'/>"
    "    </method>"
    "    <method name='RestartService'>"
    "      <arg type='s' name='name' direction='in'/>"
    "      <arg type='b' name='running' direction='out'/>"
    "    </method>"
    "    <signal name='ServiceStateChanged'>"
    "      <arg type='s' name='name'/>"
    "      <arg type='s' name='status'/>"
    "      <arg type='s' name='detail'/>"
    "    </signal>"
    "  </interface>"
    "</node>";

/*
 * Thin per-VM ESM adapter exposing the exact same `init(ctx)` / `exit(ctx)`
 * contract as `main.js`. Backed by C-side `HostCtl`.
 */
static const gchar k_plugin_bootstrap_js[] =
    "export {};\n"
    "const cleanups = [];\n"
    "const timers = new Set();\n"
    "const exportIds = [];\n"
    "let activeBus = null;\n"
    "function runGuarded(source, fn, args) {\n"
    "  try {\n"
    "    const res = fn(...args);\n"
    "    if (res && typeof res.then === 'function') {\n"
    "      res.then(\n"
    "        () => HostCtl._resetFaults(),\n"
    "        err => HostCtl._reportFault(source, String(err?.message ?? err))\n"
    "      );\n"
    "    } else {\n"
    "      HostCtl._resetFaults();\n"
    "    }\n"
    "  } catch (err) {\n"
    "    HostCtl._reportFault(source, String(err?.message ?? err));\n"
    "  }\n"
    "}\n"
    "globalThis.__daemonExit = async () => {\n"
    "  for (const cancel of timers) cancel();\n"
    "  timers.clear();\n"
    "  if (activeBus) {\n"
    "    for (const id of exportIds.splice(0).reverse()) {\n"
    "      try { activeBus.unexportObject(id); } catch (_) {}\n"
    "    }\n"
    "  }\n"
    "  for (const fn of cleanups.splice(0).reverse()) {\n"
    "    try { await fn(); } catch (_) {}\n"
    "  }\n"
    "};\n"
    "try {\n"
    "  const bus = HostCtl.busType === 'system' ? await DBus.system() : await DBus.session();\n"
    "  activeBus = bus;\n"
    "  const mod = await import(HostCtl.file);\n"
    "  if (typeof mod.init !== 'function')\n"
    "    throw new Error('service must export init(ctx)');\n"
    "  HostCtl._registerMeta(\n"
    "    typeof mod.name === 'string' ? mod.name : '',\n"
    "    Number.isInteger(mod.maxFaults) ? mod.maxFaults : 0\n"
    "  );\n"
    "  const ctx = {\n"
    "    bus,\n"
    "    file: HostCtl.file,\n"
    "    basePath: HostCtl.basePath,\n"
    "    host: { readHardwareTemp: () => HostCtl.readHardwareTemp() },\n"
    "    log: (...args) => HostCtl.log(args.map(String).join(' ')),\n"
    "    setMetric: (k, v) => HostCtl.setMetric(k, v),\n"
    "    getMetrics: () => HostCtl.getMetrics(),\n"
    "    emit: (topic, payload) => HostCtl.emit(topic, payload),\n"
    "    on: (topic, fn) => { const id = HostCtl.on(topic, fn); return () => HostCtl._off(id); },\n"
    "    setInterval(fn, ms) {\n"
    "      const id = setInterval(() => runGuarded('interval', fn, []), ms);\n"
    "      const cancel = () => { clearInterval(id); timers.delete(cancel); };\n"
    "      timers.add(cancel);\n"
    "      return cancel;\n"
    "    },\n"
    "    setTimeout(fn, ms) {\n"
    "      let cancel = null;\n"
    "      const id = setTimeout(() => { timers.delete(cancel); runGuarded('timeout', fn, []); }, ms);\n"
    "      cancel = () => { clearTimeout(id); timers.delete(cancel); };\n"
    "      timers.add(cancel);\n"
    "      return cancel;\n"
    "    },\n"
    "    runTask: fn => runGuarded('task', fn, []),\n"
    "    onStop: fn => cleanups.push(fn),\n"
    "    exportObject(path, xml, handlers) {\n"
    "      const id = bus.exportObject(path, xml, handlers);\n"
    "      exportIds.push(id);\n"
    "      HostCtl._registerPath(path);\n"
    "      return id;\n"
    "    },\n"
    "  };\n"
    "  const handle = await mod.init(ctx);\n"
    "  if (handle && typeof handle.stop === 'function')\n"
    "    cleanups.push(() => handle.stop());\n"
    "  if (typeof mod.exit === 'function')\n"
    "    cleanups.push(() => mod.exit(ctx));\n"
    "  HostCtl._markReady();\n"
    "} catch (err) {\n"
    "  HostCtl._markFailed(String(err?.message ?? err));\n"
    "}\n";

typedef enum {
    SVC_STOPPED,
    SVC_STARTING,
    SVC_RUNNING,
    SVC_FAILED,
    SVC_FAULTED,
    SVC_REMOVED,
} ServiceStatus;

typedef struct _DaemonApp DaemonApp;
typedef struct _ServiceEntry ServiceEntry;
typedef struct _EventSub EventSub;

struct _EventSub {
    gint ref_count;
    guint64 id;
    ServiceEntry *svc;
    gchar *topic;
    GumQuickCallback *cb;
    gboolean active;
};

struct _ServiceEntry {
    gint ref_count;
    DaemonApp *app;
    gchar *name;
    gchar *file_path;
    gchar *source_hash;
    gchar *last_error;
    gchar *pending_detail;
    GPtrArray *exported_paths; /* owned gchar* */
    GumQuickVm *vm;
    ServiceStatus status;
    gint revision;
    gint fault_count;
    gint consecutive_faults;
    gint max_faults;
    guint quarantine_src_id;
    gboolean quarantine_as_failed;
    gboolean closing;
    GPtrArray *close_waiters; /* owned CloseWaiter* */
};

struct _DaemonApp {
    GMainContext *ctx;
    GMainLoop *loop;
    GDBusConnection *bus;
    GBusType bus_type;
    gchar *bus_name;
    gchar *services_dir;
    gboolean serve_mode;
    gboolean watch_enabled;
    gboolean shutting_down;
    gboolean daemon_ready;

    guint control_reg_id;
    guint name_id;
    gboolean name_acquired;
    gboolean name_failed;
    gint name_seq;

    GFileMonitor *monitor;
    guint debounce_src_id;
    guint exit_sweep_src_id;
    gboolean reconciling;
    gboolean reconcile_again;

    GHashTable *by_name; /* gchar* -> ServiceEntry* (ref) */
    GHashTable *by_file; /* gchar* -> ServiceEntry* (borrowed from by_name) */
    GPtrArray *subs;     /* EventSub* (ref) */
    guint64 next_sub_id;
    GHashTable *metrics; /* gchar* -> GVariant* (ref) */

    /* Self-test coordination between worker client thread and main loop */
    GMutex test_mutex;
    GCond test_cond;
    GPtrArray *state_events; /* gchar* formatted "name|status|detail" */
    gint profile_signals;
    gboolean test_passed;
};

/* ── Small utilities ────────────────────────────────────────────────────── */

static const gchar *status_to_string(ServiceStatus s) {
    switch (s) {
        case SVC_STOPPED:  return "stopped";
        case SVC_STARTING: return "starting";
        case SVC_RUNNING:  return "running";
        case SVC_FAILED:   return "failed";
        case SVC_FAULTED:  return "faulted";
        case SVC_REMOVED:  return "removed";
    }
    return "unknown";
}

static gboolean is_service_filename(const gchar *name) {
    if (name == NULL || name[0] == '.' || name[0] == '_')
        return FALSE;
    return g_str_has_suffix(name, ".js");
}

static gchar *stem_from_path(const gchar *path) {
    gchar *base = g_path_get_basename(path);
    gsize len = strlen(base);
    if (len > 3 && strcmp(base + len - 3, ".js") == 0)
        base[len - 3] = '\0';
    return base;
}

static gchar *compute_file_sha256(const gchar *path, GError **error) {
    gchar *contents = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &contents, &len, error))
        return NULL;
    gchar *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                              (const guchar *)contents, len);
    g_free(contents);
    return hash;
}

static gboolean copy_service_fixtures(const gchar *src_dir, const gchar *dst_dir,
                                      GError **error) {
    GDir *dir = g_dir_open(src_dir, 0, error);
    if (dir == NULL)
        return FALSE;

    const gchar *entry;
    while ((entry = g_dir_read_name(dir)) != NULL) {
        if (!is_service_filename(entry))
            continue;
        gchar *src = g_build_filename(src_dir, entry, NULL);
        gchar *dst = g_build_filename(dst_dir, entry, NULL);
        gchar *data = NULL;
        gsize len = 0;
        gboolean ok = g_file_get_contents(src, &data, &len, error) &&
                      g_file_set_contents(dst, data, (gssize)len, error);
        g_free(data);
        g_free(src);
        g_free(dst);
        if (!ok) {
            g_dir_close(dir);
            return FALSE;
        }
    }
    g_dir_close(dir);
    return TRUE;
}

static void remove_dir_recursive(const gchar *dir_path) {
    if (dir_path == NULL)
        return;
    GDir *dir = g_dir_open(dir_path, 0, NULL);
    if (dir != NULL) {
        const gchar *entry;
        while ((entry = g_dir_read_name(dir)) != NULL) {
            gchar *full = g_build_filename(dir_path, entry, NULL);
            g_remove(full);
            g_free(full);
        }
        g_dir_close(dir);
    }
    g_rmdir(dir_path);
}

static void attach_timeout_on_ctx(GMainContext *ctx, guint interval_ms,
                                  GSourceFunc fn, gpointer ud,
                                  GDestroyNotify destroy, guint *out_id) {
    GSource *src = g_timeout_source_new(interval_ms);
    g_source_set_callback(src, fn, ud, destroy);
    guint id = g_source_attach(src, ctx);
    g_source_unref(src);
    if (out_id != NULL)
        *out_id = id;
}

static void cancel_source_on_ctx(GMainContext *ctx, guint *id_ptr) {
    if (*id_ptr == 0)
        return;
    GSource *src = g_main_context_find_source_by_id(ctx, *id_ptr);
    if (src != NULL)
        g_source_destroy(src);
    *id_ptr = 0;
}

/* ── EventSub & ServiceEntry ref-counted lifecycle ──────────────────────── */

static EventSub *event_sub_ref(EventSub *sub) {
    g_atomic_int_inc(&sub->ref_count);
    return sub;
}

static void event_sub_unref(EventSub *sub) {
    if (g_atomic_int_dec_and_test(&sub->ref_count)) {
        g_clear_pointer(&sub->cb, gum_quick_callback_unref);
        g_free(sub->topic);
        g_free(sub);
    }
}

static ServiceEntry *service_entry_ref(ServiceEntry *svc) {
    g_atomic_int_inc(&svc->ref_count);
    return svc;
}

static void service_entry_unref(ServiceEntry *svc) {
    if (g_atomic_int_dec_and_test(&svc->ref_count)) {
        g_clear_pointer(&svc->close_waiters, g_ptr_array_unref);
        g_clear_pointer(&svc->exported_paths, g_ptr_array_unref);
        g_free(svc->name);
        g_free(svc->file_path);
        g_free(svc->source_hash);
        g_free(svc->last_error);
        g_free(svc->pending_detail);
        g_free(svc);
    }
}

static void emit_state_changed(DaemonApp *app, ServiceEntry *svc,
                               const gchar *detail) {
    const gchar *status_str = status_to_string(svc->status);
    const gchar *safe_detail = detail != NULL ? detail : "";

    if (!app->daemon_ready || app->bus == NULL)
        return;

    g_dbus_connection_emit_signal(app->bus, NULL, BASE_PATH, DAEMON_IFACE,
                                  "ServiceStateChanged",
                                  g_variant_new("(sss)", svc->name, status_str, safe_detail),
                                  NULL);
}

static void detach_service_subs(ServiceEntry *svc) {
    DaemonApp *app = svc->app;
    for (gint i = (gint)app->subs->len - 1; i >= 0; i--) {
        EventSub *sub = g_ptr_array_index(app->subs, (guint)i);
        if (sub->svc == svc) {
            sub->active = FALSE;
            g_ptr_array_remove_index_fast(app->subs, (guint)i);
        }
    }
}

typedef void (*CloseVmDoneFunc)(ServiceEntry *svc, gpointer ud);

typedef struct {
    CloseVmDoneFunc on_done;
    gpointer ud;
    GDestroyNotify destroy;
} CloseWaiter;

static void close_waiter_free(gpointer p) {
    CloseWaiter *w = p;
    if (w->destroy != NULL)
        w->destroy(w->ud);
    g_free(w);
}

typedef struct {
    gint ref_count;
    ServiceEntry *svc;
    GumQuickVm *vm;
    guint timeout_id;
    gboolean finished;
    CloseVmDoneFunc on_done;
    gpointer ud;
    GDestroyNotify destroy;
} AsyncCloseState;

static AsyncCloseState *async_close_ref(AsyncCloseState *st) {
    g_atomic_int_inc(&st->ref_count);
    return st;
}

static void async_close_unref(AsyncCloseState *st) {
    if (g_atomic_int_dec_and_test(&st->ref_count)) {
        if (st->destroy != NULL)
            st->destroy(st->ud);
        g_clear_pointer(&st->svc, service_entry_unref);
        g_free(st);
    }
}

static void async_close_finish(AsyncCloseState *st) {
    if (st->finished)
        return;
    st->finished = TRUE;

    ServiceEntry *svc = service_entry_ref(st->svc);
    DaemonApp *app = svc->app;
    cancel_source_on_ctx(app->ctx, &st->timeout_id);

    if (st->vm != NULL) {
        GumQuickVm *vm = st->vm;
        st->vm = NULL;
        /* Full 4-phase teardown: unexports D-Bus objects, cancels timers & frees JSRuntime. */
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }
    svc->closing = FALSE;
    GPtrArray *waiters = g_steal_pointer(&svc->close_waiters);

    if (st->on_done != NULL)
        st->on_done(svc, st->ud);

    if (waiters != NULL) {
        for (guint i = 0; i < waiters->len; i++) {
            CloseWaiter *w = g_ptr_array_index(waiters, i);
            if (w->on_done != NULL)
                w->on_done(svc, w->ud);
        }
        g_ptr_array_unref(waiters);
    }
    service_entry_unref(svc);
}

static void on_vm_exit_hook_done(GVariant *res, const GError *err, gpointer ud) {
    (void)res;
    (void)err;
    async_close_finish((AsyncCloseState *)ud);
}

static gboolean on_exit_hook_timeout(gpointer ud) {
    AsyncCloseState *st = ud;
    st->timeout_id = 0;
    async_close_finish(st);
    return G_SOURCE_REMOVE;
}

/* Pure async VM teardown: awaits JS exit(ctx) via main-loop callbacks (no nested iteration). */
static void close_service_vm_async(ServiceEntry *svc, gboolean run_exit_hooks,
                                   CloseVmDoneFunc on_done, gpointer ud,
                                   GDestroyNotify destroy) {
    DaemonApp *app = svc->app;

    if (svc->closing) {
        if (on_done != NULL || destroy != NULL) {
            if (svc->close_waiters == NULL)
                svc->close_waiters = g_ptr_array_new_with_free_func(close_waiter_free);
            CloseWaiter *w = g_new0(CloseWaiter, 1);
            w->on_done = on_done;
            w->ud = ud;
            w->destroy = destroy;
            g_ptr_array_add(svc->close_waiters, w);
        }
        return;
    }

    service_entry_ref(svc);
    svc->closing = TRUE;
    cancel_source_on_ctx(app->ctx, &svc->quarantine_src_id);
    detach_service_subs(svc);
    g_ptr_array_set_size(svc->exported_paths, 0);

    if (svc->vm != NULL) {
        GumQuickVm *vm = svc->vm;
        svc->vm = NULL;
        if (run_exit_hooks && svc->status == SVC_RUNNING) {
            AsyncCloseState *st = g_new0(AsyncCloseState, 1);
            st->ref_count = 1;
            st->svc = service_entry_ref(svc);
            st->vm = vm;
            st->on_done = on_done;
            st->ud = ud;
            st->destroy = destroy;

            attach_timeout_on_ctx(app->ctx, EXIT_HOOK_TIMEOUT_MS,
                                  on_exit_hook_timeout, async_close_ref(st),
                                  (GDestroyNotify)async_close_unref, &st->timeout_id);
            gum_quick_vm_call_async(vm, "__daemonExit", NULL,
                                  on_vm_exit_hook_done, async_close_ref(st),
                                  (GDestroyNotify)async_close_unref);
            async_close_unref(st);
            service_entry_unref(svc);
            return;
        }
        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    svc->closing = FALSE;
    if (on_done != NULL)
        on_done(svc, ud);
    if (destroy != NULL)
        destroy(ud);
    service_entry_unref(svc);
}

/* ── Per-VM fault supervision & quarantine ──────────────────────────────── */

typedef struct {
    ServiceStatus target;
} QuarantineFinishCtx;

static void on_quarantine_close_done(ServiceEntry *svc, gpointer ud) {
    QuarantineFinishCtx *qctx = ud;
    DaemonApp *app = svc->app;
    if (app->shutting_down)
        return;
    svc->status = qctx->target;
    if (app->serve_mode) {
        printf("[08_modular_daemon_c] %s '%s': %s\n",
               status_to_string(qctx->target), svc->name,
               svc->last_error ? svc->last_error : "fault");
        fflush(stdout);
    }
    emit_state_changed(app, svc, svc->last_error);
}

static gboolean do_quarantine_idle(gpointer ud) {
    ServiceEntry *svc = ud;
    DaemonApp *app = svc->app;
    svc->quarantine_src_id = 0;

    if (app->shutting_down || svc->vm == NULL)
        return G_SOURCE_REMOVE;

    QuarantineFinishCtx *qctx = g_new0(QuarantineFinishCtx, 1);
    qctx->target = svc->quarantine_as_failed ? SVC_FAILED : SVC_FAULTED;
    close_service_vm_async(svc, TRUE, on_quarantine_close_done, qctx, g_free);
    return G_SOURCE_REMOVE;
}

static void schedule_quarantine(ServiceEntry *svc, gboolean as_failed,
                                const gchar *reason) {
    if (reason != svc->last_error) {
        gchar *copy = g_strdup(reason != NULL ? reason : "service fault");
        g_free(svc->last_error);
        svc->last_error = copy;
    }
    svc->quarantine_as_failed = as_failed;

    if (svc->quarantine_src_id != 0)
        return;

    /* Defer gum_quick_vm_close() to next loop tick so we never close a VM inside its own frame. */
    GSource *src = g_idle_source_new();
    g_source_set_callback(src, do_quarantine_idle, service_entry_ref(svc),
                          (GDestroyNotify)service_entry_unref);
    svc->quarantine_src_id = g_source_attach(src, svc->app->ctx);
    g_source_unref(src);
}

static void record_service_fault(ServiceEntry *svc, const gchar *source,
                                 const gchar *message) {
    if (svc->vm == NULL || svc->quarantine_src_id != 0)
        return;

    gchar *reason = g_strdup_printf("%s: %s", source,
                                    message != NULL ? message : "unknown error");
    svc->fault_count++;
    svc->consecutive_faults++;
    g_free(svc->last_error);
    svc->last_error = reason;

    if (svc->app->serve_mode) {
        fprintf(stderr, "[08_modular_daemon_c] fault in '%s' (%d/%d): %s\n",
                svc->name, svc->consecutive_faults, svc->max_faults, reason);
    }

    if (svc->status == SVC_STARTING)
        schedule_quarantine(svc, TRUE, reason);
    else if (svc->consecutive_faults >= svc->max_faults)
        schedule_quarantine(svc, FALSE, reason);
}

static void on_service_log(GumQuickVm *vm, GumQuickLogLevel level, const gchar *text, gpointer ud) {
    (void)vm;
    ServiceEntry *svc = ud;
    if (!svc->app->serve_mode)
        return;
    FILE *out = (level >= GUM_QUICK_LOG_WARNING) ? stderr : stdout;
    fprintf(out, "[%s] %s\n", svc->name, text);
    fflush(out);
}

static void on_service_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    (void)vm;
    ServiceEntry *svc = ud;
    const gchar *msg = (info->message != NULL && info->message[0] != '\0')
        ? info->message : "unhandled JS error";
    record_service_fault(svc, "runtime", msg);
}

static gboolean on_exit_sweep(gpointer ud) {
    DaemonApp *app = ud;
    if (app->shutting_down)
        return G_SOURCE_REMOVE;

    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, app->by_name);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ServiceEntry *svc = value;
        if (svc->vm == NULL || svc->quarantine_src_id != 0)
            continue;
        gboolean has_exited = FALSE;
        gint code = gum_quick_vm_get_exit_code(svc->vm, &has_exited);
        if (has_exited) {
            gchar *msg = g_strdup_printf("Process.exit(%d)", code);
            close_service_vm_async(svc, FALSE, NULL, NULL, NULL);
            svc->status = (code == 0) ? SVC_STOPPED : SVC_FAILED;
            g_free(svc->last_error);
            svc->last_error = (code == 0) ? NULL : msg;
            if (code == 0)
                g_free(msg);
            emit_state_changed(app, svc, svc->last_error ? svc->last_error : "exited");
        }
    }
    return G_SOURCE_CONTINUE;
}

/* ── Native C control interface injected into every JS VM (`HostCtl`) ───── */

static JSValue host_ctl_register_meta(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    DaemonApp *app = svc->app;
    const gchar *mod_name = NULL;
    gint max_faults = 0;
    if (!gum_quick_call_parse_args(call, "si", &mod_name, &max_faults))
        return JS_EXCEPTION;

    if (mod_name != NULL && mod_name[0] != '\0' && g_strcmp0(mod_name, svc->name) != 0) {
        ServiceEntry *conflict = g_hash_table_lookup(app->by_name, mod_name);
        if (conflict != NULL && conflict != svc)
            return gum_quick_call_throw(call, "duplicate service name '%s'", mod_name);
        g_hash_table_steal(app->by_name, svc->name);
        g_free(svc->name);
        svc->name = g_strdup(mod_name);
        g_hash_table_insert(app->by_name, svc->name, svc);
    }

    svc->max_faults = (max_faults > 0) ? max_faults : DEFAULT_MAX_FAULTS;
    return JS_UNDEFINED;
}

static JSValue host_ctl_register_path(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *path = NULL;
    if (!gum_quick_call_parse_args(call, "s", &path))
        return JS_EXCEPTION;
    if (!g_variant_is_object_path(path))
        return gum_quick_call_throw(call, "invalid D-Bus path '%s'", path);
    g_ptr_array_add(svc->exported_paths, g_strdup(path));
    return JS_UNDEFINED;
}

static JSValue host_ctl_mark_ready(GumQuickCall *call, gpointer ud) {
    (void)call;
    ServiceEntry *svc = ud;
    if (svc->status == SVC_STARTING && svc->quarantine_src_id == 0) {
        svc->status = SVC_RUNNING;
        if (svc->app->serve_mode) {
            printf("[08_modular_daemon_c] started '%s' (rev=%d)\n",
                   svc->name, svc->revision);
            fflush(stdout);
        }
        emit_state_changed(svc->app, svc,
                           svc->pending_detail ? svc->pending_detail : "started");
    }
    return JS_UNDEFINED;
}

static JSValue host_ctl_mark_failed(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *msg = NULL;
    if (!gum_quick_call_parse_args(call, "s", &msg))
        return JS_EXCEPTION;
    record_service_fault(svc, "init", msg);
    return JS_UNDEFINED;
}

static JSValue host_ctl_report_fault(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *source = NULL;
    const gchar *msg = NULL;
    if (!gum_quick_call_parse_args(call, "ss", &source, &msg))
        return JS_EXCEPTION;
    record_service_fault(svc, source, msg);
    return JS_UNDEFINED;
}

static JSValue host_ctl_reset_faults(GumQuickCall *call, gpointer ud) {
    (void)call;
    ServiceEntry *svc = ud;
    svc->consecutive_faults = 0;
    return JS_UNDEFINED;
}

static JSValue host_ctl_set_metric(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *key = NULL;
    GVariant *val = NULL;
    if (!gum_quick_call_parse_args(call, "sG", &key, &val))
        return JS_EXCEPTION;

    GVariant *owned = gum_quick_call_steal_variant(call, val);
    g_hash_table_replace(svc->app->metrics, g_strdup(key), owned);
    return JS_UNDEFINED;
}

static JSValue host_ctl_get_metrics(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    GVariantDict dict;
    g_variant_dict_init(&dict, NULL);

    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, svc->app->metrics);
    while (g_hash_table_iter_next(&iter, &k, &v))
        g_variant_dict_insert_value(&dict, (const gchar *)k, (GVariant *)v);

    return gum_quick_variant_take_to_js(call->ctx, g_variant_dict_end(&dict));
}

static JSValue host_ctl_on(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *topic = NULL;
    JSValue fn = JS_UNDEFINED;
    if (!gum_quick_call_parse_args(call, "sF", &topic, &fn))
        return JS_EXCEPTION;

    EventSub *sub = g_new0(EventSub, 1);
    sub->ref_count = 1;
    sub->id = ++svc->app->next_sub_id;
    sub->svc = svc;
    sub->topic = g_strdup(topic);
    sub->cb = gum_quick_call_dup_callback(call, fn);
    sub->active = TRUE;
    g_ptr_array_add(svc->app->subs, sub);
    return JS_NewInt64(call->ctx, (int64_t)sub->id);
}

static JSValue host_ctl_off(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    DaemonApp *app = svc->app;
    guint64 id = 0;
    if (!gum_quick_call_parse_args(call, "Q", &id))
        return JS_EXCEPTION;

    for (gint i = (gint)app->subs->len - 1; i >= 0; i--) {
        EventSub *sub = g_ptr_array_index(app->subs, (guint)i);
        if (sub->id == id && sub->svc == svc) {
            sub->active = FALSE;
            g_ptr_array_remove_index_fast(app->subs, (guint)i);
            break;
        }
    }
    return JS_UNDEFINED;
}

static JSValue host_ctl_emit(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    DaemonApp *app = svc->app;
    const gchar *topic = NULL;
    GVariant *payload = NULL;
    if (!gum_quick_call_parse_args(call, "s|G?", &topic, &payload))
        return JS_EXCEPTION;

    GPtrArray *targets = g_ptr_array_new_with_free_func((GDestroyNotify)event_sub_unref);
    for (guint i = 0; i < app->subs->len; i++) {
        EventSub *sub = g_ptr_array_index(app->subs, i);
        if (sub->active && g_strcmp0(sub->topic, topic) == 0)
            g_ptr_array_add(targets, event_sub_ref(sub));
    }

    for (guint i = 0; i < targets->len; i++) {
        EventSub *sub = g_ptr_array_index(targets, i);
        if (!sub->active || !gum_quick_callback_is_valid(sub->cb))
            continue;
        GError *cb_err = NULL;
        GVariant *res = gum_quick_callback_call(sub->cb, payload, &cb_err);
        g_clear_pointer(&res, g_variant_unref);
        if (cb_err != NULL) {
            record_service_fault(sub->svc, "event", cb_err->message);
            g_clear_error(&cb_err);
        }
    }

    g_ptr_array_unref(targets);
    return JS_UNDEFINED;
}

typedef struct {
    DaemonApp *app;
    GumQuickPromise *promise;
} TempReadReq;

static void temp_read_req_free(gpointer ud) {
    TempReadReq *req = ud;
    g_clear_pointer(&req->promise, gum_quick_promise_unref);
    g_free(req);
}

static gboolean finish_temp_read(gpointer ud) {
    TempReadReq *req = ud;
    gdouble temp_c = 42.5;
    GVariant *profile = g_hash_table_lookup(req->app->metrics, "profile");
    if (profile != NULL && g_variant_is_of_type(profile, G_VARIANT_TYPE_STRING)) {
        const gchar *p = g_variant_get_string(profile, NULL);
        if (g_strcmp0(p, "performance") == 0)
            temp_c = 58.5;
        else if (g_strcmp0(p, "powersave") == 0)
            temp_c = 36.0;
    }
    gum_quick_promise_resolve(req->promise, g_variant_new_double(temp_c));
    return G_SOURCE_REMOVE;
}

static JSValue host_ctl_read_hardware_temp(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    GumQuickPromise *promise = NULL;
    JSValue js_promise = gum_quick_call_new_promise(call, NULL, &promise);
    if (promise == NULL)
        return js_promise;

    TempReadReq *req = g_new0(TempReadReq, 1);
    req->app = svc->app;
    req->promise = promise;
    attach_timeout_on_ctx(svc->app->ctx, 5, finish_temp_read, req,
                          temp_read_req_free, NULL);
    return js_promise;
}

static JSValue host_ctl_log(GumQuickCall *call, gpointer ud) {
    ServiceEntry *svc = ud;
    const gchar *msg = NULL;
    if (!gum_quick_call_parse_args(call, "s", &msg))
        return JS_EXCEPTION;
    if (svc->app->serve_mode) {
        printf("[%s] %s\n", svc->name, msg);
        fflush(stdout);
    }
    return JS_UNDEFINED;
}

static const GumQuickFuncDef k_host_ctl[] = {
    GUM_QUICK_FUNC("_registerMeta",    host_ctl_register_meta,      2),
    GUM_QUICK_FUNC("_registerPath",    host_ctl_register_path,      1),
    GUM_QUICK_FUNC("_markReady",       host_ctl_mark_ready,         0),
    GUM_QUICK_FUNC("_markFailed",      host_ctl_mark_failed,        1),
    GUM_QUICK_FUNC("_reportFault",     host_ctl_report_fault,       2),
    GUM_QUICK_FUNC("_resetFaults",     host_ctl_reset_faults,       0),
    GUM_QUICK_FUNC("setMetric",        host_ctl_set_metric,         2),
    GUM_QUICK_FUNC("getMetrics",       host_ctl_get_metrics,        0),
    GUM_QUICK_FUNC("on",               host_ctl_on,                 2),
    GUM_QUICK_FUNC("_off",             host_ctl_off,                1),
    GUM_QUICK_FUNC("emit",             host_ctl_emit,               2),
    GUM_QUICK_FUNC("readHardwareTemp", host_ctl_read_hardware_temp, 0),
    GUM_QUICK_FUNC("log",              host_ctl_log,                1),
    GUM_QUICK_FUNC_END,
};

/* ── Service start / reload / stop / GFileMonitor reconciliation ────────── */

typedef void (*ServiceOpDoneFunc)(gboolean ok, gpointer ud);

typedef struct {
    gchar *new_hash;
    gchar *detail;
    ServiceOpDoneFunc on_done;
    gpointer ud;
    GDestroyNotify destroy;
} StartServiceCtx;

static void start_service_ctx_free(gpointer p) {
    StartServiceCtx *sc = p;
    if (sc->destroy != NULL)
        sc->destroy(sc->ud);
    g_free(sc->new_hash);
    g_free(sc->detail);
    g_free(sc);
}

static gboolean start_service_launch(ServiceEntry *svc, const gchar *new_hash,
                                     const gchar *detail) {
    DaemonApp *app = svc->app;
    GError *err = NULL;

    g_clear_pointer(&svc->last_error, g_free);
    gchar *detail_copy = g_strdup(detail != NULL ? detail : "started");
    g_free(svc->pending_detail);
    svc->pending_detail = detail_copy;
    svc->fault_count = 0;
    svc->consecutive_faults = 0;
    svc->max_faults = DEFAULT_MAX_FAULTS;
    svc->status = SVC_STARTING;

    if (new_hash != NULL) {
        gchar *hash_copy = g_strdup(new_hash);
        g_free(svc->source_hash);
        svc->source_hash = hash_copy;
        svc->revision++;
    } else if (svc->source_hash == NULL) {
        svc->source_hash = compute_file_sha256(svc->file_path, &err);
        if (svc->source_hash == NULL)
            goto fail;
        svc->revision++;
    }

    /* Bind every sub-service VM onto the host's single GMainContext (0 extra threads, 0 locks). */
    svc->vm = gum_quick_vm_new(app->ctx, &err);
    if (svc->vm == NULL)
        goto fail;

    gum_quick_vm_set_log_handler(svc->vm, on_service_log, svc, NULL);
    gum_quick_vm_set_error_handler(svc->vm, on_service_error, svc, NULL);
    gum_quick_vm_register_module(svc->vm, "HostCtl", k_host_ctl, svc, NULL);
    gum_quick_vm_set_global(svc->vm, "HostCtl.basePath",
                          g_variant_new_string(BASE_PATH), NULL);
    gum_quick_vm_set_global(svc->vm, "HostCtl.file",
                          g_variant_new_string(svc->file_path), NULL);
    gum_quick_vm_set_global(svc->vm, "HostCtl.busType",
                          g_variant_new_string(app->bus_type == G_BUS_TYPE_SYSTEM
                                               ? "system" : "session"),
                          NULL);

    if (!gum_quick_vm_exec(svc->vm, k_plugin_bootstrap_js, "<plugin-bootstrap>", &err))
        goto fail;

    return TRUE;

fail:
    close_service_vm_async(svc, FALSE, NULL, NULL, NULL);
    svc->fault_count++;
    svc->status = SVC_FAILED;
    svc->last_error = g_strdup_printf("init: %s",
                                      err ? err->message : "failed to load service");
    g_clear_error(&err);
    if (app->serve_mode) {
        fprintf(stderr, "[08_modular_daemon_c] failed '%s': %s\n",
                svc->name, svc->last_error);
    }
    emit_state_changed(app, svc, svc->last_error);
    return FALSE;
}

static void on_start_close_done(ServiceEntry *svc, gpointer ud) {
    StartServiceCtx *sc = ud;
    if (svc->app->shutting_down) {
        if (sc->on_done != NULL)
            sc->on_done(FALSE, sc->ud);
        return;
    }
    if (svc->vm != NULL || svc->closing) {
        /* An earlier queued waiter started or is closing a VM; serialize behind it. */
        StartServiceCtx *next = g_new0(StartServiceCtx, 1);
        next->new_hash = g_steal_pointer(&sc->new_hash);
        next->detail = g_steal_pointer(&sc->detail);
        next->on_done = sc->on_done;
        next->ud = sc->ud;
        next->destroy = sc->destroy;
        sc->on_done = NULL;
        sc->ud = NULL;
        sc->destroy = NULL;
        close_service_vm_async(svc, TRUE, on_start_close_done, next,
                               start_service_ctx_free);
        return;
    }
    gboolean ok = start_service_launch(svc, sc->new_hash, sc->detail);
    if (sc->on_done != NULL)
        sc->on_done(ok, sc->ud);
}

static void start_service_async(ServiceEntry *svc, const gchar *new_hash,
                                const gchar *detail,
                                ServiceOpDoneFunc on_done, gpointer ud,
                                GDestroyNotify destroy) {
    StartServiceCtx *sc = g_new0(StartServiceCtx, 1);
    sc->new_hash = g_strdup(new_hash);
    sc->detail = g_strdup(detail);
    sc->on_done = on_done;
    sc->ud = ud;
    sc->destroy = destroy;
    close_service_vm_async(svc, TRUE, on_start_close_done, sc,
                           start_service_ctx_free);
}

typedef struct {
    ServiceStatus next_status;
    gchar *detail;
    ServiceOpDoneFunc on_done;
    gpointer ud;
    GDestroyNotify destroy;
} StopServiceCtx;

static void stop_service_ctx_free(gpointer p) {
    StopServiceCtx *sc = p;
    if (sc->destroy != NULL)
        sc->destroy(sc->ud);
    g_free(sc->detail);
    g_free(sc);
}

static void on_stop_close_done(ServiceEntry *svc, gpointer ud) {
    StopServiceCtx *sc = ud;
    if (svc->app->shutting_down) {
        if (sc->on_done != NULL)
            sc->on_done(FALSE, sc->ud);
        return;
    }
    if (svc->vm != NULL || svc->closing) {
        /* An earlier queued waiter restarted or is closing the VM; serialize behind it. */
        StopServiceCtx *next = g_new0(StopServiceCtx, 1);
        next->next_status = sc->next_status;
        next->detail = g_steal_pointer(&sc->detail);
        next->on_done = sc->on_done;
        next->ud = sc->ud;
        next->destroy = sc->destroy;
        sc->on_done = NULL;
        sc->ud = NULL;
        sc->destroy = NULL;
        close_service_vm_async(svc, TRUE, on_stop_close_done, next,
                               stop_service_ctx_free);
        return;
    }
    svc->status = sc->next_status;
    emit_state_changed(svc->app, svc, sc->detail);
    if (sc->on_done != NULL)
        sc->on_done(TRUE, sc->ud);
}

static void stop_service_async(ServiceEntry *svc, ServiceStatus next_status,
                               const gchar *detail,
                               ServiceOpDoneFunc on_done, gpointer ud,
                               GDestroyNotify destroy) {
    if (svc->status == next_status && svc->vm == NULL) {
        if (on_done != NULL)
            on_done(FALSE, ud);
        if (destroy != NULL)
            destroy(ud);
        return;
    }
    StopServiceCtx *sc = g_new0(StopServiceCtx, 1);
    sc->next_status = next_status;
    sc->detail = g_strdup(detail);
    sc->on_done = on_done;
    sc->ud = ud;
    sc->destroy = destroy;
    close_service_vm_async(svc, TRUE, on_stop_close_done, sc,
                           stop_service_ctx_free);
}

static ServiceEntry *create_service_entry(DaemonApp *app, const gchar *file_path) {
    gchar *initial_name = stem_from_path(file_path);
    if (g_hash_table_contains(app->by_name, initial_name)) {
        gchar *unique = g_strdup_printf("%s#%d", initial_name, ++app->name_seq);
        g_free(initial_name);
        initial_name = unique;
    }

    ServiceEntry *svc = g_new0(ServiceEntry, 1);
    svc->ref_count = 1;
    svc->app = app;
    svc->name = initial_name;
    svc->file_path = g_canonicalize_filename(file_path, NULL);
    svc->exported_paths = g_ptr_array_new_with_free_func(g_free);
    svc->max_faults = DEFAULT_MAX_FAULTS;
    svc->status = SVC_STOPPED;

    g_hash_table_insert(app->by_name, svc->name, svc);
    g_hash_table_insert(app->by_file, svc->file_path, svc);
    return svc;
}

typedef enum {
    RECONCILE_REMOVE,
    RECONCILE_START,
} ReconcileOpKind;

typedef struct {
    ReconcileOpKind kind;
    ServiceEntry *svc;
    gchar *hash;
    gchar *detail;
} ReconcileStep;

typedef struct {
    DaemonApp *app;
    GPtrArray *steps;
    guint index;
} ReconcileState;

static void reconcile_step_free(gpointer p) {
    ReconcileStep *step = p;
    g_clear_pointer(&step->svc, service_entry_unref);
    g_free(step->hash);
    g_free(step->detail);
    g_free(step);
}

static void reconcile_directory(DaemonApp *app);
static void reconcile_run_next(ReconcileState *rs);

static void on_reconcile_remove_done(gboolean ok, gpointer ud) {
    (void)ok;
    ReconcileState *rs = ud;
    DaemonApp *app = rs->app;
    if (app->shutting_down) {
        rs->index = rs->steps->len;
        reconcile_run_next(rs);
        return;
    }
    ReconcileStep *step = g_ptr_array_index(rs->steps, rs->index);
    ServiceEntry *svc = step->svc;

    if (app->serve_mode) {
        printf("[08_modular_daemon_c] removed '%s'\n", svc->name);
        fflush(stdout);
    }
    g_hash_table_remove(app->by_file, svc->file_path);
    g_hash_table_remove(app->by_name, svc->name);

    rs->index++;
    reconcile_run_next(rs);
}

static void on_reconcile_start_done(gboolean ok, gpointer ud) {
    (void)ok;
    ReconcileState *rs = ud;
    rs->index++;
    reconcile_run_next(rs);
}

static void reconcile_run_next(ReconcileState *rs) {
    DaemonApp *app = rs->app;

    if (app->shutting_down || rs->index >= rs->steps->len) {
        g_ptr_array_unref(rs->steps);
        g_free(rs);
        app->reconciling = FALSE;
        if (app->reconcile_again && !app->shutting_down) {
            app->reconcile_again = FALSE;
            reconcile_directory(app);
        }
        return;
    }

    ReconcileStep *step = g_ptr_array_index(rs->steps, rs->index);
    if (step->kind == RECONCILE_REMOVE) {
        stop_service_async(step->svc, SVC_REMOVED, "file removed",
                           on_reconcile_remove_done, rs, NULL);
    } else {
        start_service_async(step->svc, step->hash, step->detail,
                            on_reconcile_start_done, rs, NULL);
    }
}

static void reconcile_directory(DaemonApp *app) {
    if (app->shutting_down)
        return;
    if (app->reconciling) {
        app->reconcile_again = TRUE;
        return;
    }

    app->reconciling = TRUE;
    app->reconcile_again = FALSE;

    GHashTable *disk = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GDir *dir = g_dir_open(app->services_dir, 0, NULL);
    if (dir != NULL) {
        const gchar *name;
        while ((name = g_dir_read_name(dir)) != NULL) {
            if (!is_service_filename(name))
                continue;
            gchar *raw = g_build_filename(app->services_dir, name, NULL);
            gchar *full = g_canonicalize_filename(raw, NULL);
            g_free(raw);
            if (!g_file_test(full, G_FILE_TEST_IS_REGULAR)) {
                g_free(full);
                continue;
            }
            gchar *hash = compute_file_sha256(full, NULL);
            if (hash != NULL)
                g_hash_table_insert(disk, full, hash);
            else
                g_free(full);
        }
        g_dir_close(dir);
    }

    ReconcileState *rs = g_new0(ReconcileState, 1);
    rs->app = app;
    rs->steps = g_ptr_array_new_with_free_func(reconcile_step_free);

    /* 1. Queue stop+remove for services whose files were deleted or moved out. */
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, app->by_file);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        if (!g_hash_table_contains(disk, k)) {
            ReconcileStep *step = g_new0(ReconcileStep, 1);
            step->kind = RECONCILE_REMOVE;
            step->svc = service_entry_ref((ServiceEntry *)v);
            g_ptr_array_add(rs->steps, step);
        }
    }

    /* 2. Queue starts and hot-reloads in deterministic sorted path order. */
    GList *paths = g_hash_table_get_keys(disk);
    paths = g_list_sort(paths, (GCompareFunc)g_strcmp0);
    for (GList *l = paths; l != NULL; l = l->next) {
        const gchar *file_path = l->data;
        const gchar *hash = g_hash_table_lookup(disk, file_path);
        ServiceEntry *svc = g_hash_table_lookup(app->by_file, file_path);
        if (svc == NULL) {
            svc = create_service_entry(app, file_path);
            ReconcileStep *step = g_new0(ReconcileStep, 1);
            step->kind = RECONCILE_START;
            step->svc = service_entry_ref(svc);
            step->hash = g_strdup(hash);
            step->detail = g_strdup("started");
            g_ptr_array_add(rs->steps, step);
        } else if (g_strcmp0(svc->source_hash, hash) != 0) {
            ReconcileStep *step = g_new0(ReconcileStep, 1);
            step->kind = RECONCILE_START;
            step->svc = service_entry_ref(svc);
            step->hash = g_strdup(hash);
            step->detail = g_strdup("reloaded");
            g_ptr_array_add(rs->steps, step);
        }
    }
    g_list_free(paths);
    g_hash_table_unref(disk);

    reconcile_run_next(rs);
}

static gboolean on_watch_debounce(gpointer ud) {
    DaemonApp *app = ud;
    app->debounce_src_id = 0;
    reconcile_directory(app);
    return G_SOURCE_REMOVE;
}

static void on_dir_changed(GFileMonitor *monitor, GFile *file, GFile *other_file,
                           GFileMonitorEvent event_type, gpointer ud) {
    (void)monitor;
    (void)event_type;
    DaemonApp *app = ud;
    if (app->shutting_down)
        return;

    gchar *b1 = file != NULL ? g_file_get_basename(file) : NULL;
    gchar *b2 = other_file != NULL ? g_file_get_basename(other_file) : NULL;
    gboolean relevant = is_service_filename(b1) || is_service_filename(b2);
    g_free(b1);
    g_free(b2);
    if (!relevant)
        return;

    cancel_source_on_ctx(app->ctx, &app->debounce_src_id);
    attach_timeout_on_ctx(app->ctx, WATCH_DEBOUNCE_MS, on_watch_debounce,
                          app, NULL, &app->debounce_src_id);
}

static gboolean start_watching_directory(DaemonApp *app, GError **error) {
    GFile *dir = g_file_new_for_path(app->services_dir);
    app->monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES,
                                            NULL, error);
    g_object_unref(dir);
    if (app->monitor == NULL)
        return FALSE;

    g_signal_connect(app->monitor, "changed", G_CALLBACK(on_dir_changed), app);
    if (app->serve_mode) {
        printf("[08_modular_daemon_c] watching %s\n", app->services_dir);
        fflush(stdout);
    }
    return TRUE;
}

/* ── C-side D-Bus Control Plane (/org/gumqjs/Daemon) ────────────────────── */

static GVariant *build_str_array(GPtrArray *arr) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    for (guint i = 0; i < arr->len; i++)
        g_variant_builder_add(&b, "s", (const gchar *)g_ptr_array_index(arr, i));
    return g_variant_builder_end(&b);
}

static GVariant *build_service_info(ServiceEntry *svc) {
    GVariantDict d;
    g_variant_dict_init(&d, NULL);
    g_variant_dict_insert(&d, "name", "s", svc->name);
    g_variant_dict_insert(&d, "status", "s", status_to_string(svc->status));
    g_variant_dict_insert(&d, "revision", "i", svc->revision);
    g_variant_dict_insert(&d, "faultCount", "i", svc->fault_count);
    g_variant_dict_insert(&d, "consecutiveFaults", "i", svc->consecutive_faults);
    g_variant_dict_insert(&d, "maxFaults", "i", svc->max_faults);
    g_variant_dict_insert(&d, "lastError", "s", svc->last_error ? svc->last_error : "");
    g_variant_dict_insert_value(&d, "exportedPaths", build_str_array(svc->exported_paths));
    return g_variant_dict_end(&d);
}

static GVariant *build_daemon_status(DaemonApp *app) {
    gint running = 0, failed = 0, faulted = 0;
    GPtrArray *paths = g_ptr_array_new();
    g_ptr_array_add(paths, (gpointer)BASE_PATH);

    GHashTableIter iter;
    gpointer v;
    g_hash_table_iter_init(&iter, app->by_name);
    while (g_hash_table_iter_next(&iter, NULL, &v)) {
        ServiceEntry *svc = v;
        if (svc->status == SVC_RUNNING) running++;
        else if (svc->status == SVC_FAILED) failed++;
        else if (svc->status == SVC_FAULTED) faulted++;
        for (guint i = 0; i < svc->exported_paths->len; i++)
            g_ptr_array_add(paths, g_ptr_array_index(svc->exported_paths, i));
    }

    GVariantDict d;
    g_variant_dict_init(&d, NULL);
    g_variant_dict_insert(&d, "busName", "s", app->bus_name);
    g_variant_dict_insert(&d, "host", "s", g_get_host_name());
    g_variant_dict_insert(&d, "pid", "i", (gint)getpid());
    g_variant_dict_insert(&d, "watching", "b", app->monitor != NULL);
    g_variant_dict_insert(&d, "serviceCount", "i", (gint)g_hash_table_size(app->by_name));
    g_variant_dict_insert(&d, "runningCount", "i", running);
    g_variant_dict_insert(&d, "failedCount", "i", failed);
    g_variant_dict_insert(&d, "faultedCount", "i", faulted);
    g_variant_dict_insert_value(&d, "exportedPaths", build_str_array(paths));

    g_ptr_array_unref(paths);
    return g_variant_dict_end(&d);
}

static void on_dbus_bool_reply_done(gboolean ok, gpointer ud) {
    GDBusMethodInvocation *inv = ud;
    g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", ok));
}

static void on_daemon_method_call(GDBusConnection *conn, const gchar *sender,
                                  const gchar *obj_path, const gchar *iface,
                                  const gchar *method, GVariant *params,
                                  GDBusMethodInvocation *inv, gpointer ud) {
    (void)conn; (void)sender; (void)obj_path; (void)iface;
    DaemonApp *app = ud;

    if (g_strcmp0(method, "ListServices") == 0) {
        GList *keys = g_hash_table_get_keys(app->by_name);
        keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (GList *l = keys; l != NULL; l = l->next)
            g_variant_builder_add(&b, "s", (const gchar *)l->data);
        g_list_free(keys);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@as)",
                                              g_variant_builder_end(&b)));
        return;
    }

    if (g_strcmp0(method, "GetStatus") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@a{sv})",
                                              build_daemon_status(app)));
        return;
    }

    if (g_strcmp0(method, "GetServiceInfo") == 0) {
        const gchar *name = NULL;
        g_variant_get(params, "(&s)", &name);
        ServiceEntry *svc = g_hash_table_lookup(app->by_name, name);
        if (svc == NULL) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                G_DBUS_ERROR_INVALID_ARGS, "unknown service '%s'", name);
            return;
        }
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@a{sv})",
                                              build_service_info(svc)));
        return;
    }

    if (g_strcmp0(method, "StopService") == 0) {
        const gchar *name = NULL;
        g_variant_get(params, "(&s)", &name);
        ServiceEntry *svc = g_hash_table_lookup(app->by_name, name);
        if (svc == NULL) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                G_DBUS_ERROR_INVALID_ARGS, "unknown service '%s'", name);
            return;
        }
        stop_service_async(svc, SVC_STOPPED, "stopped by control",
                           on_dbus_bool_reply_done, g_object_ref(inv),
                           g_object_unref);
        return;
    }

    if (g_strcmp0(method, "RestartService") == 0) {
        const gchar *name = NULL;
        g_variant_get(params, "(&s)", &name);
        ServiceEntry *svc = g_hash_table_lookup(app->by_name, name);
        if (svc == NULL) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                G_DBUS_ERROR_INVALID_ARGS, "unknown service '%s'", name);
            return;
        }
        gchar *disk_hash = compute_file_sha256(svc->file_path, NULL);
        const gchar *next_hash = (disk_hash != NULL && g_strcmp0(disk_hash, svc->source_hash) != 0)
            ? disk_hash : NULL;
        start_service_async(svc, next_hash, "restarted",
                            on_dbus_bool_reply_done, g_object_ref(inv),
                            g_object_unref);
        g_free(disk_hash);
        return;
    }

    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method '%s'", method);
}

static const GDBusInterfaceVTable k_daemon_vtable = {
    .method_call = on_daemon_method_call,
};

static gboolean wait_for_initial_services(DaemonApp *app) {
    gint64 deadline = g_get_monotonic_time() + (gint64)STARTUP_WAIT_MS * 1000;
    while (g_get_monotonic_time() < deadline) {
        gboolean any_starting = FALSE;
        GHashTableIter iter;
        gpointer v;
        g_hash_table_iter_init(&iter, app->by_name);
        while (g_hash_table_iter_next(&iter, NULL, &v)) {
            if (((ServiceEntry *)v)->status == SVC_STARTING)
                any_starting = TRUE;
        }
        if (!any_starting)
            return TRUE;
        g_main_context_iteration(app->ctx, TRUE);
    }
    return FALSE;
}

static void on_bus_name_acquired(GDBusConnection *conn, const gchar *name, gpointer ud) {
    (void)conn; (void)name;
    ((DaemonApp *)ud)->name_acquired = TRUE;
}

static void on_bus_name_lost(GDBusConnection *conn, const gchar *name, gpointer ud) {
    (void)conn; (void)name;
    DaemonApp *app = ud;
    app->name_failed = TRUE;
    if (app->serve_mode)
        g_main_loop_quit(app->loop);
}

static gboolean on_unix_shutdown_signal(gpointer ud) {
    DaemonApp *app = ud;
    if (app->serve_mode) {
        printf("[08_modular_daemon_c] received shutdown signal, stopping\n");
        fflush(stdout);
    }
    g_main_loop_quit(app->loop);
    return G_SOURCE_REMOVE;
}

/* ── Self-test worker thread (acts like an external D-Bus client) ───────── */

static void on_test_state_signal(GDBusConnection *conn, const gchar *sender,
                                 const gchar *path, const gchar *iface,
                                 const gchar *sig, GVariant *params, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)sig;
    DaemonApp *app = ud;
    const gchar *name = NULL, *status = NULL, *detail = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &status, &detail);

    g_mutex_lock(&app->test_mutex);
    g_ptr_array_add(app->state_events, g_strdup_printf("%s|%s|%s", name, status, detail));
    g_cond_broadcast(&app->test_cond);
    g_mutex_unlock(&app->test_mutex);
}

static void on_test_profile_signal(GDBusConnection *conn, const gchar *sender,
                                   const gchar *path, const gchar *iface,
                                   const gchar *sig, GVariant *params, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)sig; (void)params;
    DaemonApp *app = ud;
    g_mutex_lock(&app->test_mutex);
    app->profile_signals++;
    g_cond_broadcast(&app->test_cond);
    g_mutex_unlock(&app->test_mutex);
}

static gboolean wait_for_state_event(DaemonApp *app, guint *cursor,
                                     const gchar *name, const gchar *status,
                                     const gchar *detail) {
    gint64 end = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    gchar *prefix = detail != NULL
        ? g_strdup_printf("%s|%s|%s", name, status, detail)
        : g_strdup_printf("%s|%s|", name, status);
    gsize plen = strlen(prefix);
    gboolean found = FALSE;

    g_mutex_lock(&app->test_mutex);
    while (!found) {
        for (guint i = *cursor; i < app->state_events->len; i++) {
            const gchar *ev = g_ptr_array_index(app->state_events, i);
            gboolean match = detail != NULL
                ? (strcmp(ev, prefix) == 0)
                : (strncmp(ev, prefix, plen) == 0);
            if (match) {
                *cursor = i + 1;
                found = TRUE;
                break;
            }
        }
        if (found)
            break;
        if (!g_cond_wait_until(&app->test_cond, &app->test_mutex, end))
            break;
    }
    g_mutex_unlock(&app->test_mutex);
    g_free(prefix);
    return found;
}

static GVariant *dbus_call_ok(DaemonApp *app, const gchar *path, const gchar *iface,
                              const gchar *method, GVariant *params) {
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(app->bus, app->bus_name, path,
        iface, method, params, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    g_assert_no_error(err);
    g_assert_nonnull(res);
    return res;
}

static void dbus_call_expect_error(DaemonApp *app, const gchar *path,
                                   const gchar *iface, const gchar *method,
                                   GVariant *params) {
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(app->bus, app->bus_name, path,
        iface, method, params, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    g_assert_null(res);
    g_assert_nonnull(err);
    g_clear_error(&err);
}

static gboolean lookup_int64_field(GVariant *dict, const gchar *key, gint64 *out) {
    gint32 v32 = 0;
    if (g_variant_lookup(dict, key, "x", out))
        return TRUE;
    if (g_variant_lookup(dict, key, "i", &v32)) {
        *out = v32;
        return TRUE;
    }
    return FALSE;
}

static void write_file_atomic_or_die(const gchar *path, const gchar *content) {
    GError *err = NULL;
    gboolean ok = g_file_set_contents(path, content, -1, &err);
    g_assert_no_error(err);
    g_assert_true(ok);
}

static gpointer restart_slow_exit_worker(gpointer ud) {
    DaemonApp *app = ud;
    GVariant *r = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "RestartService",
                               g_variant_new("(s)", "slow_exit"));
    gboolean ok = FALSE;
    g_variant_get(r, "(b)", &ok);
    g_assert_true(ok);
    g_variant_unref(r);
    return NULL;
}

static gpointer run_self_test_thread(gpointer ud) {
    DaemonApp *app = ud;
    guint cursor = 0;

    /* 1. Verify the shared services plugins booted cleanly into 3 isolated VMs */
    GVariant *res = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "ListServices", NULL);
    GVariant *arr = g_variant_get_child_value(res, 0);
    gsize n_svcs = 0;
    const gchar **svcs = g_variant_get_strv(arr, &n_svcs);
    g_assert_cmpuint(n_svcs, ==, 3);
    g_assert_cmpstr(svcs[0], ==, "led");
    g_assert_cmpstr(svcs[1], ==, "power");
    g_assert_cmpstr(svcs[2], ==, "telemetry");
    g_free(svcs);
    g_variant_unref(arr);
    g_variant_unref(res);

    res = dbus_call_ok(app, BASE_PATH, "org.freedesktop.DBus.Introspectable",
                       "Introspect", NULL);
    const gchar *xml = NULL;
    g_variant_get(res, "(&s)", &xml);
    g_assert_nonnull(strstr(xml, "name=\"Led\""));
    g_assert_nonnull(strstr(xml, "name=\"Power\""));
    g_assert_nonnull(strstr(xml, "name=\"Telemetry\""));
    g_variant_unref(res);

    /* 2. GFileMonitor hot-add -> hot-reload (v1 -> v2) -> broken edit -> recovery (v3) -> remove */
    gchar *hot_path = g_build_filename(app->services_dir, "hot_echo.js", NULL);
    const gchar *hot_v1 =
        "export const name = 'hot_echo';\n"
        "const IFACE = 'org.gumqjs.HotEcho1';\n"
        "const XML = `<node><interface name='${IFACE}'><method name='Echo'>"
        "<arg type='s' name='msg' direction='in'/><arg type='s' name='reply' direction='out'/>"
        "</method></interface></node>`;\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/HotEcho`, XML, { [IFACE]: { methods: { Echo: m => 'v1:' + m } } });\n"
        "}\n"
        "export async function exit(ctx) {\n"
        "  await sleep(2);\n"
        "  const n = ctx.getMetrics().hotEchoExits || 0;\n"
        "  ctx.setMetric('hotEchoExits', n + 1);\n"
        "}\n";
    const gchar *hot_v2 =
        "export const name = 'hot_echo';\n"
        "const IFACE = 'org.gumqjs.HotEcho1';\n"
        "const XML = `<node><interface name='${IFACE}'><method name='Echo'>"
        "<arg type='s' name='msg' direction='in'/><arg type='s' name='reply' direction='out'/>"
        "</method></interface></node>`;\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/HotEcho`, XML, { [IFACE]: { methods: { Echo: m => 'v2:' + m } } });\n"
        "}\n"
        "export async function exit(ctx) {\n"
        "  await sleep(2);\n"
        "  const n = ctx.getMetrics().hotEchoExits || 0;\n"
        "  ctx.setMetric('hotEchoExits', n + 1);\n"
        "}\n";
    const gchar *hot_v3 =
        "export const name = 'hot_echo';\n"
        "const IFACE = 'org.gumqjs.HotEcho1';\n"
        "const XML = `<node><interface name='${IFACE}'><method name='Echo'>"
        "<arg type='s' name='msg' direction='in'/><arg type='s' name='reply' direction='out'/>"
        "</method></interface></node>`;\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/HotEcho`, XML, { [IFACE]: { methods: { Echo: m => 'v3:' + m } } });\n"
        "}\n"
        "export async function exit(ctx) {\n"
        "  await sleep(2);\n"
        "  const n = ctx.getMetrics().hotEchoExits || 0;\n"
        "  ctx.setMetric('hotEchoExits', n + 1);\n"
        "}\n";

    write_file_atomic_or_die(hot_path, hot_v1);
    g_assert_true(wait_for_state_event(app, &cursor, "hot_echo", "running", "started"));
    res = dbus_call_ok(app, BASE_PATH "/HotEcho", "org.gumqjs.HotEcho1", "Echo",
                       g_variant_new("(s)", "hi"));
    const gchar *reply = NULL;
    g_variant_get(res, "(&s)", &reply);
    g_assert_cmpstr(reply, ==, "v1:hi");
    g_variant_unref(res);

    write_file_atomic_or_die(hot_path, hot_v2);
    g_assert_true(wait_for_state_event(app, &cursor, "hot_echo", "running", "reloaded"));
    res = dbus_call_ok(app, BASE_PATH "/HotEcho", "org.gumqjs.HotEcho1", "Echo",
                       g_variant_new("(s)", "hi"));
    g_variant_get(res, "(&s)", &reply);
    g_assert_cmpstr(reply, ==, "v2:hi");
    g_variant_unref(res);

    write_file_atomic_or_die(hot_path, "export const broken = {{{;\n");
    g_assert_true(wait_for_state_event(app, &cursor, "hot_echo", "failed", NULL));
    dbus_call_expect_error(app, BASE_PATH "/HotEcho", "org.gumqjs.HotEcho1", "Echo",
                           g_variant_new("(s)", "hi"));

    write_file_atomic_or_die(hot_path, hot_v3);
    g_assert_true(wait_for_state_event(app, &cursor, "hot_echo", "running", "reloaded"));
    res = dbus_call_ok(app, BASE_PATH "/HotEcho", "org.gumqjs.HotEcho1", "Echo",
                       g_variant_new("(s)", "ok"));
    g_variant_get(res, "(&s)", &reply);
    g_assert_cmpstr(reply, ==, "v3:ok");
    g_variant_unref(res);

    g_assert_cmpint(g_remove(hot_path), ==, 0);
    g_assert_true(wait_for_state_event(app, &cursor, "hot_echo", "removed", NULL));
    dbus_call_expect_error(app, BASE_PATH "/HotEcho", "org.gumqjs.HotEcho1", "Echo",
                           g_variant_new("(s)", "bye"));
    g_free(hot_path);

    /* 3. Per-VM fault isolation: syntax, partial-init, bad listener, raw timer & Process.exit */
    gchar *f_syntax = g_build_filename(app->services_dir, "broken_syntax.js", NULL);
    gchar *f_init   = g_build_filename(app->services_dir, "broken_init.js", NULL);
    gchar *f_listen = g_build_filename(app->services_dir, "bad_listener.js", NULL);
    gchar *f_timer  = g_build_filename(app->services_dir, "flapping_timer.js", NULL);
    gchar *f_exit   = g_build_filename(app->services_dir, "exiting_svc.js", NULL);

    write_file_atomic_or_die(f_syntax, "export const x = {{{;\n");
    g_assert_true(wait_for_state_event(app, &cursor, "broken_syntax", "failed", NULL));

    write_file_atomic_or_die(f_init,
        "export const name = 'broken_init';\n"
        "const XML = \"<node><interface name='org.gumqjs.Broken1'><method name='Ping'/></interface></node>\";\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/BrokenInit`, XML, { 'org.gumqjs.Broken1': { methods: { Ping() {} } } });\n"
        "  throw new Error('init boom');\n"
        "}\n");
    g_assert_true(wait_for_state_event(app, &cursor, "broken_init", "failed", NULL));
    dbus_call_expect_error(app, BASE_PATH "/BrokenInit", "org.gumqjs.Broken1", "Ping", NULL);

    write_file_atomic_or_die(f_exit,
        "export const name = 'exiting_svc';\n"
        "export function init() { Process.exit(42); }\n");
    g_assert_true(wait_for_state_event(app, &cursor, "exiting_svc", "failed", NULL));

    write_file_atomic_or_die(f_listen,
        "export const name = 'bad_listener';\n"
        "export const maxFaults = 1;\n"
        "const XML = \"<node><interface name='org.gumqjs.BadListener1'><method name='Ping'/></interface></node>\";\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/BadListener`, XML, { 'org.gumqjs.BadListener1': { methods: { Ping() {} } } });\n"
        "  ctx.on('power:profile', () => { throw new Error('listener boom'); });\n"
        "}\n");
    g_assert_true(wait_for_state_event(app, &cursor, "bad_listener", "running", NULL));

    /* Even a raw unmanaged setInterval throw is caught per-VM and auto-quarantined! */
    write_file_atomic_or_die(f_timer,
        "export const name = 'flapping_timer';\n"
        "export const maxFaults = 2;\n"
        "const XML = \"<node><interface name='org.gumqjs.Flapping1'><method name='Ping'/></interface></node>\";\n"
        "export function init(ctx) {\n"
        "  ctx.exportObject(`${ctx.basePath}/Flapping`, XML, { 'org.gumqjs.Flapping1': { methods: { Ping() {} } } });\n"
        "  setInterval(() => { throw new Error('raw interval boom'); }, 10);\n"
        "}\n");
    g_assert_true(wait_for_state_event(app, &cursor, "flapping_timer", "faulted", NULL));
    dbus_call_expect_error(app, BASE_PATH "/Flapping", "org.gumqjs.Flapping1", "Ping", NULL);
    res = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "GetServiceInfo",
                       g_variant_new("(s)", "flapping_timer"));
    GVariant *finfo = g_variant_get_child_value(res, 0);
    const gchar *flast = NULL;
    g_assert_true(g_variant_lookup(finfo, "lastError", "&s", &flast));
    g_assert_nonnull(strstr(flast, "raw interval boom"));
    g_variant_unref(finfo);
    g_variant_unref(res);

    /* 4. Cross-VM ctx.emit: Power -> Led sync succeeds while bad_listener auto-quarantines */
    res = dbus_call_ok(app, BASE_PATH "/Power", "org.gumqjs.Power1", "SetProfile",
                       g_variant_new("(s)", "performance"));
    GVariant *pdict = g_variant_get_child_value(res, 0);
    const gchar *prof = NULL;
    gint64 seq = 0;
    g_assert_true(g_variant_lookup(pdict, "profile", "&s", &prof));
    g_assert_cmpstr(prof, ==, "performance");
    g_assert_true(lookup_int64_field(pdict, "seq", &seq));
    g_assert_cmpint(seq, ==, 1);
    g_variant_unref(pdict);
    g_variant_unref(res);

    g_assert_true(wait_for_state_event(app, &cursor, "bad_listener", "faulted", NULL));
    dbus_call_expect_error(app, BASE_PATH "/BadListener", "org.gumqjs.BadListener1", "Ping", NULL);

    res = dbus_call_ok(app, BASE_PATH "/Led", "org.freedesktop.DBus.Properties", "Get",
                       g_variant_new("(ss)", "org.gumqjs.Led1", "Brightness"));
    GVariant *bval = NULL;
    g_variant_get(res, "(v)", &bval);
    g_assert_cmpuint(g_variant_get_uint32(bval), ==, 100);
    g_variant_unref(bval);
    g_variant_unref(res);

    /* 5. Native C async Promise (ctx.host.readHardwareTemp) + Stop/Restart single VM */
    res = dbus_call_ok(app, BASE_PATH "/Led", "org.gumqjs.Led1", "SetBrightness",
                       g_variant_new("(u)", 70));
    guint32 applied = 0;
    g_variant_get(res, "(u)", &applied);
    g_assert_cmpuint(applied, ==, 70);
    g_variant_unref(res);

    res = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "StopService",
                       g_variant_new("(s)", "telemetry"));
    gboolean stopped = FALSE;
    g_variant_get(res, "(b)", &stopped);
    g_assert_true(stopped);
    g_variant_unref(res);
    dbus_call_expect_error(app, BASE_PATH "/Telemetry", "org.gumqjs.Telemetry1", "GetSnapshot", NULL);

    res = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "RestartService",
                       g_variant_new("(s)", "telemetry"));
    gboolean restarted = FALSE;
    g_variant_get(res, "(b)", &restarted);
    g_assert_true(restarted);
    g_variant_unref(res);
    g_assert_true(wait_for_state_event(app, &cursor, "telemetry", "running", "restarted"));

    g_usleep(35 * 1000);
    res = dbus_call_ok(app, BASE_PATH "/Telemetry", "org.gumqjs.Telemetry1", "GetSnapshot", NULL);
    GVariant *sdict = g_variant_get_child_value(res, 0);
    const gchar *snap_prof = NULL;
    gdouble temp_c = 0.0;
    gint64 samples = 0;
    g_assert_true(g_variant_lookup(sdict, "profile", "&s", &snap_prof));
    g_assert_cmpstr(snap_prof, ==, "performance");
    g_assert_true(g_variant_lookup(sdict, "tempC", "d", &temp_c));
    g_assert_true(temp_c > 58.4 && temp_c < 58.6);
    g_assert_true(lookup_int64_field(sdict, "samples", &samples));
    g_assert_cmpint(samples, >=, 1);
    g_variant_unref(sdict);
    g_variant_unref(res);

    /* 5b. Concurrent RestartService + StopService while async exit(ctx) is in flight */
    {
        gchar *f_slow = g_build_filename(app->services_dir, "slow_exit.js", NULL);
        write_file_atomic_or_die(f_slow,
            "export const name = 'slow_exit';\n"
            "const IFACE = 'org.gumqjs.SlowExit1';\n"
            "const XML = `<node><interface name='${IFACE}'><method name='Ping'>"
            "<arg type='s' direction='out'/></method></interface></node>`;\n"
            "export function init(ctx) {\n"
            "  ctx.exportObject(`${ctx.basePath}/SlowExit`, XML, {\n"
            "    [IFACE]: { methods: { Ping: () => 'pong' } }\n"
            "  });\n"
            "}\n"
            "export async function exit(ctx) {\n"
            "  await sleep(50);\n"
            "  const n = ctx.getMetrics().slowExitCount || 0;\n"
            "  ctx.setMetric('slowExitCount', n + 1);\n"
            "}\n");
        g_assert_true(wait_for_state_event(app, &cursor, "slow_exit", "running", "started"));

        GThread *t_restart = g_thread_new("concurrent-restart",
                                          restart_slow_exit_worker, app);
        g_usleep(15 * 1000);
        GVariant *stop_r = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "StopService",
                                        g_variant_new("(s)", "slow_exit"));
        gboolean stop_ok = FALSE;
        g_variant_get(stop_r, "(b)", &stop_ok);
        g_assert_true(stop_ok);
        g_variant_unref(stop_r);
        g_thread_join(t_restart);

        dbus_call_expect_error(app, BASE_PATH "/SlowExit",
                               "org.gumqjs.SlowExit1", "Ping", NULL);
        g_assert_cmpint(g_remove(f_slow), ==, 0);
        g_assert_true(wait_for_state_event(app, &cursor, "slow_exit", "removed", NULL));
        g_free(f_slow);
    }

    /* 6. Delete fault files -> GFileMonitor removes all 5 back to clean 3-service state */
    const gchar *fault_files[] = { f_syntax, f_init, f_listen, f_timer, f_exit };
    const gchar *fault_names[] = { "broken_syntax", "broken_init", "bad_listener",
                                   "flapping_timer", "exiting_svc" };
    for (gsize i = 0; i < G_N_ELEMENTS(fault_files); i++)
        g_assert_cmpint(g_remove(fault_files[i]), ==, 0);
    for (gsize i = 0; i < G_N_ELEMENTS(fault_names); i++) {
        guint scan_from = cursor;
        g_assert_true(wait_for_state_event(app, &scan_from, fault_names[i], "removed", NULL));
    }
    for (gsize i = 0; i < G_N_ELEMENTS(fault_files); i++)
        g_free((gchar *)fault_files[i]);

    res = dbus_call_ok(app, BASE_PATH, DAEMON_IFACE, "GetStatus", NULL);
    GVariant *st = g_variant_get_child_value(res, 0);
    gint32 running = 0, failed = 0, faulted = 0;
    g_assert_true(g_variant_lookup(st, "runningCount", "i", &running));
    g_assert_true(g_variant_lookup(st, "failedCount", "i", &failed));
    g_assert_true(g_variant_lookup(st, "faultedCount", "i", &faulted));
    g_assert_cmpint(running, ==, 3);
    g_assert_cmpint(failed, ==, 0);
    g_assert_cmpint(faulted, ==, 0);
    g_variant_unref(st);
    g_variant_unref(res);

    /* Verify async exit(ctx) ran for v1->v2, v2->fail, v3->rm (3x) & telemetry stop flushed. */
    g_mutex_lock(&app->test_mutex);
    guint total_events = app->state_events->len;
    gint prof_sigs = app->profile_signals;
    app->test_passed = TRUE;
    g_mutex_unlock(&app->test_mutex);

    printf("[08_modular_daemon_c] OK | bus=%s | hotReload=v1->v2->fail->v3->rm | "
           "tempC=%.1f | running=%d | stateSignals=%u | profileSignals=%d\n",
           app->bus_name, temp_c, running, total_events, prof_sigs);
    fflush(stdout);

    g_main_loop_quit(app->loop);
    return NULL;
}

/* ── Main entry ─────────────────────────────────────────────────────────── */

static void print_usage(FILE *out, const char *prog) {
    fprintf(out,
            "Usage: %s [options]\n"
            "  --serve                 Run continuously until SIGTERM/SIGINT\n"
            "  --bus <session|system>  D-Bus bus type (default: session)\n"
            "  --name <bus-name>       Override D-Bus well-known bus name\n"
            "  --services-dir <dir>    Directory containing *.js sub-services\n"
            "  --no-watch              Disable GFileMonitor hot-reload\n"
            "  -h, --help              Show this help\n", prog);
}

static void on_shutdown_vm_closed(ServiceEntry *svc, gpointer ud) {
    (void)svc;
    gint *remaining = ud;
    (*remaining)--;
}

int main(int argc, char **argv) {
    DaemonApp app;
    memset(&app, 0, sizeof(app));
    app.bus_type = G_BUS_TYPE_SESSION;
    app.watch_enabled = TRUE;

    const gchar *opt_services_dir = "examples/08_modular_daemon/services";
    const gchar *opt_bus_name = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--serve") == 0) {
            app.serve_mode = TRUE;
        } else if (strcmp(argv[i], "--no-watch") == 0) {
            app.watch_enabled = FALSE;
        } else if (strcmp(argv[i], "--bus") == 0 && i + 1 < argc) {
            i++;
            app.bus_type = strcmp(argv[i], "system") == 0
                ? G_BUS_TYPE_SYSTEM : G_BUS_TYPE_SESSION;
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            opt_bus_name = argv[++i];
        } else if (strcmp(argv[i], "--services-dir") == 0 && i + 1 < argc) {
            opt_services_dir = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(stderr, argv[0]);
            return 2;
        }
    }

    GError *err = NULL;
    gchar *temp_dir = NULL;
    if (!app.serve_mode) {
        temp_dir = g_dir_make_tmp("gqjs-modular-c-svcs-XXXXXX", &err);
        g_assert_no_error(err);
        g_assert_true(copy_service_fixtures(opt_services_dir, temp_dir, &err));
        g_assert_no_error(err);
        app.services_dir = g_strdup(temp_dir);
    } else {
        app.services_dir = g_strdup(opt_services_dir);
    }

    app.bus_name = opt_bus_name != NULL
        ? g_strdup(opt_bus_name)
        : (app.serve_mode
            ? g_strdup("org.gumqjs.ModularDaemon")
            : g_strdup_printf("org.gumqjs.ModularDaemonC%d", (int)getpid()));

    app.ctx = g_main_context_new();
    app.loop = g_main_loop_new(app.ctx, FALSE);
    g_main_context_push_thread_default(app.ctx);

    app.by_name = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                        (GDestroyNotify)service_entry_unref);
    app.by_file = g_hash_table_new(g_str_hash, g_str_equal);
    app.subs = g_ptr_array_new_with_free_func((GDestroyNotify)event_sub_unref);
    app.metrics = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)g_variant_unref);
    g_mutex_init(&app.test_mutex);
    g_cond_init(&app.test_cond);
    app.state_events = g_ptr_array_new_with_free_func(g_free);

    /* 1. Connect shared process-wide GDBusConnection & export C control plane */
    app.bus = g_bus_get_sync(app.bus_type, NULL, &err);
    g_assert_no_error(err);

    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(k_daemon_xml, &err);
    g_assert_no_error(err);
    app.control_reg_id = g_dbus_connection_register_object(
        app.bus, BASE_PATH, node->interfaces[0], &k_daemon_vtable, &app, NULL, &err);
    g_dbus_node_info_unref(node);
    g_assert_no_error(err);

    /* 2. Load initial services (1 isolated GumQuickVm per .js file on our single GMainLoop) */
    reconcile_directory(&app);
    g_assert_true(wait_for_initial_services(&app));
    app.daemon_ready = TRUE;

    /* 3. Claim the single Bus Name only after all initial services exported their paths */
    app.name_id = g_bus_own_name_on_connection(
        app.bus, app.bus_name,
        G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
        on_bus_name_acquired, on_bus_name_lost, &app, NULL);
    while (!app.name_acquired && !app.name_failed)
        g_main_context_iteration(app.ctx, TRUE);
    g_assert_true(app.name_acquired && !app.name_failed);

    if (app.watch_enabled) {
        g_assert_true(start_watching_directory(&app, &err));
        g_assert_no_error(err);
    }

    attach_timeout_on_ctx(app.ctx, EXIT_SWEEP_MS, on_exit_sweep, &app, NULL,
                          &app.exit_sweep_src_id);

    GSource *sig_term = g_unix_signal_source_new(SIGTERM);
    GSource *sig_int = g_unix_signal_source_new(SIGINT);
    g_source_set_callback(sig_term, on_unix_shutdown_signal, &app, NULL);
    g_source_set_callback(sig_int, on_unix_shutdown_signal, &app, NULL);
    g_source_attach(sig_term, app.ctx);
    g_source_attach(sig_int, app.ctx);

    GThread *test_thread = NULL;
    guint state_sub_id = 0;
    guint profile_sub_id = 0;

    if (app.serve_mode) {
        printf("[08_modular_daemon_c] serving %s (%u services)\n",
               app.bus_name, g_hash_table_size(app.by_name));
        fflush(stdout);
    } else {
        state_sub_id = g_dbus_connection_signal_subscribe(
            app.bus, app.bus_name, DAEMON_IFACE, "ServiceStateChanged", BASE_PATH,
            NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_test_state_signal, &app, NULL);
        profile_sub_id = g_dbus_connection_signal_subscribe(
            app.bus, app.bus_name, "org.gumqjs.Power1", "ProfileChanged",
            BASE_PATH "/Power", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            on_test_profile_signal, &app, NULL);
        test_thread = g_thread_new("self-test", run_self_test_thread, &app);
    }

    g_main_loop_run(app.loop);

    if (test_thread != NULL)
        g_thread_join(test_thread);
    if (!app.serve_mode) {
        /* Verify async exit(ctx) ran 3 times for hot_echo and on telemetry StopService. */
        GVariant *exits = g_hash_table_lookup(app.metrics, "hotEchoExits");
        g_assert_nonnull(exits);
        gint64 exit_count = g_variant_is_of_type(exits, G_VARIANT_TYPE_INT32)
            ? g_variant_get_int32(exits) : g_variant_get_int64(exits);
        g_assert_cmpint(exit_count, ==, 3);
        g_assert_nonnull(g_hash_table_lookup(app.metrics, "telemetryFlushedSamples"));
    }
    if (state_sub_id != 0)
        g_dbus_connection_signal_unsubscribe(app.bus, state_sub_id);
    if (profile_sub_id != 0)
        g_dbus_connection_signal_unsubscribe(app.bus, profile_sub_id);

    /* 4. Graceful teardown: stop watcher/timers -> close all sub-service VMs -> release D-Bus */
    app.shutting_down = TRUE;
    app.daemon_ready = FALSE;
    cancel_source_on_ctx(app.ctx, &app.debounce_src_id);
    cancel_source_on_ctx(app.ctx, &app.exit_sweep_src_id);
    if (app.monitor != NULL) {
        g_file_monitor_cancel(app.monitor);
        g_clear_object(&app.monitor);
    }

    gint remaining_closes = 0;
    GHashTableIter iter;
    gpointer v;
    g_hash_table_iter_init(&iter, app.by_name);
    while (g_hash_table_iter_next(&iter, NULL, &v)) {
        remaining_closes++;
        close_service_vm_async((ServiceEntry *)v, TRUE,
                               on_shutdown_vm_closed, &remaining_closes, NULL);
    }
    while (remaining_closes > 0)
        g_main_context_iteration(app.ctx, TRUE);

    if (app.control_reg_id != 0)
        g_dbus_connection_unregister_object(app.bus, app.control_reg_id);
    if (app.name_id != 0)
        g_bus_unown_name(app.name_id);

    g_source_destroy(sig_term);
    g_source_unref(sig_term);
    g_source_destroy(sig_int);
    g_source_unref(sig_int);

    g_hash_table_remove_all(app.by_file);
    g_hash_table_unref(app.by_file);
    g_hash_table_unref(app.by_name);
    g_ptr_array_unref(app.subs);
    g_hash_table_unref(app.metrics);
    g_ptr_array_unref(app.state_events);
    g_cond_clear(&app.test_cond);
    g_mutex_clear(&app.test_mutex);

    g_clear_object(&app.bus);
    g_main_context_pop_thread_default(app.ctx);
    g_main_loop_unref(app.loop);
    g_main_context_unref(app.ctx);
    g_free(app.bus_name);
    g_free(app.services_dir);
    if (temp_dir != NULL) {
        remove_dir_recursive(temp_dir);
        g_free(temp_dir);
    }

    return (!app.serve_mode && !app.test_passed) ? 1 : 0;
}
