project('gqjs', 'c',
  version: '0.2.0',
  meson_version: '>=1.3.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ],
)

cc = meson.get_compiler('c')
python = find_program('python3')

glib_dep = dependency('glib-2.0', version: '>=2.66')
gobject_dep = dependency('gobject-2.0', version: '>=2.66')
gio_dep = dependency('gio-2.0', version: '>=2.66')
gio_unix_dep = dependency('gio-unix-2.0', version: '>=2.66')
sqlite_dep = dependency('sqlite3', required: false)
threads_dep = dependency('threads')
dl_dep = cc.find_library('dl', required: false)
m_dep = cc.find_library('m', required: false)

common_gc_args = [
  '-ffunction-sections',
  '-fdata-sections',
]

gumqjs_link_args = []
if host_machine.system() == 'linux'
  gumqjs_link_args += '-Wl,--gc-sections'
endif

# ── Embedded QuickJS-NG v0.9.0 (unmodified upstream, see UPSTREAM.md) ─────────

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

quickjs_sources = files(
  'gumqjs/quickjs/cutils.c',
  'gumqjs/quickjs/libbf.c',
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
  dependencies: [threads_dep, dl_dep, m_dep],
  install: false,
)

quickjs_dep = declare_dependency(
  link_with: quickjs_lib,
  include_directories: quickjs_inc,
  dependencies: [threads_dep, dl_dep, m_dep],
)

# ── Precompiled JS runtime (gumqjs/runtime/) ──────────────────────────────────

quickcompile_deps = [quickjs_dep, gio_dep]
if meson.is_cross_build()
  native_cc = meson.get_compiler('c', native: true)
  native_quickjs_deps = [
    dependency('threads', native: true),
    native_cc.find_library('dl', required: false),
    native_cc.find_library('m', required: false),
  ]
  quickjs_native_lib = static_library('quickjs-ng-native',
    quickjs_sources,
    include_directories: quickjs_inc,
    c_args: quickjs_c_args,
    gnu_symbol_visibility: 'hidden',
    dependencies: native_quickjs_deps,
    native: true,
    install: false,
  )
  quickcompile_deps = [
    declare_dependency(
      link_with: quickjs_native_lib,
      include_directories: quickjs_inc,
      dependencies: native_quickjs_deps,
    ),
    dependency('gio-2.0', version: '>=2.66', native: true),
  ]
endif

quickcompile = executable('quickcompile',
  'gumqjs/core/gumquickcompile.c',
  dependencies: quickcompile_deps,
  native: meson.is_cross_build(),
  build_by_default: false,
)

gumqjs_runtime_sources = files(
  'gumqjs/runtime/entrypoint.js',
  'gumqjs/runtime/core.js',
  'gumqjs/runtime/abort.js',
  'gumqjs/runtime/error-handler.js',
  'gumqjs/runtime/console.js',
)

gumqjs_runtime = custom_target('gumqjs-runtime',
  input: gumqjs_runtime_sources,
  output: 'gumquick-runtime.h',
  command: [
    python,
    files('gumqjs/runtime/generate-runtime.py'),
    meson.current_build_dir(),
    '@PRIVATE_DIR@',
    meson.current_source_dir() / 'gumqjs',
    quickcompile,
    '@INPUT@',
  ],
)

# ── GumQJS core + functional bindings ─────────────────────────────────────────

gumqjs_c_args = common_gc_args + [
  '-D_GNU_SOURCE',
  '-DGQJS_VERSION="' + meson.project_version() + '"',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-missing-field-initializers',
]

if sqlite_dep.found()
  gumqjs_c_args += '-DHAVE_SQLITE'
endif

host_os = host_machine.system()
if host_os == 'linux'
  gumqjs_c_args += '-DHAVE_LINUX'
elif host_os == 'darwin'
  gumqjs_c_args += '-DHAVE_DARWIN'
elif host_os == 'freebsd'
  gumqjs_c_args += '-DHAVE_FREEBSD'
endif

host_cpu = host_machine.cpu_family()
if host_cpu == 'aarch64'
  gumqjs_c_args += '-DHAVE_ARM64'
elif host_cpu == 'x86' or host_cpu == 'x86_64'
  gumqjs_c_args += '-DHAVE_I386'
elif host_cpu == 'arm'
  gumqjs_c_args += '-DHAVE_ARM'
elif host_cpu == 'mips' or host_cpu == 'mips64'
  gumqjs_c_args += '-DHAVE_MIPS'
endif

gumqjs_core_sources = files(
  'gumqjs/core/gumquickvm.c',
  'gumqjs/core/gumquickeval.c',
  'gumqjs/core/gumquickhost.c',
  'gumqjs/core/gumquickesm.c',
  'gumqjs/core/gumquickvalue.c',
  'gumqjs/core/gumquickvariant.c',
  'gumqjs/core/gumquickobject.c',
  'gumqjs/core/gumquickcore.c',
)

bindings_glib_sources = files(
  'bindings/glib/gumquickglib.c',
  'bindings/glib/gumquickprocess.c',
  'bindings/glib/gumquicksystem.c',
  'bindings/glib/gumquickpath.c',
  'bindings/glib/gumquickencoding.c',
  'bindings/glib/gumquicksignal.c',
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

bindings_dbus_sources = files(
  'bindings/dbus/gumquickdbus.c',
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
  'bindings/dbus',
  'bindings/storage',
)

gumqjs_deps = [
  glib_dep,
  gobject_dep,
  gio_dep,
  gio_unix_dep,
  sqlite_dep,
  threads_dep,
  dl_dep,
  m_dep,
]

gumqjs_lib = library('gumqjs',
  gumqjs_sources,
  include_directories: gumqjs_inc,
  c_args: gumqjs_c_args,
  link_args: gumqjs_link_args,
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

is_static_build = get_option('default_library') == 'static'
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
  'gumqjs/core/gumquickvm.h',
  'gumqjs/quickjs/quickjs.h',
  subdir: 'gumqjs',
)

install_data(
  'js/cli.js',
  install_dir: get_option('datadir') / 'gumqjs/js',
)

pkg = import('pkgconfig')
pkg.generate(gumqjs_lib,
  name: 'gumqjs',
  description: 'Lightweight QuickJS-NG + GLib/GIO embedded JavaScript runtime',
  subdirs: 'gumqjs',
  requires: ['glib-2.0', 'gobject-2.0', 'gio-2.0'],
)

# ── Tests ─────────────────────────────────────────────────────────────────────
# Divided into two clear suites (+ runnable examples):
#   - suite 'engine'  : standalone JS engine runtime & gqjs CLI tests (tests/engine/)
#   - suite 'library' : embedded C library (libgumqjs) host tests (tests/library/)
#   - suite 'examples': runnable C-lib, embedding & GLib scripts (examples/)

if get_option('build_tests')
  # ── Part 1: JS Engine runtime & CLI tests (tests/engine/) ───────────────────
  engine_test_env = {'GQJS_TEST_DIR': meson.current_source_dir() / 'tests/engine'}
  engine_suites = [
    ['es_runtime',           'tests/engine/test_es_runtime.js'],
    ['abort_runtime',        'tests/engine/test_abort_runtime.js'],
    ['promise_exceptions',   'tests/engine/test_promise_exceptions.js'],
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

  test('cli_e2e', python,
    args: [meson.current_source_dir() / 'tests/engine/test_cli.py', gqjs_cli.full_path()],
    suite: 'engine',
  )

  # ── Part 2: Embedded C library host tests (tests/library/) ──────────────────
  test_host_lifecycle = executable('test_host_lifecycle',
    'tests/library/test_host_lifecycle.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
  )
  test('host_lifecycle', test_host_lifecycle, suite: 'library')

  test_host_interop = executable('test_host_interop',
    'tests/library/test_host_interop.c',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    dependencies: [gumqjs_dep],
  )
  test('host_interop', test_host_interop, suite: 'library')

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
    ],
    depends: [test_addon_ok, test_addon_bad_abi, test_addon_no_sym, test_addon_fail_init],
    suite: 'library',
  )

  # ── Part 3: Runnable examples verification (examples/) ──────────────────────
  example_native_addon_mod = shared_module('native_addon',
    'examples/01_native_addon.c',
    name_prefix: '',
    c_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    gnu_symbol_visibility: 'hidden',
    dependencies: [gumqjs_addon_dep],
    install: false,
  )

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
    env: {'GQJS_MODULE_PATH': meson.current_build_dir()},
    depends: [example_native_addon_mod],
    suite: 'examples',
  )
  test('example_embed_host_class', example_embed_host_class, suite: 'examples')
  test('example_embed_multithread', example_embed_multithread, suite: 'examples')
  test('example_linux_agent', gqjs_cli,
    args: ['run', meson.current_source_dir() / 'examples/05_linux_agent.js'],
    suite: 'examples',
  )
  test('example_cli_tool', gqjs_cli,
    args: [meson.current_source_dir() / 'examples/07_cli_tool.js', 'info', '--delay', '5', '--json'],
    suite: 'examples',
  )
  if dbus_run.found()
    test('example_dbus_service', dbus_run,
      args: ['--', gqjs_cli.full_path(), 'run', meson.current_source_dir() / 'examples/06_dbus_service.js'],
      suite: 'examples',
    )
    test('example_modular_daemon', dbus_run,
      args: ['--', gqjs_cli.full_path(), 'run', meson.current_source_dir() / 'examples/08_modular_daemon/main.js'],
      suite: 'examples',
    )
    test('example_embed_modular_daemon', dbus_run,
      args: [
        '--',
        example_embed_modular_daemon.full_path(),
        '--services-dir',
        meson.current_source_dir() / 'examples/08_modular_daemon/services',
      ],
      suite: 'examples',
    )
  endif
endif
