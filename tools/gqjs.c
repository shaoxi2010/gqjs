/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include <gumquick.h>
#include <glib-unix.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    GumQuickVm *vm;
    GMainContext *ctx;
    GSource *sigint_src;
    GSource *sigterm_src;
    GThread *thread;
    gint stop;      /* atomic */
    gint received;  /* atomic */
} CliSignalWatcher;

/* Node.js semantics: route SIGINT/SIGTERM to active Os.Unix.onSignal() watchers,
 * or interrupt & quit immediately when no JS watcher handles the signal. */
static void on_unhandled_signal(GumQuickVm *vm, gint signum, gpointer ud) {
    CliSignalWatcher *sw = (CliSignalWatcher *)ud;
    (void)signum;
    g_atomic_int_set(&sw->received, TRUE);
    gum_quick_vm_quit(vm);
    gum_quick_vm_interrupt(vm);
}

static gboolean on_cli_signal(CliSignalWatcher *sw, gint signum) {
    if (gum_quick_vm_deliver_signal(sw->vm, signum))
        return G_SOURCE_CONTINUE;

    on_unhandled_signal(sw->vm, signum, sw);
    return G_SOURCE_REMOVE;
}

static gboolean on_sigint(gpointer ud) {
    return on_cli_signal((CliSignalWatcher *)ud, SIGINT);
}

static gboolean on_sigterm(gpointer ud) {
    return on_cli_signal((CliSignalWatcher *)ud, SIGTERM);
}

static gpointer cli_signal_thread(gpointer ud) {
    CliSignalWatcher *sw = (CliSignalWatcher *)ud;
    g_main_context_push_thread_default(sw->ctx);
    while (!g_atomic_int_get(&sw->stop))
        g_main_context_iteration(sw->ctx, TRUE);
    g_main_context_pop_thread_default(sw->ctx);
    return NULL;
}

static void cli_signal_watcher_start(CliSignalWatcher *sw, GumQuickVm *vm) {
    memset(sw, 0, sizeof(*sw));
    sw->vm = vm;
    sw->ctx = g_main_context_new();
    /* Single-source routing avoids GLib signal coalescing across threads. */
    gum_quick_vm_set_external_signal(vm, SIGINT, on_unhandled_signal, sw, NULL);
    gum_quick_vm_set_external_signal(vm, SIGTERM, on_unhandled_signal, sw, NULL);
    /* Attach sources on main thread before JS runs so early signals are never missed. */
    sw->sigint_src = g_unix_signal_source_new(SIGINT);
    sw->sigterm_src = g_unix_signal_source_new(SIGTERM);
    g_source_set_callback(sw->sigint_src, on_sigint, sw, NULL);
    g_source_set_callback(sw->sigterm_src, on_sigterm, sw, NULL);
    g_source_attach(sw->sigint_src, sw->ctx);
    g_source_attach(sw->sigterm_src, sw->ctx);
    sw->thread = g_thread_new("gqjs-signal", cli_signal_thread, sw);
}

static void cli_signal_watcher_stop(CliSignalWatcher *sw) {
    if (sw->thread != NULL) {
        g_atomic_int_set(&sw->stop, TRUE);
        g_main_context_wakeup(sw->ctx);
        g_thread_join(sw->thread);
        sw->thread = NULL;
    }
    if (sw->sigint_src != NULL) {
        g_source_destroy(sw->sigint_src);
        g_source_unref(sw->sigint_src);
        sw->sigint_src = NULL;
    }
    if (sw->sigterm_src != NULL) {
        g_source_destroy(sw->sigterm_src);
        g_source_unref(sw->sigterm_src);
        sw->sigterm_src = NULL;
    }
    /* Do NOT reset set_external_signal(..., NULL) here: that would spawn gmain
     * for active Os.Unix.onSignal() watchers right before gum_quick_vm_close(). */
    g_clear_pointer(&sw->ctx, g_main_context_unref);
}

static void on_log(GumQuickVm *vm, GumQuickLogLevel level, const gchar *text, gpointer ud) {
    (void)vm;
    (void)ud;
    FILE *out = (level == GUM_QUICK_LOG_ERROR || level == GUM_QUICK_LOG_WARNING)
        ? stderr : stdout;
    fprintf(out, "%s\n", text);
    fflush(out);
}

static void on_error(GumQuickVm *vm, const GumQuickErrorInfo *info, gpointer ud) {
    (void)vm;
    int *error_count = (int *)ud;
    const char *text = (info->stack != NULL && info->stack[0] != '\0')
        ? info->stack : info->message;
    fprintf(stderr, "%s\n", text != NULL ? text : "JavaScript error");
    (*error_count)++;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  gqjs [run] [--disallow-code-generation-from-strings] <script.js|script.qjs> [args...]\n"
            "  gqjs eval [--disallow-code-generation-from-strings] \"<code>\" [--] [args...]\n"
            "  gqjs compile <input.js> -o <output.qjs>\n"
            "  gqjs --version | --soabi | --ext-suffix | --help\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }

    const char *mode = "run";
    const char *target = NULL;
    const char *out_path = NULL;
    gboolean is_eval = FALSE;
    gboolean is_compile = FALSE;
    gboolean disallow_code_gen = FALSE;
    gboolean end_of_opts = FALSE;
    int script_argc = 0;
    const char * const *script_argv = NULL;

    for (int i = 1; i < argc; i++) {
        if (i == 1 && (g_strcmp0(argv[i], "run") == 0 ||
                       g_strcmp0(argv[i], "eval") == 0 ||
                       g_strcmp0(argv[i], "compile") == 0)) {
            mode = argv[i];
            is_eval = (g_strcmp0(mode, "eval") == 0);
            is_compile = (g_strcmp0(mode, "compile") == 0);
        } else if (!end_of_opts && target == NULL &&
                   (g_strcmp0(argv[i], "-h") == 0 || g_strcmp0(argv[i], "--help") == 0)) {
            print_usage(stdout);
            return 0;
        } else if (!end_of_opts && target == NULL &&
                   (g_strcmp0(argv[i], "-V") == 0 || g_strcmp0(argv[i], "--version") == 0)) {
            fprintf(stdout, "gqjs %s\n", GQJS_VERSION);
            return 0;
        } else if (!end_of_opts && target == NULL &&
                   g_strcmp0(argv[i], "--soabi") == 0) {
            fprintf(stdout, "%s\n", gum_quick_get_soabi());
            return 0;
        } else if (!end_of_opts && target == NULL &&
                   g_strcmp0(argv[i], "--ext-suffix") == 0) {
            fprintf(stdout, "%s\n", gum_quick_get_ext_suffix());
            return 0;
        } else if (!end_of_opts && target == NULL &&
                   g_strcmp0(argv[i], "--disallow-code-generation-from-strings") == 0) {
            disallow_code_gen = TRUE;
        } else if (!end_of_opts && target == NULL &&
                   g_strcmp0(argv[i], "--") == 0) {
            end_of_opts = TRUE;
        } else if (!end_of_opts && is_compile && g_strcmp0(argv[i], "-o") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "gqjs: option '-o' requires an argument\n");
                print_usage(stderr);
                return 2;
            }
            out_path = argv[++i];
        } else if (!end_of_opts && target == NULL && !is_eval &&
                   argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "gqjs: unknown option '%s'\n", argv[i]);
            print_usage(stderr);
            return 2;
        } else if (target == NULL) {
            target = argv[i];
            if (!is_compile) {
                int arg_start = i + 1;
                if (is_eval && arg_start < argc &&
                    g_strcmp0(argv[arg_start], "--") == 0) {
                    arg_start++;
                }
                script_argc = argc - arg_start;
                script_argv = (const char * const *)&argv[arg_start];
                break;
            }
        } else {
            fprintf(stderr, "gqjs: unexpected argument '%s'\n", argv[i]);
            print_usage(stderr);
            return 2;
        }
    }

    if (target == NULL || (is_compile && out_path == NULL)) {
        print_usage(stderr);
        return 2;
    }

    if (is_compile) {
        if (disallow_code_gen) {
            fprintf(stderr, "gqjs compile: option '--disallow-code-generation-from-strings' is not supported\n");
            return 2;
        }
        if (g_str_has_suffix(target, ".json")) {
            fprintf(stderr, "gqjs compile: cannot compile JSON module '%s'\n", target);
            return 2;
        }
        GError *err = NULL;
        char *src = NULL;
        int rc = 0;
        if (!g_file_get_contents(target, &src, NULL, &err)) {
            fprintf(stderr, "gqjs compile: %s\n", err ? err->message : "failed to read file");
            g_clear_error(&err);
            return 1;
        }
        char *base = g_path_get_basename(target);
        GBytes *bc = gum_quick_compile_bytecode(src, base, &err);
        g_free(base);
        g_free(src);
        if (bc == NULL) {
            fprintf(stderr, "gqjs compile: %s\n", err ? err->message : "compilation failed");
            g_clear_error(&err);
            return 1;
        }
        gsize len = 0;
        const char *data = (const char *)g_bytes_get_data(bc, &len);
        if (!g_file_set_contents(out_path, data, (gssize)len, &err)) {
            fprintf(stderr, "gqjs compile: %s\n", err ? err->message : "failed to write output");
            rc = 1;
        }
        g_bytes_unref(bc);
        g_clear_error(&err);
        return rc;
    }

    GError *err = NULL;
    GumQuickVmOptions vm_opts = {
        .disallow_code_generation = disallow_code_gen,
    };
    GumQuickVm *vm = gum_quick_vm_new_with_options(NULL,
        disallow_code_gen ? &vm_opts : NULL, &err);
    int rc = 0;

    if (vm == NULL) {
        fprintf(stderr, "gqjs: %s\n", err ? err->message : "failed to initialize VM");
        g_clear_error(&err);
        return 1;
    }

    int error_count = 0;
    CliSignalWatcher sig_watcher = { 0 };
    gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOW_ALL);
    {
        const char *mod_path = g_getenv("GQJS_MODULE_PATH");
        if (mod_path != NULL && mod_path[0] != '\0') {
            gchar **dirs = g_strsplit(mod_path, ":", -1);
            for (gsize i = 0; dirs[i] != NULL; i++) {
                if (dirs[i][0] != '\0')
                    gum_quick_vm_add_native_module_dir(vm, dirs[i]);
            }
            g_strfreev(dirs);
        }
#ifdef GQJS_DATADIR
        gum_quick_vm_add_native_module_dir(vm, GQJS_DATADIR "/gumqjs");
#endif
    }
    gum_quick_vm_set_log_handler(vm, on_log, NULL, NULL);
    gum_quick_vm_set_error_handler(vm, on_error, &error_count, NULL);
    gum_quick_vm_set_args(vm, script_argc, script_argv);

    /* Dedicated signal thread interrupts tight JS loops AND cleanly exits vm_run(). */
    cli_signal_watcher_start(&sig_watcher, vm);

    gboolean ok = TRUE;
    if (!g_atomic_int_get(&sig_watcher.received)) {
        ok = is_eval
            ? gum_quick_vm_exec(vm, target, "<eval>", &err)
            : gum_quick_vm_dofile(vm, target, &err);
    }

    if (!ok) {
        if (!g_atomic_int_get(&sig_watcher.received)) {
            fprintf(stderr, "%s\n", err ? err->message : "execution failed");
            error_count++;
        }
        g_clear_error(&err);
    } else if (!g_atomic_int_get(&sig_watcher.received)) {
        gum_quick_vm_run(vm, TRUE);
    }

    cli_signal_watcher_stop(&sig_watcher);

    gboolean has_exited = FALSE;
    gint exit_code = gum_quick_vm_get_exit_code(vm, &has_exited);
    if (has_exited)
        rc = exit_code;
    else if (error_count > 0)
        rc = (exit_code != 0) ? exit_code : 1;
    else
        rc = exit_code;

    gum_quick_vm_close(vm);
    gum_quick_vm_unref(vm);
    g_clear_error(&err);
    return rc;
}
