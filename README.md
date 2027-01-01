# GumQJS (`gqjs`)

轻量级 **QuickJS-NG + GLib / GIO** 嵌入式 JavaScript 运行时与 Linux 系统脚本引擎。

`gqjs`（动态库 `libgumqjs`，命令行工具 `gqjs`）基于 **100% 未修改上游 `quickjs-ng v0.19.0`**，融合 GLib/GIO 异步事件循环与类型安全的 C 宿主绑定原语：既可作为独立 CLI 直接编写系统自动化、D-Bus 服务与网络/运维脚本，也可作为嵌入式 C 库无缝接入守护进程、HMI、GTK/Qt 应用或多线程工作池。

---

## 为什么做 GumQJS？（设计动机与定位）

在 Linux 系统脚本与 C/C++ 宿主嵌入场景里，现有方案往往各有一块明显短板：Node.js / Deno 体积与内存偏重、libuv 主循环难以寄生进已有 C 守护进程；GNOME 原生 GJS 绑定重型 SpiderMonkey 与全套桌面 GIR 生态；Lua 轻量却缺少现代异步 `Promise`/ESM 语法与开箱即用的 Linux 系统库；裸 QuickJS 又缺少异步取消树、对象安全卸载与 GLib 生态桥接。

`gqjs` 将三块各自最成熟的技术栈以最小开销组合起来：
- **GLib / GIO 生态**：直接复用 Linux 发行版与嵌入式设备普遍预装的 `GMainContext`/`GMainLoop`、`GDBus`、`GSubprocess`、`GFileMonitor`、`GSocket`/`TLS`、`GKeyFile`、`GMarkup` XML 与 `GVariant`——零第三方包、可零额外线程寄生在宿主现有主循环上。
- **未修改上游 QuickJS-NG**：单库 ~1.1 MB（`minsize` strip）、毫秒级冷启动、MB 级内存占用、支持 AOT `.qjs` 字节码与静态链接 `libgumqjs.a`，零补丁维护成本。
- **GumJS 绑定与安全宿主骨架**：完整的四阶段生命周期（`init -> flush -> dispose -> finalize`）、向内外对等开放的 **`GumQuickResource` 生命周期管理器**（父子严格析构、三态排空关闭、保活与 FIFO 串行队列）与统一 **`GumQuickPromise` 异步引擎**（回调 / `GSource` 托管 / GLib `GTask` 线程池 + `AbortSignal` 取消广播链）、统一参数解析与 `GVariant <-> JS` 编组——彻底剥离裸指针与动态插桩包袱，让脚本在清晰安全的边界内与 C 宿主及原生 `.so` 模块协作。

| 维度 | Node.js / Deno | GNOME GJS | Lua / LuaJIT | **GumQJS (`gqjs`)** |
| :--- | :---: | :---: | :---: | :---: |
| 体积 / 内存 / 冷启动 | 重（几十~上百 MB） | 重（SpiderMonkey + GIR） | 极轻 | **极轻（~1.1 MB / 毫秒冷启动 / AOT 字节码）** |
| Linux 原生能力（D-Bus / inotify / systemd / 管道） | 依赖第三方包 / C++ addon | 强（强绑桌面 GIR） | 几乎为零，需手写 C | **开箱即用，零第三方包** |
| 嵌入 C/C++ 宿主 & 复用主循环 | 极难（独立 V8 + libuv） | 较重 | 易（缺现代异步栈） | **原生共享 `GMainLoop` / 多线程私有上下文** |
| C/C++ 宿主扩展与类型安全 | 需编译原生 addon | 仅限带 `.gir` 的库 | C Stack API 手动管理 | **统一 `GumQuickFuncDef` + `GVariant` 编组 + 四阶段原生 C 类** |
| 现代脚本工程体验 | 强（JS/TS） | 强（JS） | 弱（缺 Promise/ESM/JSON） | **ES2023+ / `async`/`await` / ESM / `#!` / 独立 `js/cli.js`** |

---

## 核心特性

- **零补丁上游引擎**：内置未修改的 `quickjs-ng v0.19.0`（ES2023+、ES Modules、Top-Level `await`、`BigInt`、`Proxy`、`WeakRef`、`FinalizationRegistry`），所有适配收口在 `gumqjs/core/` 与 `gumqjs/runtime/`（见 [`gumqjs/quickjs/UPSTREAM.md`](gumqjs/quickjs/UPSTREAM.md)）。
- **纯净安全的运行时边界与原生 `.so` 插件拓展**：不依赖 `libffi`，不向 JS 暴露裸内存指针读写；支持 Node N-API 风格的 **4 阶段 Context-Aware 原生 `.so` 模块（`GumQuickModuleDef`）** 与 **Python PEP 3149 风格 SOABI 多架构包**（`foo.gqjs-abi1-<multiarch>.so` 同目录多架构共存，向下兼容普通 `.so`），可直接 `import mod, { fn, Cls } from './mod'` / `'./mod.so'` 或由 C 宿主显式装配（`gum_quick_vm_load_native_module`），嵌入式 VM 默认关闭 JS 侧 `.so` 导入并支持目录白名单策略，多 VM 隔离且自动走四阶段卸载。
- **完整的 Linux 脚本化体验（零第三方依赖）**：
  - **直接可执行 Shebang（`#!/usr/bin/env gqjs`）**：内核直跑 `./tool.js --flag`，依托 `quickjs-ng` 原生 ES2023 Hashbang 支持完整保留 1-based 行号与堆栈偏移，`<script.js>` 之后的参数原样透传给脚本
  - **独立零依赖命令行解析模块 `js/cli.js`（按需 `import { Cli } from 'gumqjs/cli.js'` 或相对路径）**：不占用嵌入式核心运行时与 `globalThis`，提供短/长选项、`-vp` 组合、`-p8080`/`--k=v`、`--no-flag` 取反、`--` 透传、类型校验（`boolean`/`count`/`string`/`integer`/`number`）、`default`/`required`/`multiple`/`choices`、命名位置参数、子命令 + 别名、自动 `-h`/`--help` 与 `-V`/`--version`
  - **本地磁盘相对 ES Module、顶层 `await`、`with { type: 'json' }` 与 `import.meta`**：直接 `import './helper.js'` / `'file:///...'`（支持省略 `.js`/`.mjs`、目录 `index.js`、`gumqjs/<subpath>` 安装模块与 `Script.load` 虚拟模块共存），支持静态与动态 JSON 模块导入属性（`with { type: 'json' }`，拒绝未知属性与裸导 `.json`；因上游 `quickjs-ng v0.19.0` `JS_WriteObject` 不序列化静态导入属性，`gqjs compile` 仅支持动态 `import(..., { with: { type: 'json' } })`），自动识别顶层 `await` 并提供 `import.meta.{url,dirname,filename}`
  - **显式资源管理与原生 Base64/Hex**：基于 `quickjs-ng v0.19.0` 原生支持 `using` / `await using`、`DisposableStack` / `AsyncDisposableStack` / `SuppressedError`（同步关闭资源挂载 `[Symbol.dispose]`，异步流/套接字挂载 `[Symbol.asyncDispose]`，`DBusProxy` 与订阅句柄均支持 `using`），以及 TC39 原生 `Uint8Array.{fromBase64,toBase64,fromHex,toHex}`（已移除冗余 `globalThis.Base64`）
  - **全异步单次取消/超时与本地运行时体验**：内置零 DOM 依赖的 `AbortController`/`AbortSignal`（含 `AbortSignal.timeout`/`any`、`{ signal }` 自动解绑与 `{ handleEvent }`）、`Crypto.randomBytes()`/`getRandomValues()`/`timingSafeEqual()`、对象结构化 `console`（含 `%s/%d/%i/%f/%o/%O/%j` 格式化、`trace`/`group`/`clear`/`time`/`assert`/`table`），全量 GIO 异步 API（`Socket`/`Stream`/`Subprocess`/`DBus`/`File`/`KeyFile`/`sleep`）均支持单次操作级 `{ signal, timeout }`
  - **Web 标准 `TextEncoder` / `TextDecoder`（UTF-8）**（支持 `encodeInto`、`fatal`、`ignoreBOM` 与 `{ stream: true }` 分片解码）与内置异步 **`sleep(ms, opts?)`**
- **按功能域清晰拆分的 Linux / GIO 标准库**（已彻底移除旧的杂烩 `GLib` 全局对象）：
  - **`File` + `Fs`**（参照 Rust `std::fs::File` / `std::fs` 职责分离）：`File` 负责流式文件句柄、一次性/异步原子内容读写（`readContents`/`replaceContents`）以及 GIO 异步分块流打开（`openRead`/`openWrite` 返回标准 `InputStream`/`OutputStream`）；`Fs` 负责目录遍历（`Fs.Dir` / `Fs.openDir`）、元数据 `stat` / `statfs`、GIO 链接、权限、复制与 `Fs.watch`（inotify 热监控，支持 flags 与 `rateLimit`）
  - **`Path`**：纯 GLib 跨平台路径拼接与规范化（`join` / `normalize` / `resolve` / `basename` / `dirname` / `extname` / `isAbsolute` / `canonicalize`）与 XDG/系统标准目录
  - **`Process`**：当前进程 PID/TID、工作目录（`getCwd`/`chdir`）、线程安全 per-VM 隔离环境变量（类 Node.js `Process.env` Proxy 与 `getenv`/`setenv`/`unsetenv`/`listenv`）、per-VM 进程名（`getName`/`setName`）、**脚本参数与宿主安全退出**（`getArgs` / `getScriptPath` / `exit` / `setExitCode` / `getExitCode`）与标准流（`getStdin` / `getStdout` / `getStderr`）
  - **`Os.Unix`**（参照 Rust `std::os::unix` 系统化收口 OS 专属能力）：Unix 凭证（`getUid`/`getEuid`/`getGid`/`getEgid`）、终端探测（`isTty(fd)`）、Unix 信号监听与发送（`Os.Unix.onSignal` 在 `gqjs` CLI 中遵循 Node.js 语义让渡 `SIGINT`/`SIGTERM`；`Os.Unix.kill(pid[, signal])`）、零拷贝 `MAP_PRIVATE` `Os.Unix.mmap(path[, { readonly }])`（`readonly: true` 使用 `PROT_READ` + 不可变 `ArrayBuffer`）、Unix 域套接字（`Os.Unix.Socket.{listen,connect,bind}`，支持路径/抽象名/匿名）与 fd 异步流 `Os.Unix.InputStream` / `Os.Unix.OutputStream`（systemd 通知收口于按需导入的纯 JS 模块 `gumqjs/systemd.js`）
  - **`System`**：宿主机/用户信息、CPU 核数、`/etc/os-release`、`which`、高精度单调/实时时钟与容量格式化
  - **`Subprocess`**：纯 GIO 跨平台子进程异步捕获输出（`exec(argv, { cwd, env, clearEnv, stdin, encoding, maxBuffer })`）、双向管道与生命周期控制（`spawn(argv, { cwd, env, stdin, stdout, stderr, killOnDrop })` + `proc.pid`/`stdin`/`stdout`/`stderr`/`close`/`forceExit`/`wait`）以及 `shellQuote` / `parseArgv`
  - **`KeyFile`**、**`Xml`**、**`Variant`**、**`Crypto`** / **`Checksum`**：完整 `GKeyFile` INI/Desktop 多语言配置读写与原子保存、基于 GLib `GMarkup` 的零依赖轻量 XML 解析/流式回调/序列化/查询辅助、全局不可变 `Variant`（直接封装 `GVariant *`，支持 D-Bus 与 C 宿主零拷贝精确类型互传、容器拆分与二进制/文本序列化）、UUIDv4、常量时间比对（`Crypto.timingSafeEqual`）、一次性/流式 HMAC（`Crypto.hmac` / `new Crypto.Hmac`）与流式/一次性哈希（MD5 / SHA-1 / SHA-256 / SHA-384 / SHA-512）；Base64/Hex 编解码直接使用原生 `Uint8Array.{fromBase64,toBase64,fromHex,toHex}`
  - **`IOStream` / `InputStream` / `OutputStream` / `Socket` / `DatagramSocket`**：异步 IPv4/IPv6 TCP 流、UDP 数据报、GIO `GResolver` 异步 DNS 解析（`Socket.resolve`/`reverseResolve`），含多播/广播、KeepAlive、单次取消/超时与零 OpenSSL 编译依赖的 GIO TLS 客户端/服务端（支持 ALPN 协商，Unix 域套接字收口于 `Os.Unix.Socket`）
  - **`DBus` / `DBusConnection` + 独立 `js/dbus.js`**：原生 GDBus 客户端调用（复用全局 `Variant` 精确类型封包、禁用 `exit-on-close` 宿主安全防护、支持 `noAutoStart` 与结构化 `err.dbusName`）、带元数据与 `arg0` 过滤的信号订阅、服务名独占持有（`ownName` 支持 `{ signal, timeout, onLost }`）与上下线监听（`watchName`）、支持 `async` 方法、`DBus.currentInvocation` 与自定义错误名的对象导出，以及按需导入的 `gumqjs/dbus.js`（`DBusProxy`/`DBusError`/`emitPropertiesChanged`）
  - **`SqliteDatabase` / `SqliteStatement`**：嵌入式 SQLite3 与独立加锁内存 VFS（`busyTimeout`、`stmt.close()`、在线备份 `dump()` 兼容 WAL 与 `:memory:`、`openInline`、`BigInt` 64 位整数，可通过 `-Dsqlite=auto|enabled|disabled` 显式控制）
- **统一 GumJS 原语 + 极简 `GMainContext` 绑定的嵌入式 C API（`GumQuickVm`）**：
  - **单一构造器，零隐藏后台线程**（完全对齐 GLib 惯例）：
    - `gum_quick_vm_new(NULL, &err)`：自动寄生当前线程上下文（`g_main_context_ref_thread_default()`），在 GTK / Qt 主线程自动命中 `g_main_context_default()`，在 Qt `QThread` 中自动命中 `QEventDispatcherGlib` 推入的线程上下文；
    - `gum_quick_vm_new(ctx, &err)`：绑定调用方创建传入的 `GMainContext *`（如 `g_main_context_new()` 或 `g_main_loop_get_context(loop)`），支持同线程多 VM 共享或每工作线程隔离循环。
  - **纯不透明句柄 + 统一 5 条所有权契约 + 内外共享一套底座原语**：`GumQuickVm`、`GumQuickScope`、`GumQuickSource`、`GumQuickCallback`、`GumQuickResource`、`GumQuickPromise` 全部为纯不透明 C 句柄（所有句柄方法对 `@self` 一律 `transfer none`，与 `g_autoptr` 100% 安全搭配，配合 `g_auto(GumQuickJsVal)` 消除原生 `JSValue` 早退泄漏）；声明式 **`GumQuickClassDef` / `GumQuickModuleDef`** 与 **`GumQuickFuncDef`** 一套统一表同时支持同步、`GUM_QUICK_FUNC_FLAG_ASYNC`、轻量 C 句柄（`opaque_destroy` + `new/wrap/unwrap_object`）、原生 QuickJS、`GumQuickCallback`、托管事件源 **`GumQuickSource`**（`gum_quick_source_attach` / 一步 `gum_quick_vm_watch_source`）与三合一 **`GumQuickPromise`**（回调、`gum_quick_call_watch_source()`/`gum_quick_promise_watch_source()`、一等 GIO 桥 `new_gio_promise()`/`submit_gio()` 与 `gum_quick_call_run_in_thread()` GLib `GTask` 线程池）；公开 **`GumQuickResource`** 托管父子析构顺序、三态排空关闭、保活与泛化 `FLAG_SERIALIZED` 串行队列；`gum_quick_call_parse_args` 与帧借用 `gum_quick_call_opt_*` 复用完整 GumJS 格式语法（含 `'y'` 零拷贝 `GumQuickBytesView` 与 `'G'` `GVariant`）；内建 `O(1)` 统一内存配额服务（`gum_quick_vm_get_memory_usage` + `gum_quick_array_buffer_new_external(ctx, ...)`）；支持完整四阶段 **`GumQuickBindingDef` / `GumQuickModuleDef`** 编写一等原生 C 类！
  - **跨线程路由安全**：任意非所属线程调用 `exec`/`eval`/`compile`/`call`/`call_async`/`post`/`promise_resolve`/`quit`，自动安全路由到该 VM 绑定的 `owner_thread` 执行。

---

## 快速开始

### 1. 依赖与构建

必需依赖：`glib-2.0 >= 2.66`、`gobject-2.0`、`gmodule-no-export-2.0`、`gio-2.0`、`gio-unix-2.0`（含 `glib-compile-resources`）、`meson >= 1.0.0`（可选：`sqlite3`、`dbus-run-session`、`python3` 仅用于 CLI 端到端测试）。

```bash
meson setup build -Dbuild_tests=true
meson compile -C build
meson test -C build --print-errorlogs
```

安装共享库、头文件、`gumqjs.pc` 与 `gqjs` CLI：

```bash
meson install -C build
```

### 2. 使用 `gqjs` 命令行

```bash
# 查看版本、SOABI 架构后缀或帮助
gqjs --version
gqjs --soabi
gqjs --ext-suffix
gqjs --help

# 内联求值（通过 -- 向脚本透传参数）
gqjs eval "console.log(System.getHostName(), Process.getArgs())" -- --verbose

# 运行 JS 示例脚本（run 可省略；脚本后的参数自动透传给 Process.getArgs()）
gqjs examples/05_linux_agent.js

# 直接运行带 #!/usr/bin/env gqjs 的可执行脚本（如 examples/07_cli_tool.js）
./examples/07_cli_tool.js info --json
echo "hello gqjs" | ./examples/07_cli_tool.js pipe --upper

# 预编译为 QuickJS 字节码并直接运行
gqjs compile app.js -o app.qjs
gqjs run app.qjs --port 8080
```

### 3. JavaScript 脚本一瞥

```js
// 异步执行子进程（带超时取消）+ 轻量 XML 解析 + SQLite + 哈希
const { stdout } = await Subprocess.exec(['uname', '-srm'], { timeout: 2000 });
const cfg = Xml.parse('<app version="1"><mode>edge</mode></app>');
console.log(`OS: ${stdout.trim()} | host=${System.getHostName()} | mode=${Xml.textOf(Xml.find(cfg, 'mode'))}`);

const db = SqliteDatabase.open(':memory:');
db.exec("CREATE TABLE kv(k TEXT, v INT); INSERT INTO kv VALUES('fps', 60)");
console.log('row:', db.prepare('SELECT k, v FROM kv').step(), 'sha256:', Crypto.hash('sha256', 'gqjs'));
db.close();
```

### 4. 在 C/C++ 宿主中嵌入 `libgumqjs`

```c
#include <gumquick.h>
#include <stdio.h>

static JSValue hal_scale(GumQuickCall *call, gpointer ud) {
    gint x = 0;
    if (!gum_quick_call_parse_args(call, "i", &x))
        return JS_EXCEPTION;
    return JS_NewInt32(call->ctx, x * GPOINTER_TO_INT(ud));
}

static const GumQuickFuncDef k_hal[] = {
    GUM_QUICK_FUNC("scale", hal_scale, 1),
    GUM_QUICK_FUNC_END,
};

int main(void) {
    g_autoptr(GError) err = NULL;

    /* 1. 创建 VM（NULL 绑定当前线程上下文；也可传入 g_main_context_new() 隔离循环） */
    g_autoptr(GumQuickVm) vm = gum_quick_vm_new(NULL, &err);
    g_assert_no_error(err);

    /* 2. 注册统一宿主模块表（同时支持同步、异步 Promise 与原生 JSValue） */
    gum_quick_vm_register_module(vm, "Hal", k_hal, GINT_TO_POINTER(3), NULL);

    /* 3. 执行脚本并从 C 直接调用 JS 函数（gboolean + out_result 严格区分 undefined 与错误） */
    g_assert_true(gum_quick_vm_exec(vm,
        "globalThis.compute = (a, b) => Hal.scale(a + b);", "policy.js", &err));

    g_autoptr(GVariant) res = NULL;
    g_assert_true(gum_quick_vm_call_va(vm, "compute", &res, &err, "(ii)", 10, 4));
    printf("compute(10, 4) = %d\n", g_variant_get_int32(res)); /* 42 */

    /* 4. 干净卸载并排空全部异步资源（幂等 transfer none，可与 g_autoptr 搭配） */
    gum_quick_vm_close(vm);
    return 0;
}
```

编译运行（安装后，宿主仅需链接 `glib-2.0`/`gobject-2.0`/`gio-2.0`）：

```bash
gcc host.c $(pkg-config --cflags --libs gumqjs) -o host
./host
```

---

## 示例矩阵 (`examples/`，全部由 `meson test --suite examples` 实测)

| 示例文件 | 展示的核心优势 |
| :--- | :--- |
| [`examples/01_native_addon.c`](examples/01_native_addon.c) + [`01_native_addon.js`](examples/01_native_addon.js) | **声明式原生 `.so` 模块（`GumQuickModuleDef` + `GumQuickClassDef`）**：零 `libffi`、零样板 `AddonState`/`init` 编写独立 `.so` 扩展（同步函数、`g_auto(GumQuickJsVal)` RAII、`gum_quick_call_watch_source()` 可取消异步 `readSensorAsync`、基于声明式 `GumQuickClassDef` + `AUTO_ASYNC_CLOSE` + `FLAG_SERIALIZED` + `gum_quick_call_run_in_thread()` 的 ES6 可继承原生类 `DeviceChannel`），JS 直接 `import addon, { add, DeviceChannel } from 'native_addon'` |
| [`examples/03_embed_host_class.c`](examples/03_embed_host_class.c) | C 宿主显式绑定 `GMainLoop` + 统一 `GumQuickFuncDef`（同步/回调/异步 Promise）+ **四阶段 `GumQuickBindingDef` 原生 C 类**（`new TelemetryChannel`）+ 字节码预编译热加载 |
| [`examples/04_embed_multithread.c`](examples/04_embed_multithread.c) | **多线程并发独立 VM**：每工作线程私有 VM、`bind_current_thread` 线程移交、主线程跨线程 `call` / `call_async` / `promise_resolve` / `quit` |
| [`examples/05_linux_agent.js`](examples/05_linux_agent.js) | 一站式 Linux 边缘代理：串联 `KeyFile`、`Fs.watch` 热重载、`File.replaceContents` 原子快照、`SqliteDatabase`、`Os.Unix.Socket` Unix 域异步 RPC、`Subprocess.exec`、`Os.Unix.onSignal`、`Crypto`/`Uint8Array` Base64/`Fs.Dir` |
| [`examples/06_dbus_service.js`](examples/06_dbus_service.js) | 纯 JS 原生 Linux D-Bus 服务导出（同步/异步方法、读写属性、信号广播）与客户端调用 |
| [`examples/07_cli_tool.js`](examples/07_cli_tool.js) | `#!/usr/bin/env gqjs` 直跑 CLI 工具：按需 `import { Cli } from '../js/cli.js'` 子命令与选项校验、`TextEncoder`/`TextDecoder`、`Process.getStdin`/`getStdout`/`exit`、`Os.Unix.isTty`、`Subprocess.exec` 管道输入与 `sleep` |
| [`examples/08_modular_daemon/`](examples/08_modular_daemon/README.md) ([`main.js`](examples/08_modular_daemon/main.js) + [`main.c`](examples/08_modular_daemon/main.c) + 共用 `services/`) | **单进程多服务融合守护进程（JS / C 双宿主，100% 共享同一套 `services/*.js` `init(ctx)` / `exit(ctx)` 插件）**：1 线程 + 1 D-Bus 总线名 + 实时热插拔（加文件自动上线、改文件热重载、删文件自动下线）+ 单服务故障隔离/自动熔断 + `Daemon1` 启停控制面；`main.js` 为纯 JS 单 VM 监督，`main.c` 为 C 宿主每服务独立 `GumQuickVm` 零锁原生扩展（`HostCtl` 异步 `Promise`） |

---

## 项目结构与核心组件职责

```text
.
├── gumqjs/
│   ├── quickjs/          # 引擎底座：未修改上游 quickjs-ng v0.19.0（MIT，严禁打补丁）
│   ├── core/             # 核心三层 DAG 运行时：Layer 1 GumQuickCore 底座；Layer 2 Mem/Value/Variant/ESM/Loop(GumQuickSource)/Resource/Async(GumQuickPromise)；Layer 3 纯不透明 GumQuickVm/Scope 与宿主桥/原生 .so 加载
│   └── runtime/          # 内建 JS 运行时胶水：AbortController/AbortSignal、定时器与迭代器薄封装、console、error-handler
├── js/                   # 独立可选纯 JS ES 模块（cli.js、dbus.js、systemd.js，不注入 globalThis，由脚本按需 import）
├── bindings/
│   ├── glib/             # 通用 GLib 能力：gumquickglib(协调层) + process / system / path / encoding / keyfile / xml / subprocess / checksum(+Crypto)
│   ├── io/               # I/O 与网络（零依赖 bindings/glib/）：File, Fs (+ Fs.Dir & Fs.watch), Stream, Socket (+ TLS & DatagramSocket)
│   ├── os/               # OS 专属系统组件（参照 Rust std::os）：Os.Unix（凭证、isTty、onSignal、kill、mmap、Socket、Unix fd 异步流）
│   ├── dbus/             # D-Bus 通信：gumquickdbus(连接/槽位/编组) + gumquickdbus-client(call/signal/own/watch) + gumquickdbus-export(exportObject/vtable)
│   └── storage/          # 可选存储：SqliteDatabase, SqliteStatement, GumMemoryVfs（HAVE_SQLITE）
├── tools/gqjs.c          # 独立 CLI（仅依赖公开 <gumquick.h>，支持 run/eval/compile/shebang 与参数透传）
├── examples/             # 7 组覆盖原生 .so 模块、C 类嵌入、多线程 VM、Linux 代理、D-Bus、JS/C 双宿主模块化守护进程与可执行 CLI 脚本的范例
├── tests/                # engine（JS + CLI 端到端）与 library（C 宿主生命周期/多线程/4阶段绑定/原生 .so/互操作）测试套
├── libgumqjs.map         # Linux 链接期符号版本脚本（严格仅导出公开 gum_quick_*/JS_* ABI，屏蔽上游内部符号）
├── doc/                  # 完整技术文档与 API 手册
├── LICENSE               # wxWindows Library Licence, Version 3.1（含 LGPL-2.0 全文与例外条款）
└── NOTICE                # 上游来源、版权声明与第三方许可清单
```

### 各组件职责与依赖边界

| 组件 | 核心作用 | 依赖与边界约束 |
| :--- | :--- | :--- |
| **`gumqjs/quickjs/`** | 提供纯标准 ES2023+ / ESM / Bytecode 执行引擎 | **100% 零补丁上游快照**（见 `UPSTREAM.md` 校验和），确保后续升级零冲突 |
| **`gumqjs/core/`** | 严格三层自底向上无环 DAG：<br>1) **Layer 1（`gumquickcore.{h,c}`）**：纯粹 QuickJS 引擎底座（`rt`/`ctx`/`js_context`/`mutex`、`GumQuickScope`、`usage_count` 卸载排空锁、统一 `keepalive_count` 空闲保活计数、`%Error%`/`Symbol.dispose` 缓存、未捕获异常/拒绝与 `module_data`），零反向依赖上层模块<br>2) **Layer 2（独立固定运行时服务）**：`gumquickmem`（`JS_NewRuntime3` `O(1)` 统一内存配额与只读/Pinned 外部 `ArrayBuffer`）、`gumquickvalue`（栈内联清理、延后零拷贝 `'y'` 视图、帧借用 `gum_quick_call_opt_*`、`g_auto(GumQuickJsVal)` 与 `gum_quick_throw*`）、`gumquickvariant`（`GVariant` 编组与全局 `Variant`）、`gumquickesm`（磁盘 ESM/TLA/`#!`/`gumqjs/*`/字节码）、`gumquickloop`（微任务泵、JS 定时器与托管 `GumQuickSource`）、`gumquickresource`（公开三轴正交 `GumQuickResource` + `serial_cancel_hook`）、`gumquickasync`（`AbortSignal`、纯 C `sleep` 与三合一 `GumQuickPromise`，原生内置 `{ signal, timeout }`、一等 GIO 桥、`GTask` 线程池及基于 `GumQuickSource` 的 `watch_source`）<br>3) **Layer 3（`gumquick-{vm,addon}.h` + `gumquickvm.c`/`gumquickeval.c`/`gumquickhost.c`）**：纯不透明 `GumQuickVm`（`GumQuickVmAnchor` 零窗口锁耦合释放、`ref`/`unref`/`close`/`post`）、`GumQuickScope`、声明式 `GumQuickClassDef`（`opaque_destroy`/`new/wrap/unwrap_object`/`resource_unwrap`）与原生 `.so` 模块桥 | 所有内部 Binding 与外部宿主 / `.so` **完全复用同一套公开原语**；Linux 通过 `libgumqjs.map` 仅导出 `gumquick.h` 与 `quickjs.h` 公开符号 |
| **`gumqjs/runtime/`** | 编译期经 GLib `GResource`（`gnome.compile_resources`，zlib 压缩）静态嵌入 `libgumqjs`（~8 KB） | **只放核心运行时必需的薄封装**（`AbortController`/`AbortSignal`、定时器规范化、迭代器、`console`、堆栈美化），**不放异步 Promise 壳、热路径编解码、底层 I/O 或可选应用工具** |
| **`js/`** | 独立可选纯 JS ES 模块（安装至 `<datadir>/gumqjs/`，支持裸导入 `gumqjs/cli.js`、`gumqjs/dbus.js`、`gumqjs/systemd.js`） | 不耦合核心运行时与 `globalThis`，由脚本按需 `import` |
| **`bindings/glib/`** | `gumquickglib.{h,c}` 仅做子系统生命周期转发；`process`/`system`/`path`/`encoding`/`keyfile`/`xml`/`subprocess`/`checksum` 按功能域各自独立成文件 | 依赖 GLib/GIO；热路径（如 64 位 SWAR `TextEncoder`/`TextDecoder`、`GMarkup` XML 解析/序列化）全纯 C 实现 |
| **`bindings/io/`** | 参照 Rust `std::fs::File` / `std::fs` 分离文件句柄（`File`，含异步 `openRead`/`openWrite` 流）与文件系统（`Fs` / `Fs.Dir` / `Fs.watch`），并提供 `Stream` 与 `Socket`（含 TLS 与 `DatagramSocket`） | **严禁反向依赖 `bindings/glib/`**，保持 I/O 层独立内聚 |
| **`bindings/os/`** | 参照 Rust `std::os::unix` 系统化收口 OS 专属能力：`Os.Unix`（凭证、`isTty`、`onSignal`、`kill`、`mmap`、`Socket`、`InputStream`/`OutputStream`） | 独立四阶段子系统，全仓唯一依赖 `gio-unix` / POSIX 系统调用的绑定层（`core` 与其他 `bindings/*` 严守纯 GLib/GIO 边界） |
| **`bindings/dbus/`** | 按职责拆分为核心连接/槽位（`gumquickdbus.c`）、客户端（`gumquickdbus-client.c`）与服务端导出（`gumquickdbus-export.c`） | 复用 `gumquickvariant` 编组引擎，不维护第二套 `GVariant` 转换逻辑 |
| **`bindings/storage/`** | 嵌入式 SQLite3 与独立互斥锁保护的内存 VFS（`openInline` / `dump`） | `-DHAVE_SQLITE` 可选编译，无 `sqlite3` 时自动跳过 |
| **`tools/gqjs.c`** | 独立命令行工具，同时作为公开 C API 的第一方验证（dogfooding） | **只允许 `#include <gumquick.h>` 调用公开 API**，不得绕道引用内部私头文件 |

---

## 编码风格与抽象风格约定

为避免后续扩展出现“两套风格”或“上帝文件”，全仓统一遵循以下设计纪律：

1. **C 热路径 + JS 薄包装，职责不越界**：
   - 凡涉及字节流热路径、系统调用、硬件/内核原语或 C 对象托管的功能（如 `TextEncoder`/`TextDecoder`、`File`/`Fs`/`Socket`/`Subprocess`/`DBus`），一律在 `bindings/` 用纯 C 实现；
   - 所有异步 C 接口（无论是内置 `bindings/` 还是外部 C 宿主 / `.so`）统一基于公开 **`GumQuickPromise`**（回调、基于 `GumQuickSource` 的 `gum_quick_call_watch_source()`/`gum_quick_promise_watch_source()`、一等 GIO 桥 `new_gio_promise()`/`submit_gio()` 与 GLib `GTask` `gum_quick_call_run_in_thread()`）直接返回原生 `Promise`，并原生内置 16B 纯 C `AbortSignal` 1:1 `GCancellable` 与 `{ timeout }` 取消截止机制；`gumqjs/runtime/` 仅保留 4 份独立 IIFE 引导的薄运行时脚本（`error-handler.js`、`abort.js`、`console.js`、`core.js`），应用层纯 JS 工具（如 `js/cli.js`）以独立 ES 模块按需导入。
2. **内外共享一套 GumJS 原语，避免抽象割裂**：
   - 外部 C 宿主 / `.so`（`GumQuickFuncDef` / `GumQuickCall` / `GumQuickResource` / `GumQuickPromise` / `GumQuickBindingDef` / `GumQuickModuleDef`）与内置 `bindings/` 共享完全相同的生命周期管理、异步/线程池引擎、参数解析语法（`gumquickvalue.c`）、`GVariant <-> JS` 编组引擎（`gumquickvariant.c`）与四阶段生命周期（`init` -> `flush` -> `dispose` -> `finalize`）。
3. **JS 表面按功能域命名，绝不泄漏底层 C 库名**：
   - 顶层暴露 `Process`、`System`、`Path`、`Fs`、`File`、`Subprocess`、`DBus` 等语义化命名空间（彻底移除旧杂烩 `GLib`）；
   - 查询接口统一方法风格（`Process.getPid()`、`System.getHostName()`、`Path.getTmpDir()`）；文件句柄（`File`）与文件系统操作（`Fs`）明确分离；所有 API 在文档中标注 `[async]` / `[sync]` / `[callback]` 执行模型。
4. **显式所有权与宿主安全红线**：
   - **零隐藏线程的事件循环归属**：单一 `gum_quick_vm_new(GMainContext *ctx, &err)` 构造器（`NULL` 走 `g_main_context_ref_thread_default()`，非 `NULL` 绑定调用方传入上下文），线程模型完全由宿主掌控；
   - **每 `JSRuntime` 独立 `JSClassID`**：严禁全局静态 `JSClassID`，保障同进程多 VM 与多线程完全隔离；
   - **宿主安全退出**：`libgumqjs` 内部**永不调用 libc `exit()`**，`Process.exit(code)` 仅通过不可捕获异常与退出通知干净停止当前 VM。
5. **C 源码组织与注释风格**：
   - 按子系统/功能域适度拆分（既避免数百行无关逻辑混在单文件，也避免几十行碎片文件平铺），同类静态表与辅助函数就近归组；
   - 自解释命名优先于注释，普通注释控制在 1–2 行，重点留给并发不变量、生命周期所有权与协议坑点；魔数与位掩码一律使用语义宏或具名常量。

---

## 文档导航

- [**JavaScript API 参考手册**](doc/js-api-reference.md) — 完整功能域 JS API 参考与实战样例
- [**GumQJS 使用与外部集成指南**](doc/gumqjs-usage.md) — 构建安装、`gqjs` CLI、显式循环/多线程 VM、统一 `GumQuickCall` 与四阶段 `GumQuickBindingDef`
- [**Binding 编程规划与实现详解**](doc/bindings-guide.md) — Binding 工程规范、共享原语与全量模块源码剖析
- [**技术文档总览**](doc/README.md) — 架构图与目录索引

---

## 许可协议与上游致谢

- 本项目整体采用 **wxWindows Library Licence, Version 3.1**（SPDX: `LGPL-2.0-or-later WITH WxWindows-exception-3.1`），详见根目录 [`LICENSE`](LICENSE)。该协议允许在遵守源码修改开源义务的前提下，以自有条款静态或动态链接并分发编译后的二进制作品。
- 本项目衍生自 [**Frida (`frida-gum`)**](https://github.com/frida/frida-gum) 的 QuickJS 后端（已剥离动态插桩子系统并扩展为独立 Linux/GLib 系统脚本运行时），完整保留全部原始版权声明，详见 [`NOTICE`](NOTICE)。
- 内置的 [`gumqjs/quickjs/`](gumqjs/quickjs/) 为未修改的上游 [**quickjs-ng v0.19.0**](https://github.com/quickjs-ng/quickjs)（**MIT License**，详见 [`gumqjs/quickjs/LICENSE`](gumqjs/quickjs/LICENSE)）。
