/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Library Test Suite 3: Native loadable .so modules (GumQuickModuleDef)
 *  - Default DISABLED sandbox blocks JS import '*.so'
 *  - ALLOWLIST enforces canonical realpath containment (anti-symlink-escape)
 *  - ALLOW_ALL + static default/named import + dynamic import + bare dir search
 *  - C host explicit gum_quick_vm_load_native_module() bypasses DISABLED policy,
 *    exposes optional global, and shares per-VM singleton with ESM import
 *  - Multi-VM isolation + 4-phase flush/dispose/finalize + pending activity keepalive
 *  - Error handling: missing file, missing descriptor, ABI mismatch, init() failure
 */

#include <gumquick.h>

#include <dlfcn.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef void (* GetCountsFunc) (gint *, gint *, gint *, gint *);

static GumQuickVm *new_private_vm(GError **err) {
    GMainContext *ctx = g_main_context_new();
    GumQuickVm *vm = gum_quick_vm_new(ctx, err);
    g_main_context_unref(ctx);
    return vm;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <ok.so> <bad_abi.so> <no_sym.so> <fail_init.so>\n", argv[0]);
        return 2;
    }

    const char *ok_so = argv[1];
    const char *bad_abi_so = argv[2];
    const char *no_sym_so = argv[3];
    const char *fail_init_so = argv[4];
    GError *err = NULL;

    /* 1. Default DISABLED policy blocks JS import of .so */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);

        gchar *src = g_strdup_printf("import mod from '%s';", ok_so);
        g_assert_false(gum_quick_vm_exec(vm, src, "blocked.mjs", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "disabled"));
        g_clear_error(&err);
        g_free(src);
        gum_quick_vm_close(vm);
    }

    /* 2. ALLOWLIST allows dir inside allowlist, rejects outside & symlink escape */
    {
        gchar *allow_dir = g_dir_make_tmp("gqjs-allow-XXXXXX", &err);
        g_assert_no_error(err);
        gchar *symlink_escape = g_build_filename(allow_dir, "escape.so", NULL);
        g_assert_cmpint(symlink(ok_so, symlink_escape), ==, 0);

        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOWLIST);
        gum_quick_vm_add_native_module_dir(vm, allow_dir);

        /* Direct path outside allow_dir -> rejected */
        gchar *src_out = g_strdup_printf("import m from '%s';", ok_so);
        g_assert_false(gum_quick_vm_exec(vm, src_out, "out.mjs", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "outside allowed"));
        g_clear_error(&err);
        g_free(src_out);

        /* Symlink inside allow_dir pointing outside -> realpath escapes allow_dir -> rejected */
        gchar *src_sym = g_strdup_printf("import m from '%s';", symlink_escape);
        g_assert_false(gum_quick_vm_exec(vm, src_sym, "sym.mjs", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "outside allowed"));
        g_clear_error(&err);
        g_free(src_sym);

        /* Now add actual directory of ok_so -> bare name import succeeds */
        gchar *ok_dir = g_path_get_dirname(ok_so);
        gchar *ok_base = g_path_get_basename(ok_so);
        gum_quick_vm_add_native_module_dir(vm, ok_dir);

        gchar *src_bare = g_strdup_printf(
            "import mod, { instanceId, bump, Box } from '%s';\n"
            "globalThis.res = { same: mod.bump === bump, b1: bump(5), b2: new Box(99).get(), id: instanceId() };\n",
            ok_base);
        g_assert_true(gum_quick_vm_exec(vm, src_bare, "allow_ok.mjs", &err));
        g_assert_no_error(err);
        g_free(src_bare);

        GVariant *res = gum_quick_vm_get_global(vm, "res", &err);
        g_assert_no_error(err);
        gboolean same = FALSE;
        gint b1 = 0, b2 = 0, id = 0;
        g_assert_true(g_variant_lookup(res, "same", "b", &same) && same);
        g_assert_true(g_variant_lookup(res, "b1", "i", &b1) && b1 == 5);
        g_assert_true(g_variant_lookup(res, "b2", "i", &b2) && b2 == 99);
        g_assert_true(g_variant_lookup(res, "id", "i", &id) && id == 1);
        g_variant_unref(res);

        gum_quick_vm_close(vm);
        g_free(ok_base);
        g_free(ok_dir);
        g_unlink(symlink_escape);
        g_free(symlink_escape);
        g_rmdir(allow_dir);
        g_free(allow_dir);
    }

    /* Inspect lifecycle counters from ok_so (loaded & cached via RTLD_NODELETE) */
    void *h = dlopen(ok_so, RTLD_LAZY | RTLD_NOLOAD);
    g_assert_nonnull(h);
    GetCountsFunc get_counts = (GetCountsFunc)dlsym(h, "test_addon_get_counts");
    g_assert_nonnull(get_counts);
    dlclose(h);

    gint inits = 0, flushes = 0, disposes = 0, finalizes = 0;
    get_counts(&inits, &flushes, &disposes, &finalizes);
    g_assert_cmpint(inits, ==, 1);
    g_assert_cmpint(flushes, ==, 1);
    g_assert_cmpint(disposes, ==, 1);
    g_assert_cmpint(finalizes, ==, 1);

    /* 3. C host explicit preload bypasses DISABLED policy + shares singleton with ESM */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        /* Policy remains DISABLED */
        g_assert_true(gum_quick_vm_load_native_module(vm, ok_so, "HostMod", &err));
        g_assert_no_error(err);

        /* Second C load is idempotent (must not re-run init) */
        g_assert_true(gum_quick_vm_load_native_module(vm, ok_so, NULL, &err));
        g_assert_no_error(err);

        /* JS can import preloaded module by def->name even under DISABLED policy */
        g_assert_true(gum_quick_vm_exec(vm,
            "import mod, { bump } from 'test_addon_ok';\n"
            "const a = HostMod.bump(10);\n"
            "const b = bump(3);\n"
            "const dyn = await import('test_addon_ok');\n"
            "globalThis.preloadedOk = (mod === HostMod) && (dyn.default === HostMod) && (a === 10) && (b === 13);\n",
            "preloaded.mjs", &err));
        g_assert_no_error(err);

        GVariant *ok = gum_quick_vm_get_global(vm, "preloadedOk", &err);
        g_assert_no_error(err);
        g_assert_true(g_variant_get_boolean(ok));
        g_variant_unref(ok);

        /* Non-preloaded .so is STILL blocked under DISABLED policy */
        gchar *src_other = g_strdup_printf("import x from '%s';", bad_abi_so);
        g_assert_false(gum_quick_vm_exec(vm, src_other, "other.mjs", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);
        g_free(src_other);

        gum_quick_vm_close(vm);

        get_counts(&inits, &flushes, &disposes, &finalizes);
        g_assert_cmpint(inits, ==, 2);
        g_assert_cmpint(flushes, ==, 2);
        g_assert_cmpint(disposes, ==, 2);
        g_assert_cmpint(finalizes, ==, 2);
    }

    /* 4. Multi-VM isolation + pending activity keepalive + mid-flight flush cancel */
    {
        GumQuickVm *vm1 = new_private_vm(&err);
        GumQuickVm *vm2 = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_native_module_policy(vm1, GUM_QUICK_NATIVE_MODULES_ALLOW_ALL);
        gum_quick_vm_set_native_module_policy(vm2, GUM_QUICK_NATIVE_MODULES_ALLOW_ALL);

        gchar *src1 = g_strdup_printf(
            "import { instanceId, bump, startPending } from '%s';\n"
            "bump(100);\n"
            "startPending(60000).catch(() => {});\n"
            "globalThis.s1 = { id: instanceId(), cnt: bump(0) };\n", ok_so);
        gchar *src2 = g_strdup_printf(
            "import { instanceId, bump, startPending } from '%s';\n"
            "bump(7);\n"
            "globalThis.s2 = { id: instanceId(), cnt: bump(0), asyncVal: await startPending(10) };\n", ok_so);

        g_assert_true(gum_quick_vm_exec(vm1, src1, "m1.mjs", &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_has_pending_activity(vm1));

        g_assert_true(gum_quick_vm_exec(vm2, src2, "m2.mjs", &err));
        g_assert_no_error(err);
        gum_quick_vm_run(vm2, TRUE);

        /* Close vm1 while its 60s timer is pending -> flush must cancel cleanly without hanging */
        gum_quick_vm_close(vm1);
        get_counts(&inits, &flushes, &disposes, &finalizes);
        g_assert_cmpint(inits, ==, 4);
        g_assert_cmpint(flushes, ==, 3);
        g_assert_cmpint(disposes, ==, 3);
        g_assert_cmpint(finalizes, ==, 3);

        /* vm2 remains completely healthy and isolated */
        GVariant *s2 = gum_quick_vm_get_global(vm2, "s2", &err);
        g_assert_no_error(err);
        gint cnt2 = 0;
        const gchar *av = NULL;
        g_assert_true(g_variant_lookup(s2, "cnt", "i", &cnt2) && cnt2 == 7);
        g_assert_true(g_variant_lookup(s2, "asyncVal", "&s", &av) && g_strcmp0(av, "TIMER_DONE") == 0);
        g_variant_unref(s2);

        gum_quick_vm_close(vm2);
        get_counts(&inits, &flushes, &disposes, &finalizes);
        g_assert_cmpint(flushes, ==, 4);
        g_assert_cmpint(disposes, ==, 4);
        g_assert_cmpint(finalizes, ==, 4);

        g_free(src1);
        g_free(src2);
    }

    /* 5. Error paths: missing file, bad ABI, missing descriptor, init() failure */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOW_ALL);

        g_assert_false(gum_quick_vm_load_native_module(vm, "/nonexistent/addon.so", NULL, &err));
        g_assert_error(err, GUM_ERROR, GUM_ERROR_NOT_FOUND);
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_load_native_module(vm, bad_abi_so, NULL, &err));
        g_assert_error(err, GUM_ERROR, GUM_ERROR_NOT_SUPPORTED);
        g_assert_nonnull(strstr(err->message, "ABI version 999"));
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_load_native_module(vm, no_sym_so, NULL, &err));
        g_assert_error(err, GUM_ERROR, GUM_ERROR_INVALID_DATA);
        g_assert_nonnull(strstr(err->message, "gum_quick_module_descriptor"));
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_load_native_module(vm, fail_init_so, NULL, &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "hardware probe failed"));
        g_clear_error(&err);

        /* Same init() failure via JS import */
        gchar *src_fail = g_strdup_printf("import f from '%s';", fail_init_so);
        g_assert_false(gum_quick_vm_exec(vm, src_fail, "fail.mjs", &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "hardware probe failed"));
        g_clear_error(&err);
        g_free(src_fail);

        gum_quick_vm_close(vm);
    }

    printf("PASS [test_native_modules] all policy, allowlist, singleton, 4-phase lifecycle & error checks\n");
    return 0;
}
