# GumQJS 使用与外部调用开发指南

本文档面向两类使用者：
1. **CLI 独立脚本用户**：使用 `gqjs` 命令行执行、求值或预编译 JavaScript 脚本；
2. **嵌入式 C/C++ 宿主开发者**：链接 `libgumqjs`，通过 **显式事件循环/线程绑定 + 统一 GumJS 原语（`GumQuickVm` / `GumQuickCall` / `GumQuickBindingDef`）** 将 QuickJS-NG + GLib/GIO 运行时嵌入到守护进程、HMI、GTK/Qt 应用或多线程工作池中。

---

## 一、构建、依赖与安装

### 1.1 系统依赖

| 依赖 | Meson `pkg-config` 名称 | 必需 | 用途 |
| :--- | :--- | :---: | :--- |
| GLib / GObject / GModule / GIO | `glib-2.0 >= 2.66`, `gobject-2.0`, `gmodule-no-export-2.0`, `gio-2.0`, `gio-unix-2.0` | 是 | 事件循环、动态模块加载（`GModule`）、异步 I/O、进程、D-Bus、文件监控、`GKeyFile`、`GMarkup` XML、`GVariant` 与 `GResource`（`glib-compile-resources`） |
| SQLite3 | `sqlite3` | 否 | 可选启用 `SqliteDatabase` 与内存 VFS（`-DHAVE_SQLITE`） |
| Meson | `meson >= 1.0.0` | 构建期 | 构建与编译内嵌运行时 `GResource`（`python3` 仅测试期 `cli_e2e` 可选） |

> `gumqjs/quickjs/` 内置 100% 未修改的上游 `quickjs-ng v0.9.0` 源码（静态链接进 `libgumqjs`），无需额外安装 QuickJS。

### 1.2 编译与测试

```bash
meson setup build -Dbuild_tests=true
meson compile -C build

# 运行全部测试套件（engine:12 + library:3 + examples:8，共 23 项）
meson test -C build --print-errorlogs

# 如需静态库构建（libgumqjs.a 已完整内嵌 quickjs-ng，无未解析符号）
meson setup build-static -Ddefault_library=static -Dbuild_tests=true
meson compile -C build-static

# 如需显式启用/禁用 SQLite3 绑定（默认 auto）
meson setup build-nosqlite -Dsqlite=disabled -Dbuild_tests=true

# 安装共享库、头文件、pkg-config 与 gqjs CLI
meson install -C build --destdir=/path/to/staging
```

安装产物包括：
- 共享库：`libgumqjs.so.0`（soversion `0`）
- 公开头文件：`<prefix>/include/gumqjs/{gumquick.h,gumquickvm.h,gumdefs.h,quickjs.h}`
- `pkg-config` 描述文件：`gumqjs.pc`（宿主公开依赖仅需 `glib-2.0`、`gobject-2.0`、`gio-2.0`，同时导出 `datadir`/`moddir`/`abi_version`/`multiarch`/`soabi`/`ext_suffix` 变量）
- 命令行工具：`<prefix>/bin/gqjs`（默认也将 `<prefix>/share/gumqjs` 追加到原生 `.so` 模块搜索目录）
- 独立可选纯 JS 模块：`<prefix>/share/gumqjs/{cli.js,dbus.js,systemd.js}`（支持裸导入 `import { Cli } from 'gumqjs/cli.js'`、`import { DBusProxy } from 'gumqjs/dbus.js'` 与 `import { sdNotify } from 'gumqjs/systemd.js'`，开发期可通过 `GQJS_JS_DIR` 覆盖搜索目录）

---

## 二、独立 CLI (`gqjs`) 使用说明

源码位于 [`tools/gqjs.c`](../tools/gqjs.c)，直接基于 `gum_quick_vm_new(NULL, &err)` 与 `gum_quick_vm_run(vm, TRUE)` 驱动脚本事件循环，并在执行前挂载独立的轻量级 `SIGINT`/`SIGTERM` 信号监听线程（采用与 Node.js 一致的信号语义：当脚本存在活跃 `Os.Unix.onSignal('SIGINT'|'SIGTERM', ...)` 监听器时自动让渡给 JS 处理；无监听器时立即触发 `gum_quick_vm_quit` + `gum_quick_vm_interrupt`，既无早到信号竞态也能即时打断同步死循环）。

### 2.1 子命令、Shebang 直跑与参数透传

```bash
# 1. 运行 JS 源码文件（run 可省略；脚本后的所有参数原样透传给 Process.getArgs()）
gqjs run script.js --port 8080 -v
gqjs script.js --help           # --help 透传给脚本自身，不会被 gqjs 截获

# 2. 作为 Linux 可执行脚本直接运行（文件首行 #!/usr/bin/env gqjs + chmod +x）
./examples/07_cli_tool.js info --json
echo "hello" | ./examples/07_cli_tool.js pipe --upper

# 3. 运行预编译字节码（按后缀 .qjs 或 .qjsc 识别，支持透传参数）
gqjs run script.qjs --flag value

# 4. 内联执行代码片段（支持代码前 -- 保护以及代码后 -- 透传脚本参数）
gqjs eval "console.log(Process.getArgs())" -- -a --name=gqjs

# 5. 将 JS 源码（支持脚本、单文件 ES Module、顶层 await 与首行 #!）预编译为 QuickJS 字节码
#    注意：单文件 ESM 字节码只记录 import specifier，外部依赖模块在运行时相对 .qjs 目录动态加载
gqjs compile app.js -o app.qjs

# 6. 查看版本、SOABI 多架构扩展后缀与帮助
gqjs --version
gqjs --soabi            # 例如 gqjs-abi1-x86_64-linux-gnu
gqjs --ext-suffix       # 例如 .gqjs-abi1-x86_64-linux-gnu.so
gqjs --help
```

### 2.2 输出路由、退出码与保活规则

- **日志与错误输出**：
  - `console.log()` / `console.info()` / `console.debug()` -> `stdout`
  - `console.warn()` / `console.error()` -> `stderr`
  - 同步/异步未捕获异常与未处理 Promise 拒绝 -> 打印堆栈（完整保留 `#!` 首行行号）至 `stderr`，进程退出码为 `1`
- **退出码**：
  - 若脚本调用了 `Process.exit(code)`：立即干净停止当前 VM（不触发错误回调）并返回 `code`
  - 若脚本调用了 `Process.setExitCode(code)` 且正常结束：返回 `code`
  - `0`：正常结束且无未捕获错误，`-h`/`--help` 或 `-V`/`--version`，或收到 `SIGINT`/`SIGTERM` 干净退出
  - `1`：文件读取失败、编译/语法错误，或运行期至少发生 1 次未捕获 JS 异常
  - `2`：`gqjs` CLI 参数缺失/未知选项/`compile` 缺少 `-o`，或使用独立 `js/cli.js` 模块时 `Cli.parse()` 遇到非法参数
- **原生 `.so` 模块（CLI 默认开启，支持 Python SOABI 风格多架构）**：支持在脚本中直接 `import mod, { fn } from './addon'` / `'./addon.so'` 或配置 `GQJS_MODULE_PATH=/dir1:/dir2` 后按模块名/包路径导入（如 `import addon from 'native_addon'`、`import sensor from 'hw/sensor'`），自动优先匹配当前架构的 `.<SOABI>.so` 并向下兼容普通 `.so`。
- **事件循环自动保活条件**（`gum_quick_vm_has_pending_activity`）：
  以下任意一项活跃时，事件循环会保持运行直到全部结束或收到 `SIGINT`/`SIGTERM`：
  - 未触发的 `setTimeout` / `setInterval` / `setImmediate`
  - 进行中的异步操作（`Socket`、`Stream`、`File.readContents/replaceContents/openRead/openWrite`、`KeyFile.save`、`Subprocess.exec/wait`、`DBus.*`、未 settle 的宿主 `GumQuickPromise`）
  - 活跃的 `Fs.watch`、`Os.Unix.onSignal`、D-Bus `exportObject`/`subscribeSignal`/`ownName`/`watchName`、自定义 `GumQuickBindingDef.has_pending_activity`
  - 显式 `Script.pin()` 尚未 `Script.unpin()`，或未排空的 Promise 微任务

---

## 三、作为 C 宿主库外部集成（`GumQuickVm` API）

### 3.1 编译链接方式

**使用 `pkg-config`**：
```bash
gcc host.c $(pkg-config --cflags --libs gumqjs) -o host
```

**在 Meson 项目中集成**：
```meson
gumqjs_dep = dependency('gumqjs')
executable('my_host', 'host.c',
  dependencies: [gumqjs_dep],
)
```

只需包含一个总头文件（自动包含 `gumquickvm.h`、`gumdefs.h` 与 `quickjs.h`）：
```c
#include <gumquick.h>
```

---

### 3.2 事件循环与多线程 VM 绑定模型

`GumQuickVm` **零隐藏后台线程**，仅提供单一构造器 `gum_quick_vm_new(GMainContext *context, GError **error)`，完全对齐 GLib 惯例覆盖两类宿主场景：

| 调用方式 | 绑定目标 | 适用场景 |
| :--- | :--- | :--- |
| `gum_quick_vm_new(NULL, &err)` | 当前线程上下文（`g_main_context_ref_thread_default()`） | CLI、GTK / Qt 主线程（自动命中 `g_main_context_default()`）、**Qt `QThread`**（自动命中 `QEventDispatcherGlib` 推入的线程上下文，无需获取 Qt 内部指针） |
| `gum_quick_vm_new(ctx, &err)` | 调用方创建传入的 `GMainContext *`（如 `g_main_context_new()` 或 `g_main_loop_get_context(loop)`） | 守护进程自定义 `GMainLoop`、单线程多 VM 共享循环、或多线程工作池（每工作线程独立 `GMainContext` 互不干扰） |

**循环驱动、线程所有权与控制接口**：
- `gum_quick_vm_run(vm, exit_when_idle)`：在当前线程驱动该 VM 的事件循环（`exit_when_idle = TRUE` 在全部异步/保活结束后自动返回；`FALSE` 持续运行直到 `gum_quick_vm_quit(vm)`）。
- `gum_quick_vm_quit(vm)`：**线程安全**唤醒并退出 `gum_quick_vm_run()`（即使在进入 `run()` 前一刻调用也不会丢失信号）。
- `gum_quick_vm_pump(vm, may_block)`：推进一次事件循环迭代（适合自定义外层循环或帧循环）。
- `gum_quick_vm_is_owner_thread(vm)` / `gum_quick_vm_bind_current_thread(vm)`：查询或转移 VM 的所属线程（例如主线程初始化并加载脚本，再交给宿主工作线程调用 `bind_current_thread` + `run`）。
- `gum_quick_vm_interrupt(vm)` / `gum_quick_vm_terminate(vm)`：从任意线程安全打断死循环或强停脚本。
- `gum_quick_vm_set_log_handler(...)` / `gum_quick_vm_set_error_handler(...)`：类型化日志与错误回调（含 `message`/`stack`/`file_name`/`line_number`/`column_number`）。
- **脚本参数与宿主安全退出码**（`libgumqjs` 内部**永不调用 libc `exit()`**）：
  - `gum_quick_vm_set_args(vm, argc, argv)` / `gum_quick_vm_set_script_path(vm, path)`：为该 VM 注入 `Process.getArgs()` 与 `Process.getScriptPath()`（`gum_quick_vm_dofile()` 会自动设置规范化后的绝对路径）。
  - `gum_quick_vm_get_exit_code(vm, &has_exited)`：读取脚本通过 `Process.exit(code)` 或 `Process.setExitCode(code)` 设置的退出码；当 JS 调用 `Process.exit(code)` 时仅干净停止该 VM（自动触发 `gum_quick_vm_quit(vm)` 且不污染错误回调），绝不会杀死宿主进程。
- `gum_quick_vm_has_signal_handler(vm, signum, &dispatch_count)`：线程安全查询 JS 当前是否通过 `Os.Unix.onSignal()` 监听指定 Unix 信号（及累计派发次数）；配合 `gum_quick_vm_set_external_signal()` / `gum_quick_vm_deliver_signal()` 可由宿主单源信号线程无竞态地向 VM 投递信号并在无活跃 JS 监听器时触发默认处理（`gqjs` CLI 即采用该机制）。
- `gum_quick_vm_close(vm)`：触发四阶段卸载（取消挂起 GIO/Promise/定时器/自定义 Binding、回收 `JSRuntime`、触发 `GDestroyNotify`）并**消费调用方持有的那份 `GObject` 引用**（内部执行 `g_object_unref(vm)`，调用后不得再释放或访问 `vm`）。

---

### 3.3 统一宿主函数表（`GumQuickFuncDef` + `GumQuickCall`）

外部宿主与内部 `bindings/` 共享**同一套**函数模型与参数解析器：只需一个 `GumQuickFuncDef` 表就能同时覆盖同步调用、原生 `JSValue`、保存 `GumQuickCallback` 与返回异步 `Promise`：

```c
static JSValue hal_set_brightness (GumQuickCall * call, gpointer ud) {
  AppState * app = ud;
  gint level = 0;
  if (!gum_quick_call_parse_args (call, "i", &level))
    return JS_EXCEPTION;
  if (level < 0 || level > 100)
    return gum_quick_call_throw (call, "brightness %d out of [0, 100]", level);

  app->brightness = level;
  return JS_TRUE;
}

static JSValue hal_on_change (GumQuickCall * call, gpointer ud) {
  AppState * app = ud;
  JSValue fn = JS_UNDEFINED;
  if (!gum_quick_call_parse_args (call, "F", &fn))
    return JS_EXCEPTION;
  g_clear_pointer (&app->cb, gum_quick_callback_unref);
  app->cb = gum_quick_call_dup_callback (call, fn);
  return JS_UNDEFINED;
}

static gboolean finish_sensor (gpointer ud) {
  GumQuickPromise * promise = ud;
  gum_quick_promise_resolve (promise, g_variant_new_double (42.5));
  return G_SOURCE_REMOVE;
}

static JSValue hal_read_temp (GumQuickCall * call, gpointer ud) {
  (void) ud;
  GumQuickPromise * promise = NULL;
  JSValue js_promise = gum_quick_call_new_promise (call, &promise);
  if (JS_IsException (js_promise))
    return JS_EXCEPTION;

  GSource * src = g_timeout_source_new (10);
  g_source_set_callback (src, finish_sensor, promise,
      (GDestroyNotify) gum_quick_promise_unref);
  g_source_attach (src, gum_quick_vm_get_context (call->vm));
  g_source_unref (src);
  return js_promise;
}

static const GumQuickFuncDef k_hal[] = {
  { "setBrightness", hal_set_brightness, 1 },
  { "onChange",      hal_on_change,      1 },
  { "readTemp",      hal_read_temp,      0 },
  { NULL, NULL, 0 }
};

gum_quick_vm_register_module (vm, "HmiPanel", k_hal, &app, NULL);
```

**`GumQuickCall` 常用原语速查**：
- `gum_quick_call_parse_args(call, fmt, ...)`：复用完整 GumJS 格式语法（`i/u/q/Q/z/Z/n/t/s/B/G/O/A/V/v/F/|`，含 `'G'`/`'G?'` 自动解析 `GVariant *`；解析出的字符串、`GBytes` 与 `GVariant` 在调用返回时自动释放，需跨调用保留请用 `gum_quick_call_steal_bytes` / `steal_variant`）。
- `gum_quick_call_dup_callback(call, fn)`：包装生命周期安全的 `GumQuickCallback *`。
- `gum_quick_call_new_promise(call, &out_promise)`：创建 JS `Promise` 并自动保活事件循环；任意线程可调 `gum_quick_promise_resolve` / `resolve_bytes` / `reject` / `reject_literal`（JS 线程还可直接调 `gum_quick_promise_resolve_js(promise, value)` 传递任意 `JSValue`，调用方传入的 `value` 引用所有权由本函数消费）；若未 settle 即释放最后引用，自动安全 reject 防挂死。
- `gum_quick_call_new_cancellable_promise(call, options, &out_promise, &out_cancellable)`：解析 JS `AbortSignal` / `{ signal, timeout }` 取消选项，与内置异步 API 共享同一套 `GumQuickCancelLink` 取消广播链（预中止或参数错误时直接返回 rejected `Promise` 且 `*out_promise = NULL`；成功时 `*out_cancellable` 为 `(transfer full)`，由调用方负责 `g_object_unref()`；后台工作线程可直接监听 `*out_cancellable`，取消时自动按 `signal.reason` / `TimeoutError` 拒绝）。
- `gum_quick_call_throw(call, fmt, ...)` / `gum_quick_call_throw_error(call, &gerror)`：抛出 JS `Error`。
- 返回值转换：`JS_NewInt32`/`JS_NewBool`/`JS_NewFloat64`/`JS_NewBigInt64`/`JS_NewBigUint64`/`JS_UNDEFINED`，以及 `gum_quick_string_take_to_js`、`gum_quick_bytes[_take]_to_js`、`gum_quick_variant[_take]_to_js`。

---

### 3.4 四阶段原生 C 类扩展（`GumQuickBindingDef`）

当宿主希望暴露带构造器、原型方法、GC 析构、卸载取消与事件循环保活的**一等原生类**（与内置 `KeyFile`/`Socket`/`DBus` 完全同级）时，使用 `gum_quick_vm_register_binding()`：

```c
static gboolean channel_binding_init (GumQuickVm * vm, JSContext * ctx,
                                      JSValue global_obj, gpointer ud,
                                      GError ** error) {
  ChannelBinding * b = ud;
  JSValue proto = JS_UNDEFINED;

  /* 1. 为本 JSRuntime 分配独立 JSClassID 与原型（proto 为借用引用，勿 JS_FreeValue） */
  gum_quick_vm_create_class (vm, &k_channel_def, &b->class_id, &proto);
  /* 2. 直接用统一 GumQuickFuncDef 挂接原型方法（方法内可用 gum_quick_vm_unwrap） */
  gum_quick_vm_define_funcs (vm, proto, k_channel_methods, b, NULL);
  /* 3. 用 GumQuickFunc 创建真正的 JS 构造器（强制 new，配合 gum_quick_call_new_instance 支持 ES6 子类继承） */
  JSValue ctor = gum_quick_vm_new_constructor (vm, "TelemetryChannel",
      channel_ctor, 1, proto, b);
  JS_DefinePropertyValueStr (ctx, global_obj, "TelemetryChannel", ctor,
      JS_PROP_C_W_E);
  return TRUE;
}

static const GumQuickBindingDef k_channel_binding = {
  .name = "Telemetry",
  .init = channel_binding_init,
  .flush = channel_binding_flush,         /* 卸载开始：取消挂起异步操作、释放 JSValue 强引用 */
  .dispose = channel_binding_dispose,     /* JS_FreeContext 前兜底清理 */
  .finalize = channel_binding_finalize,   /* JS_FreeRuntime 后释放纯 C 资源 */
  .has_pending_activity = channel_binding_has_pending,
};

gum_quick_vm_register_binding (vm, &k_channel_binding, &binding, &err);
```

完整可运行代码见 [`examples/03_embed_host_class.c`](../examples/03_embed_host_class.c)。

---

### 3.5 原生可加载 `.so` 模块（`GumQuickModuleDef`）

对标 Node.js N-API 的 Context-Aware Addon 模型，支持将驱动/外设/业务 C 扩展分散编译为独立 `.so` 并按需加载；模块与 `GumQuickBindingDef` 共享完全对称的四阶段生命周期（`init` -> `flush` -> `dispose` -> `finalize` + `has_pending_activity`），每 VM 独立持有 `user_data`，支持多 VM 隔离与自动卸载排空：

```c
#include <gumquick.h>

static gboolean my_init (GumQuickVm * vm, JSContext * ctx, JSValue exports,
                         gpointer * out_user_data, GError ** error) {
  gum_quick_vm_define_funcs (vm, exports, k_funcs, NULL, NULL);
  *out_user_data = NULL;
  return TRUE;
}

/* 简写宏（仅需 init）；完整四阶段与具名导出请用 GUM_QUICK_MODULE_DEFINE(k_def) */
GUM_QUICK_MODULE (my_addon, my_init)
```

独立编译（零 `node-gyp`，推荐按 Python PEP 3149 风格带上 `ext_suffix` 以支持同目录多架构共存）：
```bash
gcc -shared -fPIC my_addon.c $(pkg-config --cflags --libs gumqjs) \
  -o "my_addon$(pkg-config --variable=ext_suffix gumqjs)"
# 产出例如：my_addon.gqjs-abi1-x86_64-linux-gnu.so / my_addon.gqjs-abi1-aarch64-linux-gnu.so
```

**Python SOABI 风格多架构包与解析规则**：
- **命名格式**：`SOABI = gqjs-abi<ABI版本>-<multiarch>`（如 `gqjs-abi1-x86_64-linux-gnu`、`gqjs-abi1-aarch64-linux-gnu`、`gqjs-abi1-arm-linux-gnueabihf`、`gqjs-abi1-x86_64-linux-musl`），`EXT_SUFFIX = .<SOABI>.so`；构建期默认根据 `host_machine` 与目标编译器宏自动推导（支持交叉编译，亦可经 `-Dsoabi=...` 覆盖），运行期可通过 C API（`gum_quick_get_soabi()` / `gum_quick_get_ext_suffix()`）、JS（`Script.soabi` / `Script.extSuffix`）、CLI（`gqjs --soabi` / `gqjs --ext-suffix`）与 `pkg-config --variable=ext_suffix gumqjs` 查询。
- **解析顺序（优先 `.<SOABI>.so`，向下兼容 `.so`）**：
  - 相对/绝对无后缀导入（`./addon`、`/path/addon`）：`exact` -> `.js` -> `.mjs` -> `.<SOABI>.so` -> `.so` -> 目录 `/index.{js,mjs,<SOABI>.so,so}`（支持纯原生包目录及 `index.js + ./_native.<SOABI>.so` 混合包，编译后的 `.qjs` 字节码同样按宿主架构自动解析）；
  - 显式 `.so` 导入（`./addon.so`、`/path/addon.so`）：未带当前 `EXT_SUFFIX` 时优先尝试 `<stem>.<SOABI>.so`，未命中再回退 `<stem>.so`；
  - `GQJS_MODULE_PATH` / 白名单目录裸导入（支持单名与防 `..` 穿越子路径 `pkg/sub`）：在各搜索目录内按 `.<SOABI>.so` -> `lib*.<SOABI>.so` -> `.so` -> `lib*.so` -> `/index.<SOABI>.so` -> `/index.so` 查找。

**安全策略与加载接口**：
- **嵌入式 VM 默认关闭 JS 侧 `.so` 导入**（`GUM_QUICK_NATIVE_MODULES_DISABLED`），保护沙箱宿主不被半可信脚本任意加载原生动态库（底层经 GLib `GModule` 加载）；
- `gum_quick_vm_add_native_module_dir(vm, dir)` + `gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOWLIST)`：仅允许加载规范化 `realpath` 严格位于白名单目录内的 `.so`（防符号链接与 `..` 逃逸）；
- `gum_quick_vm_set_native_module_policy(vm, GUM_QUICK_NATIVE_MODULES_ALLOW_ALL)`：允许任意 `.so` 路径（`gqjs` CLI 默认模式）；
- `gum_quick_vm_load_native_module(vm, path, global_name, &err)`：由 C 宿主显式加载（不受 JS 策略限制，同样支持裸名、无后缀路径、`.so` 路径与目录包的 SOABI 自动解析），加载后在当前 VM 内成为单例（若 `global_name != NULL` 挂至 `globalThis[global_name]`，且 JS 可直接按模块名 `import` 复用同一导出对象）。

完整示例见 [`examples/01_native_addon.c`](../examples/01_native_addon.c) 与 [`examples/01_native_addon.js`](../examples/01_native_addon.js)。

---

### 3.6 脚本执行、字节码与 C -> JS 调用

- **执行与字节码**：
  - `gum_quick_vm_exec(vm, src, filename, &err)` / `gum_quick_vm_eval(vm, src, filename, &err)` / `gum_quick_vm_dofile(vm, path, &err)`
  - `gum_quick_vm_compile(vm, src, filename, &err)` -> `GBytes *`；`gum_quick_vm_load_bytes(vm, bytecode, &err)`（AOT 预编译/热重载）
- **全局变量与直调函数**：
  - `gum_quick_vm_set_global(vm, "App.config.fps", g_variant_new_int32(60), &err)` / `gum_quick_vm_get_global(...)`
  - `gum_quick_vm_call(vm, "counter.add", args, &err)` / `gum_quick_vm_call_va(vm, "counter.add", &err, "(ii)", 10, 5)`（点分路径自动绑定 `this`）
  - `gum_quick_vm_call_async(vm, "counter.fetchAsync", args, ready_cb, ud, destroy)`（自动 `await` JS `async` 函数返回的 `Promise`，完成回调投递回调用线程的线程默认 `GMainContext`；若 Promise 永不 settle 而被 GC 或 VM 关闭，亦保证异步以错误回调通知调用方）
- **生命周期安全回调句柄**：
  - `gum_quick_callback_call[_va|_async](cb, ...)` / `gum_quick_callback_is_valid(cb)` / `gum_quick_callback_unref(cb)`（即使在 `gum_quick_vm_close(vm)` 之后 unref 或调用也不会 UAF）
- **直接访问 QuickJS**：
  - `gum_quick_vm_get_js_context(vm)` / `gum_quick_vm_get_js_runtime(vm)` + `gum_quick_vm_enter_scope(vm)` / `leave_scope(vm)`

---

### 3.7 `GVariant <-> JS` 类型映射规则（共享 `gumquickvariant` 引擎）

| JS 类型 | `GVariant` 类型 | 说明 |
| :--- | :--- | :--- |
| `undefined` / `null` | `NULL`（容器内为 `mv` Nothing） | 顶层返回 `NULL` 且 `*error == NULL`；数组/对象成员保真 `null` |
| `boolean` | `b` (`G_VARIANT_TYPE_BOOLEAN`) | 精确往返 |
| `number` | `i` / `x` / `d` | 32 位精确整数转 `i`，53 位安全整数转 `x`，其余转 `d` |
| `BigInt` | `x` / `t` | 严格 64 位范围校验（拒绝溢出）；反向转换在 $\pm(2^{53}-1)$ 内返 `number`，超出返精确 `BigInt` |
| `string` | `s` (`G_VARIANT_TYPE_STRING`) | 严格 UTF-8 校验，且 `a{sv}` 字典键拒绝嵌入式 `\0` 字节 |
| `ArrayBuffer` / `TypedArray` / `DataView` | `ay` (`G_VARIANT_TYPE_BYTESTRING`) | 往返拷贝为安全可写 `ArrayBuffer`；已分离（detached）缓冲区将报错拒绝 |
| `Array` | `av` | 递归装箱/拆箱（内置 64 层深度防循环引用保护） |
| 普通对象 `{ k: v }` | `a{sv}` | 枚举自有字符串属性递归装箱/拆箱 |
| 全局 `Variant` 实例 | 精确对应 `v.type` | 直接 `g_variant_ref()` 零拷贝透传给 C 宿主与 D-Bus；C 宿主亦可通过 `gum_quick_variant_new_object(ctx, gvariant)` / `gum_quick_variant_from_object(ctx, jsval)` 直接向 JS 往返传递精确类型的 `Variant` 对象 |

---

## 四、外部集成线程与生命周期纪律

1. **严格单线程亲和 + 自动跨线程路由**：所有 JS 执行都严格发生在 VM 绑定的 `owner_thread` 上（零引擎内部隐藏线程）。当其他线程调用 `exec`/`eval`/`compile`/`call`/`call_async`/`register_*`/`promise_resolve`/`callback_unref`/`quit`/`close` 时，`GumQuickVm` 会自动安全路由或两阶段唤醒（即使在宿主线程正运行 `gum_quick_vm_run()` 时从另一线程调用 `gum_quick_vm_close()` 也能安全卸载退出，不产生死锁）；详见 [`examples/04_embed_multithread.c`](../examples/04_embed_multithread.c)。
2. **`call_async` 回调投递线程**：跨线程发起 `gum_quick_vm_call_async` 时，结果回调会派发回**发起调用时的线程默认 `GMainContext`**，调用线程需运行或迭代该上下文以接收结果。
3. **进程级全局状态**：`Process.setenv` / `Process.chdir` 会修改整个进程状态，多线程多 VM 宿主应避免在脚本中随意修改。
4. **类型安全的原生能力扩展**：所有面向硬件、驱动或业务 C 接口的扩展均可通过 `GumQuickFuncDef`、`GumQuickBindingDef` 或独立原生 `.so` 模块（`GumQuickModuleDef`）接入，避免向脚本暴露裸内存读写与任意符号调用（见 [`examples/01_native_addon.c`](../examples/01_native_addon.c)、[`examples/03_embed_host_class.c`](../examples/03_embed_host_class.c) 与 [`examples/08_modular_daemon/main.c`](../examples/08_modular_daemon/main.c)）。
