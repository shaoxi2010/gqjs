project('gqjs', 'c',
  version: '0.2.0',
  meson_version: '>=1.0.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ],
)

cc = meson.get_compiler('c')
gnome = import('gnome')

glib_dep = dependency('glib-2.0', version: '>=2.66')
gobject_dep = dependency('gobject-2.0', version: '>=2.66')
gmodule_dep = dependency('gmodule-no-export-2.0', version: '>=2.66')
gio_dep = dependency('gio-2.0', version: '>=2.66')
gio_unix_dep = dependency('gio-unix-2.0', version: '>=2.66',
  required: host_machine.system() != 'windows')
sqlite_dep = dependency('sqlite3', required: get_option('sqlite'))
threads_dep = dependency('threads')
dl_dep = cc.find_library('dl', required: false)
m_dep = cc.find_library('m', required: false)
bcrypt_dep = host_machine.system() == 'windows' ? cc.find_library('bcrypt') : []

common_gc_args = [
  '-ffunction-sections',
  '-fdata-sections',
]

gumqjs_link_args = []
gumqjs_lib_link_args = []
gumqjs_lib_link_depends = []
if host_machine.system() == 'linux'
  gumqjs_link_args += '-Wl,--gc-sections'
  gumqjs_lib_link_args = gumqjs_link_args + [
    '-Wl,--version-script=' + (meson.current_source_dir() / 'libgumqjs.map'),
  ]
  gumqjs_lib_link_depends = files('libgumqjs.map')
endif

# ── Native ESM Module SOABI (Python PEP 3149 style) ───────────────────────────
# Format: gqjs-abi<GUM_QUICK_MODULE_ABI_VERSION>-<multiarch>
# e.g.    gqjs-abi1-x86_64-linux-gnu  ->  ext_suffix = .gqjs-abi1-x86_64-linux-gnu.so

gqjs_module_abi_version = '1'

host_cpu_family = host_machine.cpu_family()
host_system = host_machine.system()
host_endian = host_machine.endian()

if host_cpu_family == 'x86'
  gqjs_arch = 'i386'
elif host_cpu_family == 'ppc64'
  gqjs_arch = host_endian == 'little' ? 'powerpc64le' : 'powerpc64'
elif host_cpu_family == 'ppc'
  gqjs_arch = 'powerpc'
elif host_cpu_family == 'mips64'
  gqjs_arch = host_endian == 'little' ? 'mips64el' : 'mips64'
elif host_cpu_family == 'mips'
  gqjs_arch = host_endian == 'little' ? 'mipsel' : 'mips'
else
  gqjs_arch = host_cpu_family
endif

if host_system == 'linux'
  if cc.get_define('__ANDROID__') != ''
    gqjs_os_abi = host_cpu_family == 'arm' ? 'linux-androideabi' : 'linux-android'
  else
    is_glibc = cc.get_define('__GLIBC__', prefix: '#include <limits.h>') != ''
    is_uclibc = cc.get_define('__UCLIBC__', prefix: '#include <limits.h>') != ''
    if is_glibc
      libc_tag = 'gnu'
    elif is_uclibc
      libc_tag = 'uclibc'
    else
      libc_tag = 'musl'
    endif
    if host_cpu_family == 'arm'
      is_hf = cc.get_define('__ARM_PCS_VFP') != ''
      gqjs_os_abi = 'linux-' + libc_tag + (is_hf ? 'eabihf' : 'eabi')
    elif host_cpu_family == 'x86_64' and is_glibc and cc.get_define('__ILP32__') != ''
      gqjs_os_abi = 'linux-gnux32'
    elif host_cpu_family == 'mips64' and is_glibc
      gqjs_os_abi = 'linux-gnuabi64'
    else
      gqjs_os_abi = 'linux-' + libc_tag
    endif
  endif
  gqjs_multiarch = gqjs_arch + '-' + gqjs_os_abi
elif host_system == 'darwin'
  gqjs_multiarch = gqjs_arch + '-darwin'
else
  gqjs_multiarch = gqjs_arch + '-' + host_system
endif

gqjs_soabi_opt = get_option('soabi')
if gqjs_soabi_opt != ''
  gqjs_soabi = gqjs_soabi_opt
else
  gqjs_soabi = 'gqjs-abi' + gqjs_module_abi_version + '-' + gqjs_multiarch
endif

if gqjs_soabi.startswith('.') or gqjs_soabi.endswith('.so') or gqjs_soabi.contains('/')
  error('Option "soabi" must be a plain tag like "gqjs-abi1-x86_64-linux-gnu" without leading ".", trailing ".so", or "/"')
endif

gqjs_ext_suffix = '.' + gqjs_soabi + '.so'
gqjs_module_name_suffix = gqjs_soabi + '.so'

# ── Embedded QuickJS-NG v0.19.0 (unmodified upstream, see UPSTREAM.md) ────────

is_static_build = get_option('default_library') == 'static'

quickjs_c_args = common_gc_args + [
  '-D_GNU_SOURCE',
  '-funsigned-char',
  '-Wno-sign-compare',
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
  '-Wno-implicit-fallthrough',
  '-Wno-array-bounds',
  '-Wno-unused-but-set-variable',
  '-Wno-unused-result',
]
if host_machine.system() != 'windows' or not is_static_build
  # Required for libgumqjs.so and non-Windows export_dynamic static hosts loading .so addons.
  quickjs_c_args += '-DBUILDING_QJS_SHARED'
endif

quickjs_sources = files(
  'gumqjs/quickjs/dtoa.c',
  'gumqjs/quickjs/libregexp.c',
  'gumqjs/quickjs/libunicode.c',
  'gumqjs/quickjs/quickjs.c',
)

quickjs_inc = include_directories('gumqjs/quickjs')

quickjs_lib = static_library('quickjs-ng',
  quickjs_sources,
  include_directories: quickjs_inc,
  c_args: quickjs_c_args,
  gnu_symbol_visibility: 'hidden',
  dependencies: [threads_dep, m_dep],
  install: false,
)

# ── Embedded JS runtime (GLib GResource) ──────────────────────────────────────

gumqjs_runtime = gnome.compile_resources('gumquick-runtime',
  'gumqjs/runtime/runtime.gresource.xml',
  source_dir: 'gumqjs/runtime',
  c_name: 'gum_quick_runtime',
  export: false,
  extra_args: ['--manual-register'],
)

# ── GumQJS core + functional bindings ─────────────────────────────────────────

gumqjs_c_args = common_gc_args + [
  '-D_GNU_SOURCE',
  '-DGQJS_VERSION="' + meson.project_version() + '"',
  '-DGQJS_DATADIR="' + (get_option('prefix') / get_option('datadir')) + '"',
  '-DGQJS_MODULE_ABI_BUILD_VERSION=' + gqjs_module_abi_version + 'u',
  '-DGQJS_SOABI="' + gqjs_soabi + '"',
  '-DGQJS_EXT_SUFFIX="' + gqjs_ext_suffix + '"',
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
]

if sqlite_dep.found()
  gumqjs_c_args += '-DHAVE_SQLITE'
endif

gumqjs_core_sources = files(
  'gumqjs/core/gumquickvm.c',
  'gumqjs/core/gumquickmem.c',
  'gumqjs/core/gumquickloop.c',
  'gumqjs/core/gumquickeval.c',
  'gumqjs/core/gumquickhost.c',
  'gumqjs/core/gumquickesm.c',
  'gumqjs/core/gumquickvalue.c',
  'gumqjs/core/gumquickvariant.c',
  'gumqjs/core/gumquickresource.c',
  'gumqjs/core/gumquickasync.c',
  'gumqjs/core/gumquickcore.c',
)

bindings_glib_sources = files(
  'bindings/glib/gumquickglib.c',
  'bindings/glib/gumquickprocess.c',
  'bindings/glib/gumquicksystem.c',
  'bindings/glib/gumquickpath.c',
  'bindings/glib/gumquickencoding.c',
  'bindings/glib/gumquickkeyfile.c',
  'bindings/glib/gumquickxml.c',
  'bindings/glib/gumquicksubprocess.c',
  'bindings/glib/gumquickchecksum.c',
)

bindings_io_sources = files(
  'bindings/io/gumquickfile.c',
  'bindings/io/gumquickfs.c',
  'bindings/io/gumquickfilemonitor.c',
  'bindings/io/gumquickstream.c',
  'bindings/io/gumquicksocket.c',
  'bindings/io/gumquicktls.c',
  'bindings/io/gumquickdatagram.c',
)

bindings_os_sources = files(
  'bindings/os/gumquickos.c',
  'bindings/os/gumquickunix.c',
  'bindings/os/gumquickunixsignal.c',
  'bindings/os/gumquickunixsocket.c',
)

bindings_dbus_sources = files(
  'bindings/dbus/gumquickdbus.c',
  'bindings/dbus/gumquickdbus-client.c',
  'bindings/dbus/gumquickdbus-export.c',
)

bindings_storage_sources = []
if sqlite_dep.found()
  bindings_storage_sources = files(
    'bindings/storage/gummemoryvfs.c',
    'bindings/storage/gumquickdatabase.c',
  )
endif

gumqjs_sources = [
  gumqjs_core_sources,
  bindings_glib_sources,
  bindings_io_sources,
  bindings_os_sources,
  bindings_dbus_sources,
  bindings_storage_sources,
  gumqjs_runtime,
]

gumqjs_public_inc = include_directories('gumqjs/core')
gumqjs_inc = include_directories(
  'gumqjs/core',
  'gumqjs/quickjs',
  'bindings/glib',
  'bindings/io',
  'bindings/os',
  'bindings/dbus',
  'bindings/storage',
)

gumqjs_deps = [
  glib_dep,
  gobject_dep,
  gmodule_dep,
  gio_dep,
  gio_unix_dep,
  sqlite_dep,
  threads_dep,
  m_dep,
  bcrypt_dep,
]

gumqjs_lib = library('gumqjs',
  gumqjs_sources,
  include_directories: gumqjs_inc,
  c_args: gumqjs_c_args,
  link_args: gumqjs_lib_link_args,
  link_depends: gumqjs_lib_link_depends,
  link_whole: quickjs_lib,
  gnu_symbol_visibility: 'hidden',
  dependencies: gumqjs_deps,
  version: meson.project_version(),
  soversion: '0',
  install: true,
)

gumqjs_dep = declare_dependency(
  link_with: gumqjs_lib,
  include_directories: [gumqjs_public_inc, quickjs_inc],
  dependencies: [glib_dep, gobject_dep, gio_dep],
)

if is_static_build
  # Native .so addons resolve gum_quick_* / JS_* from the host binary when
  # libgumqjs is statically linked, avoiding duplicate runtime / GType copies.
  gumqjs_addon_dep = declare_dependency(
    include_directories: [gumqjs_public_inc, quickjs_inc],
    dependencies: [glib_dep, gobject_dep, gio_dep],
  )
  gumqjs_addon_host_dep = declare_dependency(
    link_whole: gumqjs_lib,
    include_directories: [gumqjs_public_inc, quickjs_inc],
    dependencies: gumqjs_deps,
  )
  gqjs_cli_link_args = []
else
  gumqjs_addon_dep = gumqjs_dep
  gumqjs_addon_host_dep = gumqjs_dep
  gqjs_cli_link_args = gumqjs_link_args
endif

# ── Standalone CLI (tools/gqjs.c) ─────────────────────────────────────────────

gqjs_cli = executable('gqjs',
  'tools/gqjs.c',
  c_args: [
    '-D_GNU_SOURCE',
    '-DGQJS_VERSION="' + meson.project_version() + '"',
    '-DGQJS_DATADIR="' + (get_option('prefix') / get_option('datadir')) + '"',
    '-Wno-unused-parameter',
  ],
  link_args: gqjs_cli_link_args,
  export_dynamic: is_static_build,
  dependencies: [gumqjs_addon_host_dep, gio_unix_dep],
  install: true,
)

# ── Public headers & pkg-config ───────────────────────────────────────────────

install_headers(
  'gumqjs/core/gumdefs.h',
  'gumqjs/core/gumquick.h',
  'gumqjs/core/gumquick-vm.h',
  'gumqjs/core/gumquick-addon.h',
  'gumqjs/quickjs/quickjs.h',
  subdir: 'gumqjs',
)

install_data(
  'js/cli.js',
  'js/dbus.js',
  'js/systemd.js',
  install_dir: get_option('datadir') / 'gumqjs',
)

pkg = import('pkgconfig')
pkg.generate(gumqjs_lib,
  name: 'gumqjs',
  description: 'Lightweight QuickJS-NG + GLib/GIO embedded JavaScript runtime',
  subdirs: 'gumqjs',
  requires: ['glib-2.0', 'gobject-2.0', 'gio-2.0'],
  variables: [
    'moddir=${datadir}/gumqjs',
    'abi_version=' + gqjs_module_abi_version,
    'multiarch=' + gqjs_multiarch,
    'soabi=' + gqjs_soabi,
    'ext_suffix=' + gqjs_ext_suffix,
  ],
)

# ── Tests ─────────────────────────────────────────────────────────────────────
# Divided into two clear suites (+ runnable examples):
#   - suite 'engine'  : standalone JS engine runtime & gqjs CLI tests (tests/engine/)
#   - suite 'library' : embedded C library (libgumqjs) host tests (tests/library/)
#   - suite 'examples': runnable C-lib, embedding & GLib scripts (examples/)

if get_option('build_tests')
  # ── Part 1: JS Engine runtime & CLI tests (tests/engine/) ───────────────────
  engine_test_env = {
    'GQJS_TEST_DIR': meson.current_source_dir() / 'tests/engine',
    'GQJS_JS_DIR': meson.current_source_dir() / 'js',
    'GUM_QUICK_DEBUG_LEAKS': '1',
  }
  engine_suites = [
    ['es_runtime',           'tests/engine/test_es_runtime.js'],
    ['abort_runtime',        'tests/engine/test_abort_runtime.js'],
    ['promise_exceptions',   'tests/engine/test_promise_exceptions.js'],
    ['variant',              'tests/engine/test_variant.js'],
    ['glib_keyfile_checksum','tests/engine/test_glib_keyfile_checksum.js'],
    ['xml',                  'tests/engine/test_xml.js'],
    ['file_fs',              'tests/engine/test_file_fs.js'],
    ['socket_stream',        'tests/engine/test_socket_stream.js'],
    ['subprocess',           'tests/engine/test_subprocess.js'],
    ['scripting',            'tests/engine/test_scripting.js'],
  ]
  if sqlite_dep.found()
    engine_suites += [['sqlite', 'tests/engine/test_sqlite.js']]
  endif

  foreach s : engine_suites
    test(s[0], gqjs_cli,
      args: ['run', meson.current_source_dir() / s[1]],
      env: engine_test_env,
      suite: 'engine',
    )
  endforeach

  dbus_run = find_program('dbus-run-session', required: false)
  if dbus_run.found()
    test('dbus', dbus_run,
      args: ['--', gqjs_cli.full_path(), 'run', meson.current_source_dir() / 'tests/engine/test_dbus.js'],
      env: engine_test_env,
      suite: 'engine',
    )
  endif

  python = find_program('python3', required: false)

  # ── Part 2: Embedded C library host tests (tests/library/) ──────────────────
  test_host_lifecycle = executable('test_host_lifecycle',
    'tests/library/test_host_lifecycle.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
  )
  test('host_lifecycle', test_host_lifecycle,
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'library',
  )

  test_host_interop = executable('test_host_interop',
    'tests/library/test_host_interop.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
  )
  test('host_interop', test_host_interop,
    env: {
      'GQJS_JS_DIR': meson.current_source_dir() / 'js',
      'GUM_QUICK_DEBUG_LEAKS': '1',
    },
    suite: 'library',
  )

  test_addon_ok = shared_module('test_addon_ok',
    'tests/library/test_native_addon.c',
    name_prefix: '',
    c_args: ['-D_GNU_SOURCE', '-DTEST_ADDON_MODE=0', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )
  test_addon_bad_abi = shared_module('test_addon_bad_abi',
    'tests/library/test_native_addon.c',
    name_prefix: '',
    c_args: ['-D_GNU_SOURCE', '-DTEST_ADDON_MODE=1', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )
  test_addon_no_sym = shared_module('test_addon_no_sym',
    'tests/library/test_native_addon.c',
    name_prefix: '',
    c_args: ['-D_GNU_SOURCE', '-DTEST_ADDON_MODE=2', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )
  test_addon_fail_init = shared_module('test_addon_fail_init',
    'tests/library/test_native_addon.c',
    name_prefix: '',
    c_args: ['-D_GNU_SOURCE', '-DTEST_ADDON_MODE=3', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )
  test_addon_soabi = shared_module('test_addon_soabi',
    'tests/library/test_native_addon.c',
    name_prefix: '',
    name_suffix: gqjs_module_name_suffix,
    c_args: [
      '-D_GNU_SOURCE',
      '-DTEST_ADDON_MODE=0',
      '-DTEST_ADDON_NAME="test_addon_soabi"',
      '-Wno-unused-parameter',
    ],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )
  test_native_modules = executable('test_native_modules',
    'tests/library/test_native_modules.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    export_dynamic: is_static_build,
    dependencies: [gumqjs_addon_host_dep, dl_dep],
  )
  test('native_modules', test_native_modules,
    args: [
      test_addon_ok.full_path(),
      test_addon_bad_abi.full_path(),
      test_addon_no_sym.full_path(),
      test_addon_fail_init.full_path(),
      test_addon_soabi.full_path(),
    ],
    depends: [
      test_addon_ok,
      test_addon_bad_abi,
      test_addon_no_sym,
      test_addon_fail_init,
      test_addon_soabi,
    ],
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'library',
  )

  # ── Part 3: Runnable examples verification (examples/) ──────────────────────
  example_native_addon_mod = shared_module('native_addon',
    'examples/01_native_addon.c',
    name_prefix: '',
    name_suffix: gqjs_module_name_suffix,
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )

  # CLI e2e (suite 'engine'; registered here to reuse example_native_addon_mod)
  if python.found()
    test('cli_e2e', python,
      args: [
        meson.current_source_dir() / 'tests/engine/test_cli.py',
        gqjs_cli.full_path(),
        example_native_addon_mod.full_path(),
      ],
      env: {
        'GQJS_JS_DIR': meson.current_source_dir() / 'js',
        'GUM_QUICK_DEBUG_LEAKS': '1',
      },
      depends: [example_native_addon_mod],
      suite: 'engine',
    )
  endif

  example_embed_host_class = executable('example_embed_host_class',
    'examples/03_embed_host_class.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
    install: false,
  )

  example_embed_multithread = executable('example_embed_multithread',
    'examples/04_embed_multithread.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
    install: false,
  )

  example_embed_modular_daemon = executable('example_embed_modular_daemon',
    'examples/08_modular_daemon/main.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep, gio_unix_dep],
    install: false,
  )

  test('example_native_addon', gqjs_cli,
    args: ['run', meson.current_source_dir() / 'examples/01_native_addon.js'],
    env: {
      'GQJS_MODULE_PATH': meson.current_build_dir(),
      'GUM_QUICK_DEBUG_LEAKS': '1',
    },
    depends: [example_native_addon_mod],
    suite: 'examples',
  )
  test('example_embed_host_class', example_embed_host_class,
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'examples',
  )
  test('example_embed_multithread', example_embed_multithread,
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'examples',
  )
  test('example_linux_agent', gqjs_cli,
    args: ['run', meson.current_source_dir() / 'examples/05_linux_agent.js'],
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'examples',
  )
  test('example_cli_tool', gqjs_cli,
    args: [meson.current_source_dir() / 'examples/07_cli_tool.js', 'info', '--delay', '5', '--json'],
    env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
    suite: 'examples',
  )
  if dbus_run.found()
    test('example_dbus_service', dbus_run,
      args: ['--', gqjs_cli.full_path(), 'run', meson.current_source_dir() / 'examples/06_dbus_service.js'],
      env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
      suite: 'examples',
    )
    test('example_modular_daemon', dbus_run,
      args: ['--', gqjs_cli.full_path(), 'run', meson.current_source_dir() / 'examples/08_modular_daemon/main.js'],
      env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
      suite: 'examples',
    )
    test('example_embed_modular_daemon', dbus_run,
      args: [
        '--',
        example_embed_modular_daemon.full_path(),
        '--services-dir',
        meson.current_source_dir() / 'examples/08_modular_daemon/services',
      ],
      env: {'GUM_QUICK_DEBUG_LEAKS': '1'},
      suite: 'examples',
    )
  endif
endif

summary({
  'Version': meson.project_version(),
  'Module ABI': gqjs_module_abi_version,
  'Multiarch': gqjs_multiarch,
  'SOABI': gqjs_soabi,
  'Extension suffix': gqjs_ext_suffix,
  'SQLite': sqlite_dep.found(),
  'Tests': get_option('build_tests'),
}, bool_yn: true)
