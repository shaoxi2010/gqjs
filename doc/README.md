# GumQJS (`gqjs`) 技术文档

`gqjs`（库名 `libgumqjs`，命令行 `gqjs`）是一个基于 **未修改上游 `quickjs-ng v0.19.0`** 与 **GLib / GIO** 的轻量级嵌入式 JavaScript 运行时。它既可以作为独立的 Linux 系统脚本引擎（`gqjs` CLI）直接操作文件系统、进程/信号、D-Bus、Socket/TLS 与 SQLite，也可以作为嵌入式 C 库（`libgumqjs`）以显式事件循环/多线程模型集成到守护进程、HMI 或桌面应用中。

## 文档导航

| 文档 | 目标读者 | 核心内容 |
| :--- | :--- | :--- |
| [项目总览 (README)](../README.md) | 所有用户 | 项目简介、核心优势、构建安装、7 组示例矩阵、快速上手、许可与致谢 |
| [JavaScript API 参考手册](./js-api-reference.md) | 脚本开发者 | **按功能域组织的完整 JS 手册**（含 `[async]`/`[sync]`/`[callback]` 速查、`using`/`await using`、`AbortController`/`TextEncoder`/`TextDecoder`/`sleep`/磁盘 ESM & JSON 模块/`Fs`/`File`/`Path`/`Process`/`Os.Unix`/`System`/`Subprocess`/`KeyFile`/`Xml`/`Variant`/`Crypto`/`Checksum`/`Socket`/`Stream`/`DBus`/`SqliteDatabase` 与独立模块 `js/{cli,dbus,systemd}.js`） |
| [GumQJS 使用与外部集成指南](./gumqjs-usage.md) | 宿主应用、`.so` 与 CLI 开发者 | 构建安装（含 `-Dsqlite`）、`gqjs` CLI、纯不透明 `GumQuickVm`/`GumQuickScope`/`GumQuickSource` 与 `gum_quick_vm_post()`、统一 `GumQuickCall`/`GumQuickFuncDef`/`GumQuickClassDef`（含 `opaque_destroy`）、公开 **`GumQuickResource`**、统一 **`GumQuickPromise`（回调/`GSource`/GIO/`GTask` 与 `FLAG_SERIALIZED`）**、四阶段 `GumQuickBindingDef`、原生 `.so` 模块（`GumQuickModuleDef`）、多线程并发 VM 与 `GVariant` 映射 |
| [Binding 编程规划与实现详解](./bindings-guide.md) | 运行时与绑定开发者 | `gumqjs/core/` 严格三层 DAG、Binding 目录分层、生命周期四阶段、宏与共享参数解析/GVariant 引擎、事件循环 `GumQuickLoop`（`GumQuickSource`）、三轴正交公开资源生命周期管理器（`GumQuickResource`）与统一异步引擎（`GumQuickPromise`）、新增 Binding 检查清单，以及全部 15 个模块实现剖析 |

## 项目整体架构

```mermaid
flowchart TD
    CLI["tools/gqjs.c (gqjs CLI)"] --> PublicAPI["Layer 3: gumquick.h / 纯不透明 GumQuickVm + Scope + 宿主桥 (.so) + 符号边界 libgumqjs.map"]
    HostApp["外部 C/C++ 宿主应用"] --> PublicAPI
    PublicAPI --> Services["Layer 2: Mem / Value / Variant / ESM / Loop(GumQuickSource) / Resource / Async(GumQuickPromise)"]
    Services --> Core["Layer 1: GumQuickCore (纯 QuickJS 底座: rt/ctx/Scope/usage/keepalive/异常/module_data)"]
    Core --> QJS["gumqjs/quickjs (上游 quickjs-ng v0.19.0, 零补丁)"]
    Core --> RuntimeJS["gumqjs/runtime/*.js (GLib GResource 压缩内嵌)"]
    PublicAPI --> Bindings["原生功能绑定 bindings/"]

    Bindings --> B1["glib: Process, System, Path, TextEncoder/TextDecoder, KeyFile, Xml, Subprocess, Checksum/Crypto"]
    Bindings --> B2["io: File, Fs (+Fs.Dir, Fs.watch), Stream, Socket (+TLS, DatagramSocket)"]
    Bindings --> B3["os: Os.Unix (凭证, isTty, mmap, onSignal, kill, Socket, InputStream/OutputStream)"]
    Bindings --> B4["dbus: DBus, DBusConnection (core / client / export + GumQuickVariant)"]
    Bindings --> B5["storage: SqliteDatabase, SqliteStatement, GumMemoryVfs (可选)"]
```

## 目录结构速览

| 目录 / 文件 | 职责 |
| :--- | :--- |
| `gumqjs/quickjs/` | 未修改的上游 `quickjs-ng v0.19.0`（见 `UPSTREAM.md`） |
| `gumqjs/core/` | 严格三层 DAG 引擎核心：**Layer 1** `gumquickcore`（纯 QuickJS 底座：Scope/`usage_count`/`keepalive_count`/异常/`module_data`）；**Layer 2** 独立服务 `gumquickmem`（`JS_NewRuntime3` `O(1)` 内存服务）、`gumquickvalue`（延后零拷贝 `BytesView`、公开 `opt_*`/`throw*`）、`gumquickvariant`、`gumquickesm`、`gumquickloop`（微任务泵/JS 定时器/托管 `GumQuickSource`）、`gumquickresource`（公开三轴正交 `GumQuickResource`）、`gumquickasync`（`AbortSignal`/`sleep`/三合一 `GumQuickPromise`/GIO 桥/`GTask`）；**Layer 3** `gumquick-{vm,addon}.h` + `gumquickvm`/`eval`/`host`（纯不透明 `GumQuickVm`/`Scope`、`gum_quick_vm_post`、声明式 `GumQuickClassDef` 与原生 `.so` 模块） |
| `gumqjs/runtime/` | 极简内建 JS 运行时层（`AbortController`/`AbortSignal` 1:1 `GCancellable` 桥接、定时器延迟规范化、`console`、错误堆栈格式化） |
| `js/` | 独立可选纯 JS ES 模块（`js/cli.js`、`js/dbus.js`、`js/systemd.js`，安装至 `<prefix>/share/gumqjs/`，不注入 `globalThis`，支持 `gumqjs/*.js` 裸导入） |
| `bindings/glib/` | `Process`、`System`、`Path`、`Crypto`、`TextEncoder`/`TextDecoder`、`KeyFile`、`Xml`、`Subprocess`、`Checksum` |
| `bindings/io/` | `File`（含异步 `openRead`/`openWrite`）、`Fs`（含 `Fs.Dir` 与 `Fs.watch`）、异步 `Stream` 与纯 IPv4/IPv6 `Socket`（含 GIO TLS 与 `DatagramSocket`） |
| `bindings/os/` | OS 专属组件：`Os.Unix`（凭证、`isTty`、`mmap`、6 槽位 `onSignal`、`kill`、`Socket`、`InputStream`/`OutputStream`），全仓唯一依赖 `gio-unix` 与 POSIX 系统调用 |
| `bindings/dbus/` | 按职责拆分为连接/槽位（`gumquickdbus.c`）、客户端（`gumquickdbus-client.c`）与服务端导出（`gumquickdbus-export.c`）的 GDBus 绑定 |
| `bindings/storage/` | `SqliteDatabase`、`SqliteStatement` 与加锁内存 VFS（`-Dsqlite=auto|enabled|disabled` 可选编译） |
| `tools/gqjs.c` | 独立 CLI（`run` / `eval` / `compile` / `#!/usr/bin/env gqjs` 直跑、参数透传与 Node.js 风格信号协调） |
| `libgumqjs.map` | Linux 链接器版本脚本，限制 `libgumqjs.so` 仅导出公开 `gum_quick_*`/`JS_*` ABI 符号 |
| `examples/` | 7 组可运行范例（原生 `.so` 模块、C 宿主原生类嵌入、多线程并发 VM、Linux 边缘代理、D-Bus 服务、可执行 CLI 工具、JS/C 双宿主共用插件的模块化 D-Bus 守护进程） |
| `tests/` | `engine`（JS 运行时 + CLI 端到端）与 `library`（C 宿主生命周期/多线程/4阶段绑定/原生 `.so`/互操作）两套测试 |

## 快速验证

```bash
meson setup build -Dbuild_tests=true
meson compile -C build
G_DEBUG=fatal-criticals meson test -C build --print-errorlogs
```
