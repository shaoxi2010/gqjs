/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 04: Multi-thread parallel GumQuickVm workers & thread-safe cross-thread calls
 *
 * Highlights libgumqjs's single-constructor GMainContext & thread-ownership model:
 *  - Each worker OS thread binds its own private GMainContext via gum_quick_vm_new(ctx, &err)
 *    (zero contention on g_main_context_default(), zero global lock)
 *  - Main-thread setup -> worker-thread handoff via gum_quick_vm_bind_current_thread()
 *  - Cross-thread gum_quick_vm_call_va(), gum_quick_vm_call_async(), and external
 *    GumQuickPromise settlement route automatically onto each VM's bound owner thread
 *  - Clean remote shutdown via gum_quick_vm_quit()
 *
 * Build standalone (after `meson install`):
 *   gcc examples/04_embed_multithread.c $(pkg-config --cflags --libs gumqjs) -o embed_multithread
 */

#include <gumquick.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
# include <sys/syscall.h>
#endif

static guint64 get_current_tid(void) {
#ifdef __linux__
    return (guint64)syscall(SYS_gettid);
#else
    return (guint64)(gsize)g_thread_self();
#endif
}

typedef struct {
    int id;
    GumQuickVm *vm;
    GThread *caller_thread;
    guint64 worker_tid;
    GMutex mutex;
    GCond cond;
    gboolean ready;
    GumQuickPromise *pending_job;
    gboolean async_done;
    gchar *async_reply;
} WorkerSlot;

static JSValue worker_await_host_job(GumQuickCall *call, gpointer ud) {
    WorkerSlot *slot = ud;
    GumQuickPromise *p = NULL;
    JSValue ret = gum_quick_call_new_promise(call, NULL, &p);
    if (p == NULL)
        return ret;

    g_mutex_lock(&slot->mutex);
    slot->pending_job = p;
    g_cond_signal(&slot->cond);
    g_mutex_unlock(&slot->mutex);
    return ret;
}

static gpointer worker_thread_main(gpointer ud) {
    WorkerSlot *slot = ud;

    /* Worker 0 was created on main thread (handoff demo); Worker 1 creates locally. */
    if (slot->vm != NULL) {
        gum_quick_vm_bind_current_thread(slot->vm);
    } else {
        GError *err = NULL;
        GMainContext *ctx = g_main_context_new();
        slot->vm = gum_quick_vm_new(ctx, &err);
        g_main_context_unref(ctx);
        g_assert_no_error(err);
    }
    g_assert_true(gum_quick_vm_is_owner_thread(slot->vm));

    GError *err = NULL;
    gum_quick_vm_register_func(slot->vm, "awaitHostData", worker_await_host_job,
                             0, slot, NULL);

    g_assert_true(gum_quick_vm_exec(slot->vm,
        "globalThis.compute = x => ({ tid: String(Process.getTid()), sq: x * x });\n"
        "globalThis.asyncPipeline = async tag => {\n"
        "  const payload = await awaitHostData();\n"
        "  return `${tag}:${payload}@${Process.getTid()}`;\n"
        "};\n",
        "worker.js", &err));
    g_assert_no_error(err);

    g_mutex_lock(&slot->mutex);
    slot->worker_tid = get_current_tid();
    slot->ready = TRUE;
    g_cond_signal(&slot->cond);
    g_mutex_unlock(&slot->mutex);

    /* Drive this worker's private event loop until coordinator calls gum_quick_vm_quit() */
    gum_quick_vm_run(slot->vm, FALSE);
    gum_quick_vm_close(slot->vm);
    g_clear_pointer(&slot->vm, gum_quick_vm_unref);
    return NULL;
}

static void on_pipeline_ready(GVariant *res, const GError *err, gpointer ud) {
    WorkerSlot *slot = ud;
    g_assert_true(g_thread_self() == slot->caller_thread);
    g_assert_no_error((GError *)err);
    slot->async_reply = g_strdup(g_variant_get_string(res, NULL));
    slot->async_done = TRUE;
}

int main(void) {
    enum { N_WORKERS = 2 };
    WorkerSlot slots[N_WORKERS];
    GThread *threads[N_WORKERS];
    guint64 main_tid = get_current_tid();
    GError *err = NULL;

    for (int i = 0; i < N_WORKERS; i++) {
        memset(&slots[i], 0, sizeof(slots[i]));
        slots[i].id = i;
        slots[i].caller_thread = g_thread_self();
        g_mutex_init(&slots[i].mutex);
        g_cond_init(&slots[i].cond);
    }

    /* Worker 0 demonstrates creating VM on main thread, then handing off to worker */
    {
        GMainContext *w0_ctx = g_main_context_new();
        slots[0].vm = gum_quick_vm_new(w0_ctx, &err);
        g_main_context_unref(w0_ctx);
    }
    g_assert_no_error(err);

    for (int i = 0; i < N_WORKERS; i++) {
        char name[32];
        snprintf(name, sizeof(name), "js-worker-%d", i);
        threads[i] = g_thread_new(name, worker_thread_main, &slots[i]);
    }

    for (int i = 0; i < N_WORKERS; i++) {
        g_mutex_lock(&slots[i].mutex);
        while (!slots[i].ready)
            g_cond_wait(&slots[i].cond, &slots[i].mutex);
        g_mutex_unlock(&slots[i].mutex);
        g_assert_cmpuint(slots[i].worker_tid, !=, main_tid);
    }
    g_assert_cmpuint(slots[0].worker_tid, !=, slots[1].worker_tid);

    /* Cross-thread sync calls & async Promise settlement from coordinator thread */
    for (int i = 0; i < N_WORKERS; i++) {
        g_autoptr(GVariant) res = NULL;
        g_assert_true(gum_quick_vm_call_va(slots[i].vm, "compute", &res, &err, "(i)", i + 5));
        g_assert_no_error(err);
        const gchar *tid_str = NULL;
        gint sq = 0;
        g_assert_true(g_variant_lookup(res, "tid", "&s", &tid_str));
        g_assert_true(g_variant_lookup(res, "sq", "i", &sq));
        g_assert_cmpint(sq, ==, (i + 5) * (i + 5));
        char exp_tid[64];
        snprintf(exp_tid, sizeof(exp_tid), "%" G_GUINT64_FORMAT, slots[i].worker_tid);
        g_assert_cmpstr(tid_str, ==, exp_tid);

        char tag[32];
        snprintf(tag, sizeof(tag), "job%d", i);
        gum_quick_vm_call_async(slots[i].vm, "asyncPipeline", g_variant_new("(s)", tag),
                              on_pipeline_ready, &slots[i], NULL);

        g_mutex_lock(&slots[i].mutex);
        while (slots[i].pending_job == NULL)
            g_cond_wait(&slots[i].cond, &slots[i].mutex);
        g_autoptr(GumQuickPromise) p = g_steal_pointer(&slots[i].pending_job);
        g_mutex_unlock(&slots[i].mutex);

        /* Settle worker VM's Promise safely from main thread */
        gum_quick_promise_resolve_va(p, "s", "FROM_MAIN");
    }

    /* Pump main thread's default context to receive async completion callbacks */
    for (int i = 0; i < N_WORKERS; i++) {
        while (!slots[i].async_done)
            g_main_context_iteration(NULL, TRUE);

        char expected[96];
        snprintf(expected, sizeof(expected), "job%d:FROM_MAIN@%" G_GUINT64_FORMAT,
                 i, slots[i].worker_tid);
        g_assert_cmpstr(slots[i].async_reply, ==, expected);

        gum_quick_vm_quit(slots[i].vm);
        g_thread_join(threads[i]);
        g_clear_pointer(&slots[i].pending_job, gum_quick_promise_unref);
        g_free(slots[i].async_reply);
        g_cond_clear(&slots[i].cond);
        g_mutex_clear(&slots[i].mutex);
    }

    printf("[04_embed_multithread] OK | %d parallel worker VMs (tids=%" G_GUINT64_FORMAT ",%" G_GUINT64_FORMAT ") | cross-thread sync/async/Promise verified\n",
           N_WORKERS, slots[0].worker_tid, slots[1].worker_tid);

    return 0;
}
