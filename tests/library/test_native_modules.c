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

static void copy_file_or_die(const char *src, const char *dst) {
    gchar *data = NULL;
    gsize len = 0;
    GError *err = NULL;
    g_assert_true(g_file_get_contents(src, &data, &len, &err));
    g_assert_no_error(err);
    g_assert_true(g_file_set_contents(dst, data, (gssize)len, &err));
    g_assert_no_error(err);
    g_free(data);
}

static void write_text_or_die(const char *dst, const char *text) {
    GError *err = NULL;
    g_assert_true(g_file_set_contents(dst, text, -1, &err));
    g_assert_no_error(err);
}

static void rm_rf_temp(const char *path) {
    GDir *dir = g_dir_open(path, 0, NULL);
    if (dir != NULL) {
        const gchar *name;
        while ((name = g_dir_read_name(dir)) != NULL) {
            g_autofree gchar *child = g_build_filename(path, name, NULL);
            if (g_file_test(child, G_FILE_TEST_IS_DIR) &&
                !g_file_test(child, G_FILE_TEST_IS_SYMLINK)) {
                rm_rf_temp(child);
            } else {
                g_unlink(child);
            }
        }
        g_dir_close(dir);
        g_rmdir(path);
    } else {
        g_unlink(path);
    }
}

static void test_soabi_multiarch(const char *ok_so,
                                 const char *fail_init_so,
                                 const char *soabi_ok_so) {
    GError *err = NULL;
    const gchar *soabi = gum_quick_get_soabi();
    const gchar *ext_suffix = gum_quick_get_ext_suffix();
    g_autofree gchar *expected_suffix = g_strdup_printf(".%s.so", soabi);

    g_assert_nonnull(soabi);
    g_assert_true(g_str_has_prefix(soabi, "gqjs-abi1-"));
    g_assert_null(strchr(soabi, '/'));
    g_assert_cmpstr(ext_suffix, ==, expected_suffix);
    g_assert_true(g_str_has_suffix(soabi_ok_so, ext_suffix));

    /* 6a. Meson-built SOABI addon resolves by bare name + Script.soabi/extSuffix */
    {
        g_autofree gchar *soabi_dir = g_path_get_dirname(soabi_ok_so);
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOWLIST);
        gum_quick_vm_add_native_module_dir(vm, soabi_dir);

        g_assert_true(gum_quick_vm_exec(vm,
            "import mod, { bump } from 'test_addon_soabi';\n"
            "globalThis.meta = { soabi: Script.soabi, ext: Script.extSuffix, v: bump(41) };\n",
            "soabi_meta.mjs", &err));
        g_assert_no_error(err);

        g_autoptr(GVariant) meta = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "meta", &meta, &err));
        g_assert_no_error(err);
        const gchar *js_soabi = NULL, *js_ext = NULL;
        gint v = 0;
        g_assert_true(g_variant_lookup(meta, "soabi", "&s", &js_soabi));
        g_assert_true(g_variant_lookup(meta, "ext", "&s", &js_ext));
        g_assert_true(g_variant_lookup(meta, "v", "i", &v));
        g_assert_cmpstr(js_soabi, ==, soabi);
        g_assert_cmpstr(js_ext, ==, ext_suffix);
        g_assert_cmpint(v, ==, 41);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* 6b. Multi-arch staging dir: coexistence, precedence, fallback, packages, security */
    g_autofree gchar *stage = g_dir_make_tmp("gqjs-soabi-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree gchar *dirpkg = g_build_filename(stage, "dirpkg", NULL);
    g_autofree gchar *hybrid = g_build_filename(stage, "hybrid", NULL);
    g_autofree gchar *hwdir = g_build_filename(stage, "hw", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dirpkg, 0755), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(hybrid, 0755), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(hwdir, 0755), ==, 0);

    /* Same-dir multi-arch coexistence + SOABI beats plain .so (fail_init_so) */
    g_autofree gchar *multi_tagged = g_strdup_printf("%s/multi%s", stage, ext_suffix);
    g_autofree gchar *multi_foreign = g_build_filename(stage, "multi.gqjs-abi1-foreignarch-linux-gnu.so", NULL);
    g_autofree gchar *multi_badabi = g_build_filename(stage, "multi.gqjs-abi99-x86_64-linux-gnu.so", NULL);
    g_autofree gchar *multi_plain = g_build_filename(stage, "multi.so", NULL);
    copy_file_or_die(ok_so, multi_tagged);
    write_text_or_die(multi_foreign, "NOT_AN_ELF_FOREIGN_ARCH");
    write_text_or_die(multi_badabi, "NOT_AN_ELF_BAD_ABI");
    copy_file_or_die(fail_init_so, multi_plain);

    /* lib-prefixed SOABI beats plain lib*.so */
    g_autofree gchar *lib_tagged = g_strdup_printf("%s/libprefixed%s", stage, ext_suffix);
    g_autofree gchar *lib_plain = g_build_filename(stage, "libprefixed.so", NULL);
    copy_file_or_die(ok_so, lib_tagged);
    copy_file_or_die(fail_init_so, lib_plain);

    /* Plain .so and lib*.so legacy fallback when no SOABI file exists */
    g_autofree gchar *legacy_plain = g_build_filename(stage, "legacy_only.so", NULL);
    g_autofree gchar *legacy_lib = g_build_filename(stage, "liblegacy_lib.so", NULL);
    copy_file_or_die(ok_so, legacy_plain);
    copy_file_or_die(ok_so, legacy_lib);

    /* Directory native package: dirpkg/index.<SOABI>.so beats dirpkg/index.so */
    g_autofree gchar *dirpkg_tagged = g_strdup_printf("%s/index%s", dirpkg, ext_suffix);
    g_autofree gchar *dirpkg_plain = g_build_filename(dirpkg, "index.so", NULL);
    copy_file_or_die(ok_so, dirpkg_tagged);
    copy_file_or_die(fail_init_so, dirpkg_plain);

    /* Hybrid JS + multi-arch native package: hybrid/index.js -> ./_native */
    g_autofree gchar *hybrid_js = g_build_filename(hybrid, "index.js", NULL);
    g_autofree gchar *hybrid_tagged = g_strdup_printf("%s/_native%s", hybrid, ext_suffix);
    g_autofree gchar *hybrid_foreign = g_build_filename(hybrid, "_native.gqjs-abi1-foreignarch-linux-gnu.so", NULL);
    write_text_or_die(hybrid_js,
        "import nativeMod, { bump } from './_native';\n"
        "export const hybridBump = (n) => bump(n);\n"
        "export default nativeMod;\n");
    copy_file_or_die(ok_so, hybrid_tagged);
    write_text_or_die(hybrid_foreign, "NOT_AN_ELF_HYBRID_FOREIGN");

    /* Bare subpath package: hw/sensor.<SOABI>.so */
    g_autofree gchar *hw_sensor = g_strdup_printf("%s/sensor%s", hwdir, ext_suffix);
    copy_file_or_die(ok_so, hw_sensor);

    /* Symlink escape inside stage using SOABI filename */
    g_autofree gchar *sneaky_sym = g_strdup_printf("%s/sneaky%s", stage, ext_suffix);
    g_assert_cmpint(symlink(ok_so, sneaky_sym), ==, 0);

    /* Test all ESM import styles under ALLOWLIST */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOWLIST);
        gum_quick_vm_add_native_module_dir(vm, stage);

        g_autofree gchar *entry_path = g_build_filename(stage, "entry.mjs", NULL);
        g_autofree gchar *src = g_strdup_printf(
            "import a from 'multi';\n"
            "import b from 'multi.so';\n"
            "import c from 'multi%s';\n"
            "import d from './multi';\n"
            "import e from './multi.so';\n"
            "import f from '%s/multi';\n"
            "import g from '%s/multi.so';\n"
            "import pref from 'prefixed';\n"
            "import leg1 from 'legacy_only';\n"
            "import leg2 from './legacy_only';\n"
            "import leg3 from './legacy_only.so';\n"
            "import legLib from 'legacy_lib';\n"
            "import dp1 from './dirpkg';\n"
            "import dp2 from 'dirpkg';\n"
            "import { hybridBump } from './hybrid';\n"
            "import sensor from 'hw/sensor';\n"
            "globalThis.soabiRes = {\n"
            "  singleton: (a === b) && (b === c) && (c === d) && (d === e) && (e === f) && (f === g),\n"
            "  multiCount: a.bump(3) + g.bump(4),\n"
            "  prefOk: pref.bump(2) === 2,\n"
            "  legacySame: (leg1 === leg2) && (leg2 === leg3) && (leg1.bump(5) === 5) && (legLib.bump(6) === 6),\n"
            "  dirpkgSame: (dp1 === dp2) && (dp1.bump(8) === 8),\n"
            "  hybridVal: hybridBump(9),\n"
            "  sensorVal: sensor.bump(11),\n"
            "};\n",
            ext_suffix, stage, stage);
        g_assert_true(gum_quick_vm_exec(vm, src, entry_path, &err));
        g_assert_no_error(err);

        g_autoptr(GVariant) r = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "soabiRes", &r, &err));
        g_assert_no_error(err);
        gboolean singleton = FALSE, pref_ok = FALSE, legacy_same = FALSE, dirpkg_same = FALSE;
        gint multi_cnt = 0, hybrid_val = 0, sensor_val = 0;
        g_assert_true(g_variant_lookup(r, "singleton", "b", &singleton) && singleton);
        g_assert_true(g_variant_lookup(r, "multiCount", "i", &multi_cnt) && multi_cnt == 10);
        g_assert_true(g_variant_lookup(r, "prefOk", "b", &pref_ok) && pref_ok);
        g_assert_true(g_variant_lookup(r, "legacySame", "b", &legacy_same) && legacy_same);
        g_assert_true(g_variant_lookup(r, "dirpkgSame", "b", &dirpkg_same) && dirpkg_same);
        g_assert_true(g_variant_lookup(r, "hybridVal", "i", &hybrid_val) && hybrid_val == 9);
        g_assert_true(g_variant_lookup(r, "sensorVal", "i", &sensor_val) && sensor_val == 11);

        /* Bare subpath traversal must be rejected */
        g_assert_false(gum_quick_vm_exec(vm, "import x from 'hw/../multi';", entry_path, &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        /* SOABI symlink escaping ALLOWLIST must be rejected via bare, ./, and ./.so */
        g_assert_false(gum_quick_vm_exec(vm, "import s from 'sneaky';", entry_path, &err));
        g_assert_nonnull(err);
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_exec(vm, "import s from './sneaky';", entry_path, &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "outside allowed"));
        g_clear_error(&err);

        g_assert_false(gum_quick_vm_exec(vm, "import s from './sneaky.so';", entry_path, &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "outside allowed"));
        g_clear_error(&err);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    /* Under DISABLED policy, extensionless ./multi resolves to .so and is still blocked */
    {
        GumQuickVm *vm = new_private_vm(&err);
        g_assert_no_error(err);
        g_autofree gchar *entry_path = g_build_filename(stage, "disabled_entry.mjs", NULL);
        g_assert_false(gum_quick_vm_exec(vm, "import m from './multi';", entry_path, &err));
        g_assert_nonnull(err);
        g_assert_nonnull(strstr(err->message, "disabled"));
        g_clear_error(&err);

        /* C host explicit load resolves SOABI via stem path, .so path, dirpkg, and bare dir */
        g_autofree gchar *multi_stem = g_build_filename(stage, "multi", NULL);
        g_assert_true(gum_quick_vm_load_native_module(vm, multi_stem, "HostMulti", &err));
        g_assert_no_error(err);
        /* Loading same module via .so path is idempotent (same canonical SOABI file) */
        g_assert_true(gum_quick_vm_load_native_module(vm, multi_plain, NULL, &err));
        g_assert_no_error(err);
        g_assert_true(gum_quick_vm_load_native_module(vm, dirpkg, "HostDirPkg", &err));
        g_assert_no_error(err);
        gum_quick_vm_add_native_module_dir(vm, stage);
        g_assert_true(gum_quick_vm_load_native_module(vm, "hw/sensor", "HostSensor", &err));
        g_assert_no_error(err);

        g_assert_true(gum_quick_vm_exec(vm,
            "globalThis.hostLoaded = (HostMulti.bump(1) === 1) && (HostDirPkg.bump(2) === 2) && (HostSensor.bump(3) === 3);",
            "host_soabi.js", &err));
        g_assert_no_error(err);
        g_autoptr(GVariant) hl = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "hostLoaded", &hl, &err));
        g_assert_no_error(err);
        g_assert_true(g_variant_get_boolean(hl));

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
    }

    rm_rf_temp(stage);
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr,
                "Usage: %s <ok.so> <bad_abi.so> <no_sym.so> <fail_init.so> <soabi_ok.so>\n",
                argv[0]);
        return 2;
    }

    const char *ok_so = argv[1];
    const char *bad_abi_so = argv[2];
    const char *no_sym_so = argv[3];
    const char *fail_init_so = argv[4];
    const char *soabi_ok_so = argv[5];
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
        gum_quick_vm_unref(vm);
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

        g_autoptr(GVariant) res = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "res", &res, &err));
        g_assert_no_error(err);
        gboolean same = FALSE;
        gint b1 = 0, b2 = 0, id = 0;
        g_assert_true(g_variant_lookup(res, "same", "b", &same) && same);
        g_assert_true(g_variant_lookup(res, "b1", "i", &b1) && b1 == 5);
        g_assert_true(g_variant_lookup(res, "b2", "i", &b2) && b2 == 99);
        g_assert_true(g_variant_lookup(res, "id", "i", &id) && id == 1);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);
        g_free(ok_base);
        g_free(ok_dir);
        g_unlink(symlink_escape);
        g_free(symlink_escape);
        g_rmdir(allow_dir);
        g_free(allow_dir);
    }

    /* Inspect lifecycle counters from ok_so (loaded & pinned resident via GModule) */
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

        g_autoptr(GVariant) ok = NULL;
        g_assert_true(gum_quick_vm_get_global(vm, "preloadedOk", &ok, &err));
        g_assert_no_error(err);
        g_assert_true(g_variant_get_boolean(ok));

        /* Non-preloaded .so is STILL blocked under DISABLED policy */
        gchar *src_other = g_strdup_printf("import x from '%s';", bad_abi_so);
        g_assert_false(gum_quick_vm_exec(vm, src_other, "other.mjs", &err));
        g_assert_nonnull(err);
        g_clear_error(&err);
        g_free(src_other);

        gum_quick_vm_close(vm);
        gum_quick_vm_unref(vm);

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
        gum_quick_vm_unref(vm1);
        get_counts(&inits, &flushes, &disposes, &finalizes);
        g_assert_cmpint(inits, ==, 4);
        g_assert_cmpint(flushes, ==, 3);
        g_assert_cmpint(disposes, ==, 3);
        g_assert_cmpint(finalizes, ==, 3);

        /* vm2 remains completely healthy and isolated */
        g_autoptr(GVariant) s2 = NULL;
        g_assert_true(gum_quick_vm_get_global(vm2, "s2", &s2, &err));
        g_assert_no_error(err);
        gint cnt2 = 0;
        const gchar *av = NULL;
        g_assert_true(g_variant_lookup(s2, "cnt", "i", &cnt2) && cnt2 == 7);
        g_assert_true(g_variant_lookup(s2, "asyncVal", "&s", &av) && g_strcmp0(av, "TIMER_DONE") == 0);

        gum_quick_vm_close(vm2);
        gum_quick_vm_unref(vm2);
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
        gum_quick_vm_unref(vm);
    }

    /* 6. Python-style SOABI multi-arch native ESM resolution */
    test_soabi_multiarch(ok_so, fail_init_so, soabi_ok_so);

    printf("PASS [test_native_modules] all policy, allowlist, singleton, 4-phase lifecycle, SOABI multi-arch & error checks\n");
    return 0;
}
