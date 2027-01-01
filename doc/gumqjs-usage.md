# GumQJS 使用与外部调用开发指南

本文档面向两类使用者：
1. **CLI 独立脚本用户**：使用 `gqjs` 命令行执行、求值或预编译 JavaScript 脚本；
2. **嵌入式 C/C++ 宿主与原生 `.so` 模块开发者**：链接 `libgumqjs`，通过 **显式事件循环/线程绑定 + 统一公开原语（`GumQuickVm` / `GumQuickCall` / `GumQuickResource` / `GumQuickPromise` / `GumQuickBindingDef` / `GumQuickModuleDef`）** 将 QuickJS-NG + GLib/GIO 运行时嵌入守护进程、HMI、GTK/Qt 应用或多线程工作池中。

---

## 一、构建、依赖与安装

### 1.1 系统依赖

| 依赖 | Meson `pkg-config` 名称 | 必需 | 用途 |
| :--- | :--- | :---: | :--- |
| GLib / GObject / GModule / GIO | `glib-2.0 >= 2.66`, `gobject-2.0`, `gmodule-no-export-2.0`, `gio-2.0`, `gio-unix-2.0` | 是 | 事件循环、动态模块加载（`GModule`）、`GTask` 线程池、异步 I/O、进程、D-Bus、文件监控、`GKeyFile`、`GMarkup` XML、`GVariant` 与 `GResource`（`glib-compile-resources`） |
| SQLite3 | `sqlite3` | 否 | 可选启用 `SqliteDatabase` 与内存 VFS（`-DHAVE_SQLITE`） |
| Meson | `meson >= 1.0.0` | 构建期 | 构建与编译内嵌运行时 `GResource`（`python3` 仅测试期 `cli_e2e` 可选） |

> `gumqjs/quickjs/` 内置 100% 未修改的上游 `quickjs-ng v0.19.0` 源码（静态链接进 `libgumqjs`），无需额外安装 QuickJS。

### 1.2 编译与测试

```bash
meson setup build -Dbuild_tests=true
meson compile -C build

# 运行全部测试套件（engine:13 + library:3 + examples:8，共 24 项）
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
- 公开头文件：`<prefix>/include/gumqjs/{gumquick.h,gumquick-vm.h,gumquick-addon.h,gumdefs.h,quickjs.h}`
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
  - `2`：`gqjs` CLI 参数缺失/未知选项/`compile` 缺少 `-o` 或传入 `.json`/不支持 `--disallow-code-generation-from-strings`，或使用独立 `js/cli.js` 模块时 `Cli.parse()` 遇到非法参数
- **禁用动态代码生成（对齐 Node.js）**：`gqjs [run|eval] --disallow-code-generation-from-strings ...` 禁止 `eval()` / `Function()` / `AsyncFunction` / `GeneratorFunction` / `AsyncGeneratorFunction` 编译字符串（抛防篡改 `EvalError`，非字符串 `eval(x)` 原样返回，C API `gum_quick_vm_eval()` 与正常 ESM 加载不受影响）。
- **JSON 模块与 `with` 导入属性**：`gqjs run` / `eval` 支持静态与动态 `with { type: 'json' }`（拒绝未知属性与裸导 `.json`）；因上游 `quickjs-ng v0.19.0` `JS_WriteObject` 不保留静态导入属性，`gqjs compile` 会拒绝静态 `with { ... }` 与直接编译 `.json`（动态 `import('./x.json', { with: { type: 'json' } })` 可正常编译运行）。
- **原生 `.so` 模块（CLI 默认开启，支持 Python SOABI 风格多架构）**：支持在脚本中直接 `import mod, { fn } from './addon'` / `'./addon.so'` 或配置 `GQJS_MODULE_PATH=/dir1:/dir2` 后按模块名/包路径导入（如 `import addon from 'native_addon'`、`import sensor from 'hw/sensor'`），自动优先匹配当前架构的 `.<SOABI>.so` 并向下兼容普通 `.so`。
- **事件循环自动保活条件**（`gum_quick_vm_has_pending_activity`）：
  以下任意一项活跃时，事件循环会保持运行直到全部结束或收到 `SIGINT`/`SIGTERM`：
  - 未触发的 `setTimeout` / `setInterval` / `setImmediate`
  - 进行中的异步操作（所有未 settle 的统一 `GumQuickPromise`，涵盖内置 `Socket`/`Stream`/`File`/`KeyFile`/`Subprocess`/`DBus`/`sleep` 以及外部宿主/`.so` 创建的回调、`GSource` 与 `GTask` Promise）
  - 处于 `OPEN` 态且带 `GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE` 的 `GumQuickResource`，或处于 `CLOSING` 排空中的资源（`closing_resources`）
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

只需包含一个总头文件（自动聚合 `gumquick-vm.h`、`gumquick-addon.h`、`gumdefs.h` 与 `quickjs.h`）：
```c
#include <gumquick.h>
```

> **统一所有权与自动生命周期契约（5 条铁律，全公开 ABI 严格一致）**：
> 1. **句柄方法永不消费 `@self`（`transfer none`）**：`gum_quick_vm_close`、`gum_quick_source_destroy`、`gum_quick_promise_watch_source`、`gum_quick_promise_discard`、`gum_quick_promise_resolve*`/`reject*` 等所有句柄操作均不消费调用方的引用，可放心与 `g_autoptr(GumQuickVm/Scope/Source/Callback/Resource/Promise)` 搭配。
> 2. **闭包 `(user_data, destroy)` 与 `take_*` 入参无条件接管**：即使 VM 已关闭或调用失败，框架也会立即调用 `destroy` / 释放 `take_*`；**四阶段 `GumQuickBindingDef` / `GumQuickModuleDef` 为事务模型**，`finalize` 仅在 `init()` 返回 `TRUE` 后由 VM 接管调用（`init` 失败则由调用方自行清理）。
> 3. **`GVariant *` 入参统一 `(transfer floating)`**：`ref_sink + unref` 语义——传新构造的 `g_variant_new_*()` 自动消费浮动引用，传调用方持有的强引用仅借用不消费（含 `gum_quick_variant_to_js`）；非浮动所有权转移一律显式标 `take_*` 或 `GError **`。
> 4. **`GumQuickCall *` 解析出的值全部帧借用**：`gum_quick_call_parse_args`、`parse_options` 与 `gum_quick_call_opt_*` 提取的字符串、`GBytes`、`GVariant`、`JSValueConst` 均随当前 C 回调帧自动释放，跨调用留存显式调用 `steal` / `dup` / `ref`。
> 5. **`JSValueConst` = 借用、`JSValue` = 拥有/消费**：所有 `(transfer full)` 指针返回值（`vm_new*`、`source_attach`、`compile_bytecode`、`scope_enter`、`steal_*`、`dup_callback`）均带 `G_GNUC_WARN_UNUSED_RESULT`；局部自建 `JSValue` 推荐用 `g_auto(GumQuickJsVal)` 自动释放。

---

### 3.2 事件循环与多线程 VM 绑定模型

`GumQuickVm` **零隐藏后台线程**，提供 `gum_quick_vm_new(GMainContext *context, GError **error)` 以及带资源配额的 `gum_quick_vm_new_with_options(context, &opts, &err)`，完全对齐 GLib 惯例覆盖两类宿主场景：

| 调用方式 | 绑定目标 | 适用场景 |
| :--- | :--- | :--- |
| `gum_quick_vm_new(NULL, &err)` | 当前线程上下文（`g_main_context_ref_thread_default()`） | CLI、GTK / Qt 主线程（自动命中 `g_main_context_default()`）、**Qt `QThread`**（自动命中 `QEventDispatcherGlib` 推入的线程上下文，无需获取 Qt 内部指针） |
| `gum_quick_vm_new(ctx, &err)` | 调用方创建传入的 `GMainContext *`（如 `g_main_context_new()` 或 `g_main_loop_get_context(loop)`） | 守护进程自定义 `GMainLoop`、单线程多 VM 共享循环、或多线程工作池（每工作线程独立 `GMainContext` 互不干扰） |
| `gum_quick_vm_new_with_options(ctx, &opts, &err)` | 同上，并应用 `GumQuickVmOptions` 配额、分配器与安全选项 | `memory_limit_bytes`（`0` = 不限，统一覆盖 JS 堆 + 已记账外部 `ArrayBuffer`）、`max_stack_size_bytes`（`0` = QuickJS 默认 256 KiB）、`gc_threshold_bytes`（`0` = QuickJS 默认）、`disallow_code_generation`（`TRUE` 时启用 `JS_SetDynamicCodeHooks` 禁止 `eval()`/`Function()` 字符串编译并抛 `EvalError`）、`allocator` / `allocator_opaque`（可选底层 `JSMallocFunctions`，经 `JS_NewRuntime3` 挂载并自动纳入 `O(1)` 内存统计） |

**循环驱动、事件源托管、内存监控、线程所有权与控制接口**：
- `gum_quick_vm_ref(vm)` / `gum_quick_vm_unref(vm)`：**纯不透明 C 句柄引用计数**（不再继承 `GObject`，`unref` 接受 `NULL`，`g_autoptr(GumQuickVm)` 自动调用 `gum_quick_vm_unref`；当最后一份引用归零且未显式关闭时自动执行 `gum_quick_vm_close(vm)` 并通过零窗口 `GumQuickVmAnchor` 锁耦合排空在途异步任务后再释放内存）。
- `gum_quick_vm_get_main_context(vm)`：返回 VM 绑定的 `GMainContext *`（`transfer none`，关闭后返回 `NULL`）。
- `gum_quick_vm_post(vm, func, user_data, destroy)`：**线程安全**向 VM 绑定的 `GMainContext` 投递一次性回调 `void (*func)(GumQuickVm *vm, JSContext *ctx, gpointer ud)`，在 VM 所属线程进入 `GumQuickScope` 后执行（若 VM 正在关闭或已卸载则安全返回 `FALSE` 并立即调 `destroy`）。
- `gum_quick_source_attach(vm, take_source, cancellable, callback, user_data, destroy)` / `gum_quick_vm_watch_source(vm, take_source, cancellable, callback, user_data, destroy)` / `gum_quick_source_{ref,unref,get_vm,set_keep_alive,destroy}`（支持 `g_autoptr(GumQuickSource)`，均 NULL-safe）：托管任意 GLib/GIO `GSource`（`g_timeout_source_new` / `g_unix_fd_source_new` / `g_socket_create_source` 等），无条件接管 `take_source` 与 `user_data`，触发时自动在 VM 线程进入 `GumQuickScope` 调用 `gboolean (*callback)(GumQuickSource *source, JSContext *ctx, gpointer ud)`，默认保活事件循环（可 `set_keep_alive(src, FALSE)`），支持可选 `GCancellable` 与 VM flush 自动销毁；需要手握句柄手动控制时用 `gum_quick_source_attach`（带 `G_GNUC_WARN_UNUSED_RESULT`），阅后即焚直接用 `gum_quick_vm_watch_source`（返回 `gboolean`，无须管理句柄引用）。
- `gum_quick_vm_get_memory_usage(vm, &usage)`：`O(1)` 非遍历获取当前 VM 内存快照（`js_malloc_bytes`/`js_malloc_count`/`js_peak_bytes`/`external_bytes`/`external_count`/`total_bytes`/`peak_total_bytes`/`memory_limit_bytes`）；配合 `gum_quick_array_buffer_new_external(ctx, data, len, destroy, ud, flags)`（`GUM_QUICK_AB_FLAG_{ACCOUNTED,READONLY,PINNED}`，入参即无条件接管所有权，配额超限/OOM 时自动调 `destroy`）实现零拷贝受控外部缓冲。
- `gum_quick_vm_gc(vm)`：在 VM 所属线程触发一次完整 QuickJS 垃圾回收（不隐式调用 `malloc_trim(0)`）。
- `gum_quick_vm_is_executing(vm, &enter_mono_us, &exec_seq)` / `gum_quick_vm_interrupt_if_seq(vm, expected_seq)`：线程安全获取当前是否处于活跃 JS 执行切片、切片进入时间（微秒单调时钟）与单调递增切片序号，配合 `interrupt_if_seq` 实现两阶段看门狗软打断且不误伤下一切片。
- `gum_quick_vm_set_exit_handler(vm, cb, ud, destroy)`：注册 `Process.exit()` 事件回调（最外层 JS Scope 退栈解锁后在 VM 线程同步触发，勿在回调内同步调用 `gum_quick_vm_close()`）。
- `gum_quick_vm_set_subprocess_hook(vm, hook, ud, destroy)`：在 `Subprocess.spawn()`/`Subprocess.exec()` 启动前介入 `GSubprocessLauncher` 与 `argv`（纯 GIO 扩展点：宿主可按需清洗环境、按 `argv` 返回 `GError` 拦截，或在 Unix/Linux 宿主侧通过 `g_subprocess_launcher_set_child_setup()` 设置 `oom_score_adj` / `PR_SET_PDEATHSIG` 等策略；请勿调用 `g_subprocess_launcher_set_flags()` 覆写 stdio 管道标志）。
- `gum_quick_vm_add_module_dir_alias(vm, prefix, dir)`：按需懒加载裸 ESM 模块前缀（如 `"app/"` 或 `"@app/"` -> 磁盘目录），支持最长前缀匹配、严格 `realpath` 目录围栏（拦截符号链接逃逸与 `.so` 夹带）且命中前缀解析失败时直接报错不静默回退。
- `gum_quick_vm_run(vm, exit_when_idle)`：在当前线程驱动该 VM 的事件循环（`exit_when_idle = TRUE` 在全部异步/保活结束后自动返回；`FALSE` 持续运行直到 `gum_quick_vm_quit(vm)`）。
- `gum_quick_vm_quit(vm)`：**线程安全**唤醒并退出 `gum_quick_vm_run()`（即使在进入 `run()` 前一刻调用也不会丢失信号）。
- `gum_quick_vm_pump(vm, may_block)`：推进一次事件循环迭代（适合自定义外层循环或帧循环）。
- `gum_quick_vm_is_owner_thread(vm)` / `gum_quick_vm_bind_current_thread(vm)`：查询或转移 VM 的所属线程（例如主线程初始化并加载脚本，再交给宿主工作线程调用 `bind_current_thread` + `run`）。
- `gum_quick_vm_interrupt(vm)` / `gum_quick_vm_terminate(vm)`：从任意线程安全打断死循环或强停脚本。
- `gum_quick_vm_set_log_handler(...)` / `gum_quick_vm_set_error_handler(...)`：类型化日志与错误回调（首位参数均带触发事件的 `GumQuickVm *vm`，错误含 `message`/`stack`/`file_name`/`line_number`/`column_number`）。
- **脚本参数与宿主安全退出码**（`libgumqjs` 内部**永不调用 libc `exit()`**）：
  - `gum_quick_vm_set_args(vm, argc, argv)` / `gum_quick_vm_set_script_path(vm, path)`：为该 VM 注入 `Process.getArgs()` 与 `Process.getScriptPath()`（`gum_quick_vm_dofile()` 会自动设置规范化后的绝对路径）。
  - `gum_quick_vm_get_exit_code(vm, &has_exited)`：读取脚本通过 `Process.exit(code)` 或 `Process.setExitCode(code)` 设置的退出码；当 JS 调用 `Process.exit(code)` 时仅干净停止该 VM（自动触发 `gum_quick_vm_quit(vm)` 且不污染错误回调），绝不会杀死宿主进程。
- `gum_quick_vm_has_signal_handler(vm, signum, &dispatch_count)`：线程安全查询 JS 当前是否通过 `Os.Unix.onSignal()` 监听指定 Unix 信号（及累计派发次数）；配合 `gum_quick_vm_set_external_signal()` / `gum_quick_vm_deliver_signal()` 可由宿主单源信号线程无竞态地向 VM 投递信号并在无活跃 JS 监听器时触发默认处理（`gqjs` CLI 即采用该机制）。
- `gum_quick_vm_close(vm)`：幂等触发四阶段卸载（取消并排空 `DRAIN_ON_FLUSH` 异步任务与 `closing_resources`、回收 `JSRuntime`、触发 `GDestroyNotify`）；**采用 `transfer none` 语义，不消费调用方的 `GumQuickVm` 引用**（可与 `g_autoptr(GumQuickVm)` 自然搭配，或显式跟一句 `gum_quick_vm_unref(vm)`；若未显式调用，最后一份 `gum_quick_vm_unref(vm)` 也会自动补调并完成排空）。

---

### 3.3 统一宿主函数表（`GumQuickFuncDef` + `GumQuickCall`）

外部 C 宿主、独立 `.so` 模块与内置 `bindings/` 共享**完全同一套**函数模型、参数解析器、生命周期管理器（`GumQuickResource`）和异步引擎（`GumQuickPromise`）：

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
  JSValueConst fn = JS_UNDEFINED;
  if (!gum_quick_call_parse_args (call, "F", &fn))
    return JS_EXCEPTION;
  g_clear_pointer (&app->cb, gum_quick_callback_unref);
  app->cb = gum_quick_call_dup_callback (call, fn);
  return JS_UNDEFINED;
}

static const GumQuickFuncDef k_hal[] = {
  GUM_QUICK_FUNC ("setBrightness", hal_set_brightness, 1),
  GUM_QUICK_FUNC ("onChange",      hal_on_change,      1),
  GUM_QUICK_FUNC_END,
};

gum_quick_vm_register_module (vm, "HmiPanel", k_hal, &app, NULL);
```

**`GumQuickCall` 基础原语速查**：
- `gum_quick_call_parse_args(call, fmt, ...)`：按格式串一次性校验并解包参数（解析出的 `const char *`、`GBytes *` 与 `GVariant *` 在调用返回时自动释放，需跨调用保留请调 `gum_quick_call_steal_bytes(call, b)` / `gum_quick_call_steal_variant(call, v)` 或自行 `ref`）：

| 格式符 | C 输出指针 | 接受的 JS 输入 | 说明 |
| :--- | :--- | :--- | :--- |
| `i` / `u` | `gint *` / `guint *` | 严格有限整数 `number` 或范围内 `BigInt` | 拒绝小数、`NaN`、溢出 |
| `q` / `Q` | `gint64 *` / `guint64 *` | 有限整数 `number` / `BigInt`（加 `~` 允许十进制/`0x` 字符串） | 64 位整数 |
| `z` / `Z` | `gssize *` / `gsize *` | 有限整数 `number` / `BigInt`（`Z` 要求非负） | 长度/偏移 |
| `n` / `t` | `gdouble *` / `gboolean *` | `n`：`number`/`BigInt`；`t`：**严格 `boolean`** | 浮点 / 布尔 |
| `s` / `s?` | `const char **` | 严格 `string`（拒绝嵌入 `\0`；`?` 允许 `null`） | 自动释放 |
| `y` / `y?` | `GumQuickBytesView *` | 零拷贝只读视图（`ArrayBuffer`/`TypedArray`/`DataView`）；`new ArrayBuffer(0)` 归一为 `data=""` + `size=0`，`y?` 传 `null`/`undefined` 得 `data=NULL` | 全部参数求值后再提取指针，防重入 `ab.transfer()` UAF；仅限当前同步 C 帧借用 |
| `B` / `B~` / `B?` | `GBytes **` | `ArrayBuffer`/`TypedArray`/`DataView`/`number[]`（`~` 额外接受 UTF-8 `string`；`?` 允许 `null`） | 自动释放 |
| `G` / `G?` | `GVariant **` | 任意可转 `GVariant` 的 JS 值（`?` 允许 `null`/`undefined` 得 `NULL`） | 自动释放 |
| `O` / `A` / `V` / `v` | `JSValueConst *` | `O` 非空对象、`A` 数组、`V` 对象或字符串（加 `?` 均允许 `null`）；**`v` 任意值（含 `null`/`undefined`，可选 `options` 推荐用 `v`）** | 帧借用，勿释放 |
| `F` / `F?` / `F{a,b?}` | `JSValueConst *` | `Function`（`F{a,b?}` 从配置对象提取命名回调函数） | 跨调用保存请用 `dup_callback` |
| `\|` | *(分隔符)* | 之后参数全部可选；显式传 `undefined` 时保留调用方初始化的默认值 | — |

- `gum_quick_call_parse_options(call, options_val, &plain_opts)`：校验 `undefined`/`null`/`AbortSignal`/纯选项对象，将取消态暂存在 `call` 栈帧中（早退报错自动清理；随后调用任意 Promise/GIO/Thread API 自动消费一次不重调 getter），并输出可供帧借用读取器 **`gum_quick_call_opt_{bool,int,uint,int64,string,bytes,func}(call, obj, key, &out[, &present])`** 读取的 `plain_opts`——提取出的 `const gchar *`、`GBytes *`、`JSValueConst` 全部随 `call` 返回自动释放，且字段缺省/`undefined`/`null` 时保持调用方预设的 `*out` 不变（跨调用留存可 `g_strdup` / `gum_quick_call_steal_bytes` / `gum_quick_call_dup_callback`）。
- **`g_auto(GumQuickJsVal)` 栈作用域 RAII**：构造多字段原生 JS 对象/数组时，用 `g_auto(GumQuickJsVal) obj = gum_quick_js_val_new(ctx, JS_NewObject(ctx));` + `gum_quick_js_val_reset(&item, ctx, ...)` + `return gum_quick_js_val_steal(&obj);` 彻底消除多错误出口与循环中遗漏 `JS_FreeValue` 的泄漏（空初始化宏 `GUM_QUICK_JS_VAL_INIT`）。
- `gum_quick_js_to_strv()` / `gum_quick_strv_to_js()`：`GStrv <-> JS string[]` 双向转换辅助。
- `gum_quick_call_dup_callback(call, fn)`：包装生命周期安全的 `GumQuickCallback *`。
- `gum_quick_throw(ctx, fmt, ...)` / `gum_quick_throw_type(ctx, fmt, ...)` / `gum_quick_throw_range(ctx, fmt, ...)` / `gum_quick_throw_error(ctx, &gerror)`（及 `GumQuickCall` 便捷别名 `gum_quick_call_throw*`）：抛出不限长度 UTF-8 语义化 JS `Error`（`throw_error` 接管并清空 `*gerror`，自动附加结构化 `err.code` / `err.domain` / `err.dbusName`）。
- `GUM_QUICK_ASYNC_FUNC(name, fn, len)`（置 `GUM_QUICK_FUNC_FLAG_ASYNC`）：跳板层自动将函数内抛出的 `JS_EXCEPTION`（不可捕获退出异常除外）转为 rejected `Promise`，异步方法内可直接 `return JS_EXCEPTION` 而无需到处手写 `gum_quick_call_reject_exception(call)`。
- **结构化 `GError` -> JS `Error` 自动映射**（`gum_quick_call_throw_error`、`gum_quick_promise_reject`、`gum_quick_resource_finish_close`、`gum_quick_call_run_in_thread` 的 `*error` 均走同一规则）：
  - `err.message`：来自 `GError.message`；`err.domain`：来自 `g_quark_to_string(error->domain)`（如 `"g-io-error-quark"`）；
  - `err.code`：常见 `G_IO_ERROR_*` 自动映射为标准 POSIX/Node 风格错误码（如 `NOT_FOUND` -> `'ENOENT'`、`PERMISSION_DENIED` -> `'EACCES'`、`EXISTS` -> `'EEXIST'`、`INVALID_ARGUMENT` / `INVALID_DATA` -> `'EINVAL'`、`CANCELLED` -> `'ECANCELED'`、`TIMED_OUT` -> `'ETIMEDOUT'`、`WOULD_BLOCK` -> `'EAGAIN'`、`BUSY` -> `'EBUSY'`、`CLOSED` -> `'EBADF'`、`CONNECTION_REFUSED` -> `'ECONNREFUSED'`）；
  - `err.dbusName`：若为 GDBus 远端错误，自动剥离并保留原始 D-Bus 错误名。
- 返回值与类型转换：`JS_NewInt32`/`JS_NewBool`/`JS_NewFloat64`/`JS_NewBigInt64`/`JS_NewBigUint64`/`JS_UNDEFINED`，以及 `gum_quick_string_take_to_js`、`gum_quick_bytes[_take]_to_js`、`gum_quick_variant_to_js`（`(transfer floating)`，自动 sink 浮动引用、借用强引用）、`gum_quick_variant_take_to_js`（`(transfer full)`）与 `gboolean gum_quick_js_to_variant(ctx, val, &out_variant, &err)`（区分 `undefined`/`null` 返回 `TRUE` + `out_variant == NULL` 与非法类型返回 `FALSE` + `err`）。

---

### 3.4 公开资源生命周期管理器（`GumQuickResource`）

当你的原生 C 类需要 **父子严格析构顺序**（如父连接/数据库必须等子流/子语句先释放）、**关闭前排空在途异步操作**（如 `await dev.close()` 等待读写/线程任务结束后再关句柄）、**事件循环保活** 或 **串行队列** 时，直接托管给公开的 `GumQuickResource`（与内置 `IOStream`/`Socket`/`Subprocess`/`SqliteDatabase` 共享同一套实现），无需手写 `closed` 标志、`finalizer`、引用计数或 `addon_flush`。

#### 3.4.1 核心设计（三轴正交）与轻量纯 C 类
1. **轻量纯 C 句柄类（无需父子/异步排空时）**：直接在 `GumQuickClassDef` 设置 `.opaque_destroy = my_free`（自动装配共享 $O(1)$ 析构器，无需手写 `JSClassDef.finalizer`），配合 `gum_quick_call_new_object` / `gum_quick_object_wrap`（OOM 时自动调 `opaque_destroy` 防泄漏）与 `gum_quick_call_unwrap_object` / `gum_quick_object_unwrap` 即可完成封装。
2. **重型托管类（`GumQuickResource` 三轴正交）**：
   - **C 原子 `ref_count`（与 JS wrapper 生命周期解耦）**：JS 对象仅持一份指向 `GumQuickResource` 的引用，声明式 `GumQuickClassDef.resource_ops != NULL` 时框架自动装配内部资源析构器；子资源在构造期直接持父资源 1 份 C 引用（无 JS 引用环、无需 `.gc_mark`），在任意 GC 顺序或 `JS_FreeRuntime` 阶段都严格保证**子先于父释放**。
   - **业务状态机 `GumQuickResourceState`（`OPEN -> CLOSING -> CLOSED`）**：`OPEN` 时接受新操作；进入 `CLOSING` 后立即拒收新操作、取消串行队列中未开始任务、触发单次 `on_cancel` 与 `GCancellable` 并向子树级联；仅在 `pending == 0` 时真正关闭底层句柄。
   - **排空计数 `pending`**：仅统计绑定到本资源的活跃 `GumQuickPromise` 以及处于关闭中的子资源票据，驱动 `CLOSING -> CLOSED` 在 $O(1)$ 内完成。

#### 3.4.2 `GumQuickResourceOps` 与标志位

```c
/* 静态虚表（同类实例共用；所有钩子均可选，destroy 绝不默认 g_object_unref） */
typedef struct _GumQuickResourceOps {
  void (* on_cancel) (gpointer handle);                           /* close/flush 单次打断钩子（JS 线程） */
  gboolean (* close_sync) (gpointer handle, GError ** error);     /* 同步关闭（与 close_async 互斥；JS 线程） */
  void (* close_async) (GumQuickResource * res, gpointer handle); /* 异步关闭；收口须调 finish_close() */
  GDestroyNotify destroy;                                         /* ref_count 归零时最终释放 C 句柄 */
} GumQuickResourceOps;
```

| 标志位（`GumQuickResourceFlags`） | 语义 | 典型场景 |
| :--- | :--- | :--- |
| `GUM_QUICK_RESOURCE_FLAG_NONE` | 默认：父子各自执行自身关闭回调，且子关闭完成后才关父 | `SqliteDatabase -> SqliteStatement`、独立异步父子句柄 |
| `GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN` | 父关闭句柄内部会连带关闭子句柄：父先排空全部子操作，不单独调子 `close_*`，父关完直接标子为 `CLOSED` | `GIOStream -> GInputStream / GOutputStream` |
| `GUM_QUICK_RESOURCE_FLAG_KEEP_ALIVE` | 资源处于 `OPEN` 态期间自动保活 VM 事件循环（`close` 或 VM `flush` 时自动释放） | 长期监听型原生对象 / 设备订阅句柄 |
| `GUM_QUICK_RESOURCE_FLAG_SERIALIZED` | 挂载到本资源的 `gum_quick_call_submit_async()`、`gum_quick_call_submit_gio()` 与 `gum_quick_call_run_in_thread()` 任务自动按 FIFO 串行派发（零额外互斥锁，支持队中即时取消） | 非线程安全的外设/流/串口/SPI/加密芯片/数据库句柄 |

#### 3.4.3 完整 API 签名与所有权契约

| 函数签名 | 线程安全 | 所有权与关键契约 |
| :--- | :---: | :--- |
| `JSValue gum_quick_call_new_resource (GumQuickCall *call, const GumQuickClassDef *cls, gpointer handle, GumQuickResource *parent, GumQuickResource **out_res)` / `JSValue gum_quick_resource_wrap (GumQuickVm *vm, const GumQuickClassDef *cls, gpointer handle, GumQuickResource *parent, GumQuickResource **out_res)` | 仅 JS 线程 | **统一入口（配合声明式 `GumQuickClassDef`）**：前者在构造器内分配支持 ES6 子类继承的实例，后者在工厂/GIO 回调中包装实例；**入参即无条件接管 `handle` 所有权**（OOM 时自动调 `cls->resource_ops->destroy(handle)` 防泄漏） |
| `GumQuickResource * gum_quick_resource_ref (GumQuickResource *self)` / `void gum_quick_resource_unref (GumQuickResource *self)` | **任意线程** | C 原子引用计数（`unref` NULL-safe，支持 `g_autoptr(GumQuickResource)`）；非 JS 线程释放最后引用且 VM 仍活时自动投递回 JS 线程销毁 |
| `gpointer gum_quick_resource_get_handle (const GumQuickResource *self)` | 任意线程 | 返回绑定句柄（在 `ref_count > 0` 期间有效） |
| `gboolean gum_quick_resource_is_open (const GumQuickResource *self)` | 仅 JS 线程 | 仅在 `state == OPEN` 且 VM 未 `flushing` 时返回 `TRUE` |
| `GCancellable * gum_quick_resource_get_cancellable (GumQuickResource *self)` | 仅 JS 线程 | 返回**借用** `GCancellable *`（懒创建；跨线程使用请自行 `g_object_ref`）；`close()` 或 VM flush 时自动 cancel |
| `gboolean gum_quick_call_unwrap_resource (GumQuickCall *call, const GumQuickClassDef *cls, gboolean require_open, GumQuickResource **out_res, gpointer *out_handle)` / `gboolean gum_quick_resource_unwrap (GumQuickVm *vm, JSValueConst val, const GumQuickClassDef *cls, gboolean require_open, GumQuickResource **out_res, gpointer *out_handle)` | 仅 JS 线程 | 按声明式 `const GumQuickClassDef *` 解包 `call->this_val` 或任意 `JSValueConst val`；`require_open = TRUE` 且资源已关闭或 VM 正在 flush 时自动抛 `"resource is closed"` |
| `gboolean gum_quick_resource_close_sync (GumQuickResource *self, GError **error)` | 仅 JS 线程 | 纯同步子树立即自底向上关闭（幂等）；若子树存在未决异步任务、`serial_queue` 未空或任一需独立关闭节点定义了 `close_async`，**不修改状态**并置 `G_IO_ERROR_PENDING` 返回 `FALSE` |
| `JSValue gum_quick_call_close_resource_async (GumQuickCall *call, GumQuickResource *self, JSValue closed_value)` | 仅 JS 线程 | 返回 `Promise` 并**消费 `closed_value` 所有权**（切勿再 `JS_FreeValue`）；空闲纯同步树走零分配快路径；并发重复 `close()` 自动合并 waiter；已 `CLOSED` 时直接 resolve `closed_value` |
| `void gum_quick_resource_finish_close (GumQuickResource *self, const GError *error)` | **任意线程** | 结束 `ops->close_async`（内部拷贝 `error`，调用方仍须 `g_clear_error`）；内置原子 CAS 幂等保护，重复调用无害 |

#### 3.4.4 常见边界规则与范例

- **在已关闭父资源下创建子资源**：`gum_quick_resource_wrap(..., parent, ...)` 会立即生成 `CLOSED` 态子资源（保证 `conn.close(); conn.output.write(...)` 返回受控拒绝而非崩溃）；如果你的工厂方法（如 `db.prepare()`）希望在父关闭时当场抛错，先用 `gum_quick_call_unwrap_resource(..., require_open = TRUE, ...)` 校验父对象即可。
- **未显式 `close()` 的兜底**：纯同步资源若直到 GC（含 `gum_quick_vm_close()` 卸载期）仍未显式 `close()`，`GumQuickResource` 会自动按**先子后父**顺序补调 `ops->close_sync` 再调 `ops->destroy`。

**范例 A：同步父子树 / 串行资源**（如设备与通道、数据库与语句）：
```c
static gboolean dev_close_sync (gpointer handle, GError ** error) {
  MyDevice * dev = handle;
  if (dev->fd >= 0 && close (dev->fd) < 0) {
    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
        "close failed: %s", g_strerror (errno));
    dev->fd = -1;
    return FALSE;
  }
  dev->fd = -1;
  return TRUE;
}
static void dev_destroy (gpointer handle) { g_free (handle); }

static const GumQuickResourceOps k_dev_ops = {
  .close_sync = dev_close_sync,
  .destroy = dev_destroy,
};
static const GumQuickClassDef k_dev_class = {
  .name = "MyDevice",
  .ctor = dev_ctor,
  .ctor_length = 1,
  .flags = GUM_QUICK_CLASS_FLAG_AUTO_ASYNC_CLOSE, /* 自动安装 close() + [Symbol.asyncDispose]() */
  .resource_ops = &k_dev_ops,
  .resource_flags = GUM_QUICK_RESOURCE_FLAG_SERIALIZED,
  .methods = k_dev_methods,
};

/* 在 ctor 内一句完成 ES6 子类感知分配 + 资源绑定（OOM 自动调 destroy） */
return gum_quick_call_new_resource (call, &k_dev_class, dev, NULL, NULL);
```

**范例 B：异步关闭 `close_async` + `gum_quick_resource_finish_close()`**（含失败上报）：
```c
static void on_stream_closed (GObject * src, GAsyncResult * ar, gpointer ud) {
  GumQuickResource * res = ud;
  GError * error = NULL;
  g_io_stream_close_finish (G_IO_STREAM (src), ar, &error);
  /* error != NULL 时 await close() 自动以结构化 Error 拒绝；NULL 时 resolve */
  gum_quick_resource_finish_close (res, error);
  g_clear_error (&error);
  gum_quick_resource_unref (res);
}

static void stream_close_async (GumQuickResource * res, gpointer handle) {
  /* 传给异步回调前务必 gum_quick_resource_ref(res)，在回调结束时 unref */
  g_io_stream_close_async (G_IO_STREAM (handle), G_PRIORITY_DEFAULT, NULL,
      on_stream_closed, gum_quick_resource_ref (res));
}

static const GumQuickResourceOps k_stream_ops = {
  .close_async = stream_close_async,
  .destroy = g_object_unref,
};
```

---

### 3.5 统一异步机制（`GumQuickPromise`、`GSource` 托管与 `GTask` 线程池）

外部 C 宿主、`.so` 模块与内置 `bindings/` 共享同一个 `GumQuickPromise`，覆盖三类异步场景并全部接入统一的 `AbortSignal` / `{ signal, timeout }` 取消广播链与 VM 停机排空机制。

> **如何选型（按“底层 C 库是否已有异步通知”划分，而非“是否属于 GLib”）**：
> - 直接用 `GumQuickPromise` **并不要求底层工作跑在 GLib 事件循环里**——`resolve`/`resolve_bytes`/`reject`/`reject_literal` 全部线程安全，框架会自动跨线程投递回 VM 的 `js_context`。
> - 只有底层**仅有纯同步阻塞 C 函数**（既无回调也没有可 poll 的 fd/`GSource`）且你不想手写线程池与队列时，才需要 `gum_quick_call_run_in_thread()`（`GTask`）。

| 异步形态 | 推荐入口 | 执行线程 | 自动保活 & Flush 行为 | 适用场景 |
| :--- | :--- | :--- | :--- | :--- |
| **1. 回调 / 外部线程驱动** | `gum_quick_call_new_promise(call, &opts, &p)` / `submit_async` | 由调用方决定（**任意线程**直接调 `resolve`/`reject`，无需套 `GTask`） | 未绑定资源时默认 flush 立即脱钩（可传 `DRAIN_ON_FLUSH`）；**绑定 `resource` 时强制 `DRAIN_ON_FLUSH`**；`submit_async` 接入泛化 `FLAG_SERIALIZED` FIFO 队列 | 第三方自带回调线程的异步 SDK、Qt 信号槽、自建 `pthread`/`GThread` |
| **2. 一等 GIO 异步桥** | `gum_quick_call_new_gio_promise` / `gum_quick_call_submit_gio` + `gum_quick_promise_gio_callback` | GIO 异步派发回 VM `js_context` 线程 | **始终强制 `DRAIN_ON_FLUSH`**；`submit_gio` 自动走资源 `FLAG_SERIALIZED` 串行队列；内置 `finish_fn` / 可选 `abort_fn` 与 `throw_error_with_prop` | 所有 `g_*_async` / `g_*_finish` GIO 接口（文件、流、Socket、D-Bus、子进程） |
| **3. `GSource` 事件源托管** | `gum_quick_call_watch_source`（一步）或 `new_promise` + `gum_quick_promise_watch_source` | VM 的 `js_context` 线程（零额外线程） | 通过 `GClosure` 统一支持全部标准 GLib/GIO `GSource`；`watch_source` 不消费 `promise` 引用（与 `g_autoptr` 安全搭配），仅消费 `take_source` 与 `user_data`，取消/超时/flush 自动 `g_source_destroy` 并 reject | 定时器、`GSocketSource`、`GPollableInputStream`、`g_unix_fd_source_new` |
| **4. 阻塞 C 线程池（`GTask`）** | `gum_quick_call_run_in_thread` | `work_fn` 在 GLib `GTask` 线程池；`finish_fn` & `task_data_destroy` 严格在 `js_context` 线程 | 构建于 Layer 0 `submit_async` 之上，**始终强制 `DRAIN_ON_FLUSH`**；配合 `FLAG_SERIALIZED` 自动按 FIFO 串行排队，队中取消不进入工作线程 | 纯同步阻塞 C 库（ioctl、I2C/SPI、压缩/编解码、重计算） |

#### 3.5.1 完整 API 签名与所有权契约

| 函数签名 | 线程安全 | 所有权与关键契约 |
| :--- | :---: | :--- |
| `JSValue gum_quick_call_new_promise (GumQuickCall *call, const GumQuickPromiseOptions *options, GumQuickPromise **out_promise)` | 仅 JS 线程 | **三合一统一构造器**（`options == NULL` 为默认裸 Promise；`options->js_options` 为 `const JSValueConst *` 指针避免 C99 零初始化陷阱，支持自动消费 `parse_options()` 暂存态与 `default_timeout_ms` 兜底）；`*out_promise` 返回 `(transfer full)`，配合 `g_autoptr(GumQuickPromise)`；**失败判据统一写 `if (p == NULL) return js_promise;`** |
| `JSValue gum_quick_call_watch_source (GumQuickCall *call, const GumQuickPromiseOptions *options, GSource *take_source, GumQuickPromiseSourceFunc func, gpointer user_data, GDestroyNotify user_data_destroy)` | 仅 JS 线程 | **一步非串行 `GSource` 快捷包装**（无条件接管 `take_source` 与 `user_data`；如需接入 `FLAG_SERIALIZED` 队列请用 `submit_async` + `promise_watch_source`） |
| `JSValue gum_quick_call_submit_async (GumQuickCall *call, const GumQuickPromiseOptions *options, gpointer op_data, GDestroyNotify op_data_destroy, GumQuickAsyncStartFunc start_fn)` | 仅 JS 线程 | Layer 0 泛化异步提交：绑定 `FLAG_SERIALIZED` 资源时自动 FIFO 排队 + 队中即时取消，空闲时零队列节点直调 `start_fn(promise, handle, op_data)`（接管 `promise` 1 份 `user_ref`） |
| `JSValue gum_quick_call_new_gio_promise (..., GCancellable **out_cancellable, gpointer *out_gio_data)` / `JSValue gum_quick_call_submit_gio (...)` + `void gum_quick_promise_gio_callback (...)` | 仅 JS 线程发起 | Layer 1 一等 GIO 桥（强制 `DRAIN_ON_FLUSH`）：`new_gio_promise` 零额外句柄地输出借用 `out_cancellable`（可选）与不透明 `out_gio_data` 直接传给 `g_*_async(..., cancellable, gum_quick_promise_gio_callback, gio_data)`（**失败判据 `if (gio_data == NULL) return js_promise;`**）；`submit_gio` 自动接入资源串行队列；`finish_fn` 仅在 VM 存活时进入 `GumQuickScope` 执行，可选 `abort_fn` 供 VM 卸载时安全关闭句柄 |
| `JSValue gum_quick_promise_throw_error_with_prop (GumQuickPromise *p, JSContext *ctx, GError **error, const gchar *prop_name, JSValue prop_val)` | 仅 JS 线程 | 在 `finish_fn` 中抛出带半程负载（如 `partialData`/`partialSize`）的结构化错误（始终消费 `prop_val`）；命中超时或 `AbortSignal` 时构造全新 `TimeoutError`/`AbortError` + `{ cause: signal.reason }` 挂载 `prop_name`，绝不篡改共享 `signal.reason` |
| `JSValue gum_quick_call_run_in_thread (GumQuickCall *call, const GumQuickPromiseOptions *options, gpointer task_data, GDestroyNotify task_data_destroy, GumQuickAsyncWorkFunc work_fn, GumQuickAsyncFinishFunc finish_fn)` | 仅 JS 线程 | 6 参 GLib `GTask` 统一接口（接收 `GumQuickPromiseOptions` 与 `new_promise`/`submit_async` 完全一致，构建于 `submit_async` 之上，强制 `DRAIN_ON_FLUSH`）；立即接管 `task_data` 所有权（即使创建期失败也会立即调 `task_data_destroy` 不泄漏）；`finish_fn` 可为 `NULL`（成功时 resolve `undefined`） |
| `GumQuickPromise * gum_quick_promise_ref (GumQuickPromise *self)` / `void gum_quick_promise_unref (GumQuickPromise *self)` | **任意线程** | 增减 `user_refs`（`unref` NULL-safe，支持 `g_autoptr(GumQuickPromise)`）；未 settle 前归零会自动走 Abandoned 安全 reject |
| `void gum_quick_promise_resolve (GumQuickPromise *self, GVariant *value)` / `void gum_quick_promise_resolve_va (GumQuickPromise *self, const gchar *format, ...)` | **任意线程** | `resolve` 遵循 `(transfer floating)`（`NULL` resolve `undefined`）；`resolve_va` 按 GLib format 一步构造单个 `GVariant` 并 resolve（`format == NULL/""` resolve `undefined`），均不消费 `self` |
| `void gum_quick_promise_resolve_bytes (GumQuickPromise *self, GBytes *value)` / `void gum_quick_promise_resolve_take_bytes (GumQuickPromise *self, GBytes *take_value)` | **任意线程** | `resolve_bytes` 借用并内部 `g_bytes_ref`；`resolve_take_bytes` 无条件接管 `take_value` 引用（适合搭配 `g_steal_pointer` 零冗余 unref） |
| `void gum_quick_promise_reject (GumQuickPromise *self, const GError *error)` / `void gum_quick_promise_reject_take_error (GumQuickPromise *self, GError **error)` / `void gum_quick_promise_reject_literal (GumQuickPromise *self, const gchar *message)` | **任意线程** | `reject` 借用并拷贝 `error`；`reject_take_error` 接管并清空 `*error`（置 `NULL`，零额外 `g_error_free`）；跨线程完整保留 `err.code` / `err.domain` / `err.dbusName` |
| `GumQuickVm * gum_quick_promise_get_vm (const GumQuickPromise *self)` / `GCancellable * gum_quick_promise_get_cancellable (GumQuickPromise *self)` / `GumQuickResource * gum_quick_promise_get_resource (const GumQuickPromise *self)` | **仅 JS 线程** | 返回**借用指针**（跨线程使用前须在 JS 线程先 `gum_quick_vm_ref` / `g_object_ref` / `gum_quick_resource_ref`） |
| `void gum_quick_promise_set_user_data (GumQuickPromise *self, gpointer user_data, GDestroyNotify destroy)` / `gpointer gum_quick_promise_get_user_data (const GumQuickPromise *self)` | **仅 JS 线程** | 挂接单份任务上下文；settle 时在微任务运行前自动销毁（`DETACHED` 时延后至全部 `mem_refs` 归零释放） |
| `void gum_quick_promise_watch_source (GumQuickPromise *self, GSource *take_source, GumQuickPromiseSourceFunc func, gpointer user_data, GDestroyNotify user_data_destroy)` | **仅 JS 线程** | 基于 `GumQuickSource` 将 `take_source` 附着到 VM 的 `js_context` 并绑定 `gboolean (*func)(GumQuickPromise *p, JSContext *ctx, gpointer ud)`；**不消费 `@self`（`transfer none`，内部自动 `ref`，与 `g_autoptr` 安全搭配）**，无条件接管 `take_source` 与 `user_data`，取消/超时/flush 自动销毁 |
| `void gum_quick_promise_discard (GumQuickPromise *self, JSValue take_js_promise)` | **仅 JS 线程** | 静默撤销尚未返回给 JS 的 pending Promise：进入 `DETACHED`、释放 `take_js_promise`，**绝不触发 `reject_fn` 或 `unhandledRejection`**，不消费 `@self`（用于本地早退并改返 `JS_EXCEPTION` 时防泄漏与幽灵拒绝） |
| `void gum_quick_promise_resolve_js (GumQuickPromise *self, JSValue take_value)` / `void gum_quick_promise_reject_js (GumQuickPromise *self, JSValue take_error)` | **仅 JS 线程** | **消费传入 `JSValue` 的所有权**（勿再 `JS_FreeValue`），不消费 `@self`；`reject_js` 自动应用 `AbortSignal.reason` 归因 |

#### 3.5.2 失败路径与 Promise 自身失败契约（必读）

异步编程最容易踩坑的不是成功分支，而是**业务失败、取消、以及 Promise 自身失败**。以下三组规则无需翻源码即可完全掌握：

**1. 业务主动返回失败的写法**
- **回调 / `GSource` 路径**：
  - 推荐优先用结构化 `GError`：`gum_quick_promise_reject(p, err)`（JS 侧可按 `err.code === 'ENOENT'` / `'EINVAL'` / `'EACCES'` 精确分支）；
  - 简单文案错误：`gum_quick_promise_reject_literal(p, "device busy")`；
  - 需在 JS 线程抛出自定义 JS 错误对象（如 `TypeError` 或附加属性）：`gum_quick_promise_reject_js(p, js_err)`；
  - 参数解析或前置检查在创建 Promise 前失败：调用 `return gum_quick_call_reject_exception(call);`（把已抛异常转成 rejected `Promise` 返回，不让异步方法同步 throw）。
- **`GTask`（`gum_quick_call_run_in_thread`）路径**：
  - 在 `work_fn` 中失败：`g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "..."); return FALSE;`（若返回 `FALSE` 但未填 `*error`，框架自动兜底 `GUM_ERROR_FAILED` `"async work failed"`）；
  - 在 `finish_fn` 中失败：直接调 `gum_quick_throw*` / `gum_quick_throw_error(ctx, &err)` / `gum_quick_promise_throw_error_with_prop(...)` 返回 `JS_EXCEPTION`，自动转为 rejected `Promise`。

**2. Promise 自身失败与异常边界（全场景）**

| 阶段 | 触发条件 | 实际行为（无需担心泄漏或挂死） |
| :--- | :--- | :--- |
| **创建期** | 绑定的 `resource` 已 `CLOSING`/`CLOSED` | `new_promise` / `submit_*` / `run_in_thread` 置 `*out_promise = NULL`，**直接返回已 rejected 的 `Promise`（`"resource is closed"`）**；同步调 `op_data_destroy`/`task_data_destroy` |
| **创建期** | VM 正在卸载 / 已关闭 | `new_promise` / `submit_*` / `run_in_thread` 均置 `*out_promise = NULL` 并返回已 rejected 的 `Promise`（`"VM is unloading"`） |
| **创建期** | `options` 非法（如 `{ timeout: -1 }`、传函数）或 `AbortSignal` 已预中止 | 短路不分配对象，置 `*out_promise = NULL`，返回已 rejected 的 `Promise`（`TypeError`/`RangeError` 或原始 `signal.reason`） |
| **创建期** | QuickJS OOM | 置 `*out_promise = NULL`，返回 `JS_EXCEPTION` |
| **运行期** | **遗弃（Abandoned）**：`user_refs` 归零却从未调 `resolve`/`reject` | 自动投递回 JS 线程以 `"async host function abandoned Promise without resolving"`（或 `signal.reason`）**自动 reject**，并释放 `resource->pending` 与 `core` pin，**`await` 绝不挂死** |
| **结算期** | `resolve` 转 JS 值时抛异常（如 OOM） | `do_settle` 自动捕获 `JS_IsException` 并转走 `reject_fn` |
| **结算期** | 重复 / 竞争 / 迟到 `resolve` 或 `reject` | `PENDING -> SETTLING` 原子 CAS 保证**仅首次生效**；后续调用是安全 no-op（floating `GVariant` / `JSValue` 均被安全释放） |
| **结算期** | 非 JS 线程误调 `resolve_js` / `reject_js` | 触发 `g_critical` 拦截而不破坏 `JSContext`（后续 `unref` 走 Abandoned 安全 reject） |
| **卸载期** | `gum_quick_vm_close()` 期间仍有未决 Promise | 非排空裸 Promise/`watch_source` 立即 `DETACHED` 脱钩；`DRAIN_ON_FLUSH` 等待 C 回调/`work_fn` 排空并释放 `user_data`/`task_data`，**卸载期间不再执行 `finish_fn` 或任何用户 `.then`/`.catch`** |
| **JS 侧** | 调用方未 `.catch()` 任何 rejected Promise | 微任务排空后由 QuickJS Rejection Tracker 路由至 `gum_quick_vm_set_error_handler()`（CLI 打印堆栈并返回退出码 `1`） |

> **C 侧头号防呆红线**：调用 `gum_quick_call_new_promise()` 判早退**必须写 `if (promise == NULL) return js_promise;`**，调用 `gum_quick_call_new_gio_promise()` 判早退**必须写 `if (gio_data == NULL) return js_promise;`**，不要用 `JS_IsException(js_promise)`——因为资源关闭、参数错误与预中止返回的是**合法的 rejected `Promise` 对象**而不是 `JS_EXCEPTION`。

**3. `GTask`（`run_in_thread`）三回调调用保证与 `finish_fn` 语义**

| 回调 | 执行线程 | 调用保证 | 职责与报错语义 |
| :--- | :---: | :--- | :--- |
| `work_fn(handle, task_data, cancellable, error)` | GLib 线程池 | 仅在未被提前取消时调用 | 执行纯 C 阻塞操作（严禁触碰 `JSContext`）；失败或感知取消时设置 `*error` 并 `return FALSE` |
| `finish_fn(promise, ctx, handle, task_data)` | VM `js_context` 线程 | **仅在 `work_fn` 返回 `TRUE` 且 VM 仍存活时调用**；若 `work_fn` 失败、被取消或 VM 正在卸载则**绝不调用** | 把成功的 C 结果转为 `JSValue`（或写回 JS 线程独占字段）。若后处理/校验失败，直接调 `gum_quick_throw*` / `gum_quick_throw_error(ctx, &err)` 返回 `JS_EXCEPTION` 即可自动转为 rejected `Promise` |
| `task_data_destroy(task_data)` | VM `js_context` 线程 | **100% 保证调用且仅调一次**（成功、失败、取消、队中取消、创建期失败、VM 卸载全部保证） | **所有 `task_data` 内存与临时资源释放必须放这里**，绝不要依赖 `finish_fn` 释放 |

**4. `GTask` 被 `AbortSignal` / `{ timeout }` / `resource.close()` 取消的 4 阶段行为**
1. **调用前信号已中止**：直接短路返回 rejected `Promise`（reason = `signal.reason`），立即调 `task_data_destroy`，不入队、不进线程池；
2. **在 `FLAG_SERIALIZED` 串行队列排队中**：高优先级 `GCancellableSource` 立即摘队、在 JS 线程调 `task_data_destroy` 并以 `signal.reason` / `TimeoutError` reject，**完全不进入 `work_fn`**，且不影响队列中其余正常任务；
3. **已提交 GLib 线程池但尚未进入 `work_fn`**：线程池入口先检 `g_cancellable_set_error_if_cancelled()`，直接以 `G_IO_ERROR_CANCELLED` 返回并在 `on_ready` 归因为 `signal.reason` / `TimeoutError` reject；
4. **正在 `work_fn` 内执行**：`work_fn` 轮询或等待 `g_cancellable_set_error_if_cancelled(cancellable, error)` 返回 `FALSE` 后，Promise 自动以 `signal.reason` / `TimeoutError` reject；若 `work_fn` 已完成工作并返回 `TRUE` 才在尾部收到取消，因框架显式设置 `g_task_set_check_cancellable(FALSE)`，会如实返回已提交结果而非谎报取消。

#### 3.5.3 完整范例：成功 + 业务失败 + 取消

**路径 3：`GSource` 托管短接口（`gum_quick_call_watch_source`，含成功与结构化 `GError` 失败）**
```c
static gboolean on_sensor_ready (GumQuickPromise * p, JSContext * ctx, gpointer ud) {
  const gchar * ch = ud;
  (void) ctx;

  /* 业务失败：直接转移并清空 GError（JS 收到 err.code === 'ENOENT'） */
  if (ch[0] == '\0' || g_strcmp0 (ch, "offline") == 0) {
    GError * err = g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
        "sensor '%s' is offline", ch);
    gum_quick_promise_reject_take_error (p, &err);
    return G_SOURCE_REMOVE;
  }

  /* 业务成功：一步按 format 构造 GVariant 并 resolve */
  gum_quick_promise_resolve_va (p, "d", 36.75);
  return G_SOURCE_REMOVE;
}

static JSValue read_sensor_async (GumQuickCall * call, gpointer ud) {
  const gchar * ch = NULL;
  guint delay_ms = 5;
  JSValueConst opts = JS_UNDEFINED;
  (void) ud;
  if (!gum_quick_call_parse_args (call, "s|uv", &ch, &delay_ms, &opts))
    return JS_EXCEPTION; /* 搭配 GUM_QUICK_ASYNC_FUNC 自动转 rejected Promise */

  const GumQuickPromiseOptions popts = { .js_options = &opts };
  /* 一步创建并托管 GSource（无条件接管 GSource 与 user_data；需先持句柄或串行队列时用 new_promise/submit_async + promise_watch_source） */
  return gum_quick_call_watch_source (call, &popts,
      g_timeout_source_new (delay_ms), on_sensor_ready, g_strdup (ch), g_free);
}
```

**路径 3：阻塞 C 线程池短接口（`gum_quick_call_run_in_thread`，含工作线程错误、`AbortSignal` 响应与 `FLAG_SERIALIZED`）**
```c
typedef struct { gdouble sample; guint delay_ms; } SampleWork;

/* 1. 运行在 GLib GTask 线程池（纯 C，严禁接触 JSContext/JSValue） */
static gboolean sample_work (gpointer handle, gpointer task_data,
                             GCancellable * cancellable, GError ** error) {
  SampleWork * w = task_data;
  guint elapsed = 0;
  (void) handle;

  /* 业务失败：设置 *error 并返回 FALSE -> JS Promise 自动以 err.code='EINVAL' 拒绝 */
  if (!isfinite (w->sample) || w->sample < 0.0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
        "sample must be non-negative (got %g)", w->sample);
    return FALSE;
  }

  /* 响应 AbortSignal / timeout / resource.close() 取消 */
  while (elapsed < w->delay_ms) {
    if (g_cancellable_set_error_if_cancelled (cancellable, error))
      return FALSE;
    guint step = MIN (5u, w->delay_ms - elapsed);
    g_usleep ((gulong) step * 1000ul);
    elapsed += step;
  }
  return TRUE;
}

/* 2. 仅在 work_fn 返 TRUE 且 VM 存活时在 js_context 线程调用；
 *    直接调 gum_quick_throw* 返 JS_EXCEPTION 即可使 Promise 失败 */
static JSValue sample_finish (GumQuickPromise * promise, JSContext * ctx,
                              gpointer handle, gpointer task_data) {
  DeviceChannel * ch = handle;
  SampleWork * w = task_data;
  (void) promise;

  if (w->sample > 1000.0) {
    GError * err = g_error_new (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
        "sample %g exceeds channel limit 1000", w->sample);
    return gum_quick_throw_error (ctx, &err);
  }

  ch->sum += w->sample;
  ch->count++;
  return JS_NewInt32 (ctx, ch->count); /* 正常成功：作为 Promise resolve 值 */
}

/* 3. JS 入口：绑定带 FLAG_SERIALIZED 的资源，自动 FIFO 串行 + 队中取消 + 关机排空 */
static JSValue channel_sample_async (GumQuickCall * call, gpointer ud) {
  GumQuickResource * res = NULL;
  gdouble sample = 0.0;
  guint delay_ms = 5;
  JSValueConst opts = JS_UNDEFINED;
  (void) ud;

  if (!gum_quick_call_unwrap_resource (call, &k_channel_class, TRUE, &res, NULL))
    return JS_EXCEPTION;
  if (!gum_quick_call_parse_args (call, "n|uv", &sample, &delay_ms, &opts))
    return JS_EXCEPTION;

  SampleWork * w = g_new0 (SampleWork, 1);
  w->sample = sample;
  w->delay_ms = delay_ms;
  const GumQuickPromiseOptions popts = { .resource = res, .js_options = &opts };
  return gum_quick_call_run_in_thread (call, &popts, w, g_free,
      sample_work, sample_finish);
}
```

完整可运行示例见 [`examples/01_native_addon.c`](../examples/01_native_addon.c) 与 [`examples/01_native_addon.js`](../examples/01_native_addon.js)（涵盖成功、结构化 `GError` 拒绝、`GSource` 超时取消、`GTask` 工作线程失败、`GTask` 在途与排队取消以及关闭后拒绝）。

---

### 3.6 四阶段原生 C 类扩展（`GumQuickBindingDef`）

当宿主希望暴露带构造器、原型方法、GC 析构、卸载取消与事件循环保活的**一等原生类**（与内置 `KeyFile`/`Socket`/`DBus` 完全同级）时，使用 `gum_quick_vm_register_binding()`（若类实例本身交给 `GumQuickResource` + `GumQuickPromise` 托管，通常甚至无需实现自定义 `flush` 与 `has_pending_activity`）：

```c
static gboolean channel_binding_init (GumQuickVm * vm, JSContext * ctx,
                                      JSValueConst global_obj, gpointer ud,
                                      GError ** error) {
  (void) ctx; (void) error;
  /* 声明式一键注册：自动分配 per-VM JSClassID、挂接方法/属性与构造器，支持 parent 继承、opaque_destroy 与 AUTO_*_CLOSE */
  return gum_quick_vm_register_class (vm, &k_channel_class, global_obj, ud, NULL);
}

static const GumQuickBindingDef k_channel_binding = {
  .name = "Telemetry",
  .init = channel_binding_init,
  .flush = channel_binding_flush,         /* 卸载开始：取消自定义非托管异步操作、释放 JSValue 强引用 */
  .dispose = channel_binding_dispose,     /* JS_FreeContext 前兜底清理 */
  .finalize = channel_binding_finalize,   /* 事务契约：仅 init 返回 TRUE 后在 JS_FreeRuntime 后释放纯 C 资源 */
  .has_pending_activity = channel_binding_has_pending,
};

gum_quick_vm_register_binding (vm, &k_channel_binding, &binding, &err);
```

完整可运行代码见 [`examples/03_embed_host_class.c`](../examples/03_embed_host_class.c)。

---

### 3.7 原生可加载 `.so` 模块（`GumQuickModuleDef`）

对标 Node.js N-API 的 Context-Aware Addon 模型，支持将驱动/外设/业务 C 扩展分散编译为独立 `.so` 并按需加载；模块与 `GumQuickBindingDef` 共享完全对称的四阶段生命周期（`init` -> `flush` -> `dispose` -> `finalize` + `has_pending_activity`），每 VM 独立持有 `user_data`，支持多 VM 隔离与自动卸载排空。借助声明式 `GumQuickModuleDef`（`funcs`/`classes`/`extra_exports`，`init` 接收 `JSValueConst exports` 且 `finalize` 仅在 `init` 返回 `TRUE` 后执行）+ `GumQuickClassDef` + `gum_quick_call_watch_source()` + `gum_quick_call_run_in_thread()`，无额外模块状态的 `.so` 扩展甚至**连 `init` 与 `AddonState` 都不必手写**（见 [`examples/01_native_addon.c`](../examples/01_native_addon.c)）：

```c
#include <gumquick.h>

static const GumQuickFuncDef k_funcs[] = {
  GUM_QUICK_FUNC ("add", addon_add, 2),
  GUM_QUICK_ASYNC_FUNC ("readSensorAsync", addon_read_sensor_async, 1),
  GUM_QUICK_FUNC_END,
};

static const GumQuickClassDef * const k_classes[] = {
  &k_channel_class,
  NULL,
};

static const GumQuickModuleDef k_my_addon_def = {
  .abi_version = GUM_QUICK_MODULE_ABI_VERSION,
  .name = "my_addon",
  .funcs = k_funcs,
  .classes = k_classes,
};

GUM_QUICK_MODULE_DEFINE (k_my_addon_def)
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

### 3.8 脚本执行、字节码与 C -> JS 调用

- **执行与字节码**：
  - `gum_quick_vm_exec(vm, src, filename, &err)` / `gum_quick_vm_eval(vm, src, filename, &out_res, &err)` / `gum_quick_vm_dofile(vm, path, &err)`（`eval` 返回 `gboolean` 严格区分 JS `undefined`/`null` 与执行错误；传 `out_res == NULL` 跳过 `JS -> GVariant` 转换）
  - `gum_quick_compile_bytecode(src, filename, &err)` -> `GBytes *`（带 `G_GNUC_WARN_UNUSED_RESULT`，无需先创建 VM，`gqjs compile` 与宿主直接调用）；`gum_quick_vm_load_bytes(vm, bytecode, &err)`（AOT 预编译/热重载）
- **全局变量与直调函数**（统一返回 `gboolean`，`out_result`/`out_value` 为可选 `(transfer full)` `GVariant **`，搭配 `g_autoptr(GVariant)`；传 `NULL` 跳过 `JS -> GVariant` 序列化，允许安全忽略返回函数/Symbol 等不可序列化 JS 值）：
  - `gum_quick_vm_set_global(vm, "App.config.fps", g_variant_new_int32(60), &err)` / `gum_quick_vm_get_global(vm, "App.config.fps", &out_val, &err)`
  - `gum_quick_vm_call(vm, "counter.add", args, &out_res, &err)` / `gum_quick_vm_call_va(vm, "counter.add", &out_res, &err, "(ii)", 10, 5)`（点分路径自动绑定 `this`）
  - `gum_quick_vm_call_async(vm, "counter.fetchAsync", args, ready_cb, ud, destroy)`（自动 `await` JS `async` 函数返回的 `Promise`，完成回调入参 `result`/`error` 均为 `(transfer none)` 借用，投递回调用线程的线程默认 `GMainContext`；若 Promise 永不 settle 而被 GC 或 VM 关闭，亦保证异步以错误回调通知调用方）
- **生命周期安全回调句柄**：
  - `gum_quick_callback_call(cb, args, &out_res, &err)` / `gum_quick_callback_call_va(cb, &out_res, &err, fmt, ...)` / `gum_quick_callback_call_async(cb, ...)` / `gum_quick_callback_is_valid(cb)` / `gum_quick_callback_unref(cb)`（即使在 `gum_quick_vm_close(vm)` 之后 unref 或调用也不会 UAF）
- **直接访问 QuickJS 与托管事件源**：
  - `gum_quick_vm_get_js_context(vm)` / `gum_quick_vm_get_js_runtime(vm)` + 纯不透明 `g_autoptr(GumQuickScope) scope = gum_quick_scope_enter(vm)` / `gum_quick_scope_get_js_context(scope)` / `gum_quick_scope_leave(scope)`（NULL-safe，若 VM 正在关闭或已卸载返回 `NULL`）
  - `gum_quick_vm_post(vm, func, ud, destroy)`（任意线程投递一次性 JS-scope 回调）、`gum_quick_source_attach(...)`（返回句柄）与 `gum_quick_vm_watch_source(...)`（阅后即焚）

---

### 3.9 `GVariant <-> JS` 类型映射规则（共享 `gumquickvariant` 引擎）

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
| 全局 `Variant` 实例 | 精确对应 `v.type` | 直接 `g_variant_ref()` 零拷贝透传给 C 宿主与 D-Bus；C 宿主亦可通过 `gum_quick_variant_new_object(ctx, gvariant)` / `gum_quick_variant_peek_from_object(ctx, jsval)`（借用）直接向 JS 往返传递精确类型的 `Variant` 对象 |

---

## 四、外部集成线程与生命周期纪律

1. **严格单线程亲和 + 自动跨线程路由**：所有 JS 执行都严格发生在 VM 绑定的 `owner_thread` 上（零引擎内部隐藏线程）。当其他线程调用 `exec`/`eval`/`compile`/`call`/`call_async`/`register_*`/`promise_resolve`/`promise_reject`/`resource_finish_close`/`callback_unref`/`quit`/`close` 时，`GumQuickVm` 会自动安全路由或两阶段唤醒（即使在宿主线程正运行 `gum_quick_vm_run()` 时从另一线程调用 `gum_quick_vm_close()` 也能安全卸载退出，不产生死锁）；详见 [`examples/04_embed_multithread.c`](../examples/04_embed_multithread.c)。
2. **`GumQuickPromise` 与 `GTask` 线程边界**：
   - `gum_quick_promise_resolve` / `resolve_va` / `resolve_bytes` / `resolve_take_bytes` / `reject` / `reject_take_error` / `reject_literal` 与 `gum_quick_promise_ref` / `unref` 均线程安全（且永不消费 `@self`）；`gum_quick_promise_resolve_js` / `reject_js` / `watch_source` / `discard` 及 getter 仅限 JS 线程调用。
   - `gum_quick_call_run_in_thread()` 的 `work_fn` 运行在 GLib 线程池中，严禁调用任何 `JS_*` 接口或无锁修改 JS 线程同步方法也在读写的共享字段（可将采集/计算结果放回 `task_data`，再由 `finish_fn` 在 JS 线程写回句柄状态）。
   - VM 进入 `flush`/卸载排空后，仍在收尾的 `DRAIN_ON_FLUSH` Promise、关闭中的资源 waiter 与 `run_in_thread` 会完成 C 资源清理与脱钩，但**不再调用 `finish_fn` 或任何用户 JS `.then`/`.catch` 回调**。
3. **`call_async` 回调投递线程**：跨线程发起 `gum_quick_vm_call_async` 时，结果回调会派发回**发起调用时的线程默认 `GMainContext`**，调用线程需运行或迭代该上下文以接收结果。
4. **进程级全局状态**：`Process.env` / `Process.setenv` / `Process.unsetenv` / `Process.setName` 均按 VM 实例隔离，多线程多 VM 宿主可安全调用；仅 `Process.chdir` 仍会修改整个进程工作目录，多线程宿主应避免随意切换 CWD。
5. **类型安全的原生能力扩展**：所有面向硬件、驱动或业务 C 接口的扩展均可通过 `GumQuickFuncDef`、`GumQuickResource`、`GumQuickPromise`、`GumQuickBindingDef` 或独立原生 `.so` 模块（`GumQuickModuleDef`）接入，避免向脚本暴露裸内存读写与任意符号调用（见 [`examples/01_native_addon.c`](../examples/01_native_addon.c)、[`examples/03_embed_host_class.c`](../examples/03_embed_host_class.c) 与 [`examples/08_modular_daemon/main.c`](../examples/08_modular_daemon/main.c)）。
