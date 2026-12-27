# GumQJS (`gqjs`) 技术文档

`gqjs`（库名 `libgumqjs`，命令行 `gqjs`）是一个基于 **未修改上游 `quickjs-ng v0.9.0`** 与 **GLib / GIO** 的轻量级嵌入式 JavaScript 运行时。它既可以作为独立的 Linux 系统脚本引擎（`gqjs` CLI）直接操作文件系统、进程/信号、D-Bus、Socket/TLS 与 SQLite，也可以作为嵌入式 C 库（`libgumqjs`）以显式事件循环/多线程模型集成到守护进程、HMI 或桌面应用中。

## 文档导航

| 文档 | 目标读者 | 核心内容 |
| :--- | :--- | :--- |
| [项目总览 (README)](../README.md) | 所有用户 | 项目简介、核心优势、构建安装、7 组示例矩阵、快速上手、许可与致谢 |
| [JavaScript API 参考手册](./js-api-reference.md) | 脚本开发者 | **按功能域组织的完整 JS 手册**（含 `[async]`/`[sync]`/`[callback]` 速查、`AbortController`/`TextEncoder`/`TextDecoder`/`sleep`/磁盘 ESM/`Fs`/`File`/`Path`/`Process`/`System`/`Subprocess`/`KeyFile`/`Xml`/`Base64`/`Crypto`/`Checksum`/`Socket`/`Stream`/`DBus`/`SqliteDatabase` 与独立模块 `js/cli.js`） |
| [GumQJS 使用与外部集成指南](./gumqjs-usage.md) | 宿主应用与 CLI 开发者 | 构建安装、`gqjs` CLI、单一 `gum_quick_vm_new(ctx, &err)` 循环接入（支持 GTK/Qt 主线程与 `QThread`）、统一 `GumQuickCall`/`GumQuickFuncDef`、四阶段 `GumQuickBindingDef` 原生 C 类扩展、多线程并发 VM 与 `GVariant` 映射 |
| [Binding 编程规划与实现详解](./bindings-guide.md) | 运行时与绑定开发者 | Binding 目录分层、生命周期四阶段、宏与共享参数解析/GVariant 引擎、异步 `GumQuickOperation` 模型、新增 Binding 检查清单，以及全部模块实现剖析 |

## 项目整体架构

```mermaid
flowchart TD
    CLI["tools/gqjs.c (gqjs CLI)"] --> PublicAPI["gumquick.h / GumQuickVm (显式循环/多线程 + 直连生命周期)"]
    HostApp["外部 C/C++ 宿主应用"] --> PublicAPI
    PublicAPI --> VMBridge["GumQuickCall / GumQuickFuncDef / GumQuickBindingDef / Callback / Promise"]
    PublicAPI --> ESM["GumQuickESM (磁盘 ESM / Shebang / 字节码)"]
    PublicAPI --> Core["GumQuickCore + GumQuickValue + GumQuickVariant + GumQuickObject"]
    Core --> QJS["gumqjs/quickjs (上游 quickjs-ng v0.9.0, 零补丁)"]
    Core --> RuntimeJS["gumqjs/runtime/*.js (预编译字节码 gumquick-runtime.h)"]
    PublicAPI --> Bindings["原生功能绑定 bindings/"]

    Bindings --> B1["glib: Process (+SignalWatcher), System, Path, TextEncoder/TextDecoder, Base64, KeyFile, Xml, Subprocess, Checksum/Crypto"]
    Bindings --> B2["io: File, Fs (+Fs.Dir, Fs.watch), Stream, Socket (+TLS, DatagramSocket)"]
    Bindings --> B3["dbus: DBus, DBusConnection (共享 GumQuickVariant)"]
    Bindings --> B4["storage: SqliteDatabase, SqliteStatement (可选)"]
```

## 目录结构速览

| 目录 / 文件 | 职责 |
| :--- | :--- |
| `gumqjs/quickjs/` | 未修改的上游 `quickjs-ng v0.9.0`（见 `UPSTREAM.md`） |
| `gumqjs/core/` | 引擎核心：`GumQuickVm` 公开 API 与直连四阶段生命周期、`gumquickesm`（磁盘 ESM/`#!`/字节码）、共享 `gumquickcore`/`gumquickvalue`/`gumquickvariant`/`gumquickobject` |
| `gumqjs/runtime/` | 内建 JS 运行时层（Promise 封装、`AbortController`/`AbortSignal`、`sleep`、`console`、错误堆栈格式化） |
| `js/` | 独立可选纯 JS ES 模块（如 `js/cli.js`，不注入 `globalThis`，由脚本按需 `import`） |
| `bindings/glib/` | `Process`（含 `SignalWatcher`）、`System`、`Path`、`Base64`、`Crypto`、`TextEncoder`/`TextDecoder`、`KeyFile`、`Xml`、`Subprocess`、`Checksum` |
| `bindings/io/` | `File`、`Fs`（含 `Fs.Dir` 与 `Fs.watch`）、异步 `Stream` 与 `Socket`（含 TLS 与 `DatagramSocket`） |
| `bindings/dbus/` | 基于 `GDBusConnection` 与共享 `gumquickvariant` 的 D-Bus 客户端/服务端/信号 |
| `bindings/storage/` | `SqliteDatabase`、`SqliteStatement` 与内存 VFS（`HAVE_SQLITE` 可选编译） |
| `tools/gqjs.c` | 独立 CLI（`run` / `eval` / `compile` / `#!/usr/bin/env gqjs` 直跑与参数透传） |
| `examples/` | 7 组可运行范例（原生 `.so` 模块、C 宿主原生类嵌入、多线程并发 VM、Linux 边缘代理、D-Bus 服务、可执行 CLI 工具、JS/C 双宿主共用插件的模块化 D-Bus 守护进程） |
| `tests/` | `engine`（JS 运行时 + CLI 端到端）与 `library`（C 宿主生命周期/多线程/4阶段绑定/互操作）两套测试 |

## 快速验证

```bash
meson setup build -Dbuild_tests=true
meson compile -C build
meson test -C build --print-errorlogs
```
