# Example 08：单进程模块化 D-Bus 守护进程（JS / C 双宿主）

本目录提供一个生产级参考范例，展示如何将**多个小型系统服务融合进单个 Linux 守护进程**：**1 个进程、1 个事件循环线程、1 条 D-Bus 连接、1 个总线名（Bus Name）**，每新增一个业务能力只需往 `services/` 目录放入一个 `.js` 文件。

目录内同时提供 **纯 JS 宿主（`main.js`）** 与 **C 嵌入式宿主（`main.c`）** 两套实现，**100% 共享同一套 `services/*.js` 插件文件**（零修改、零宿主分支判断）。

```text
examples/08_modular_daemon/
├── README.md        # 本文档：架构设计、D-Bus 规范、插件契约与 JS/C 差异
├── main.js          # 纯 JS 宿主（gqjs：1 线程 + 1 VM + Fs.watch）
├── main.c           # C 宿主（libgumqjs：1 线程 + 每服务独立 GumQuickVm + GFileMonitor）
└── services/        # 双宿主共用的热插拔子服务目录（一个文件 = 一个子服务）
    ├── power.js     # 电源策略服务：导出 /Power，广播 D-Bus 信号与进程内事件
    ├── led.js       # LED 控制服务：导出 /Led，监听电源事件自动联动调光，退出关灯
    └── telemetry.js # 遥测聚合服务：导出 /Telemetry，后台采样并调用宿主异步硬件温度接口
```

---

## 一、整体架构设计

```mermaid
flowchart TD
    Client["外部客户端 (busctl / systemd / 业务进程)"] -->|单一 Bus Name: org.gumqjs.ModularDaemon| DBusConn["进程级共享 GDBusConnection"]

    subgraph Daemon["单进程守护进程 (1 线程 / 1 GMainLoop / 0 业务互斥锁)"]
        Watch["目录热监控 (Fs.watch / GFileMonitor)<br/>40ms 防抖 + SHA-256 快照对账"] --> Sup["服务监督器 (Supervisor)<br/>启停 / 热重载 / 故障计数 / 自动熔断"]
        DBusConn --> Ctrl["统一控制面 /org/gumqjs/Daemon<br/>org.gumqjs.Daemon1"]
        Ctrl <--> Sup

        Sup --> BusMetrics["进程内共享底座<br/>EventBus (on/emit) + Metrics + HostCtl"]

        subgraph Plugins["services/*.js 子服务插件"]
            P1["power.js<br/>/org/gumqjs/Daemon/Power"]
            P2["led.js<br/>/org/gumqjs/Daemon/Led"]
            P3["telemetry.js<br/>/org/gumqjs/Daemon/Telemetry"]
        end

        Sup --> P1 & P2 & P3
        BusMetrics <--> P1 & P2 & P3
        DBusConn <--> P1 & P2 & P3
    end
```

### 核心设计原则

1. **单线程事件循环免锁**：I/O 编排型小服务不需要多线程并发。无论是 `main.js`（单 VM）还是 `main.c`（多 VM 共用 1 个 `GMainLoop`），所有回调都在同一个事件循环线程串行执行，宿主原生控制接口（如 C 侧硬件/HAL/共享状态）**零互斥锁**。
2. **文件即服务（目录快照对账）**：不依赖易碎的单条 inotify 事件类型，而是以 `Fs.watch` / `GFileMonitor` 作为变更触发器，经 `40ms` 防抖后扫描目录计算 `SHA-256` 与内存注册表对账：
   - **新增 `.js`** -> 自动加载并上线；
   - **修改 `.js`** -> 摘要变化才触发热重载（规避编辑器重复事件）；若改出语法错则隔离降级为 `failed`，修复保存后自动热恢复；
   - **删除 / 移出 `.js`** -> 自动停服、调用 `exit(ctx)`、注销其 D-Bus 路径并移出注册表；
   - **忽略规则**：`.` 或 `_` 开头的文件（编辑器临时文件、内部辅助模块）和非 `.js` 文件自动跳过。
3. **故障隔离与自动熔断（Quarantine）**：
   - 单个插件语法错或 `init(ctx)` 中途抛错：立即回滚其半成品 D-Bus 路径与定时器，记为 `failed`，不影响其他正常服务上线；
   - 事件监听回调抛错：双向隔离，绝不反向打断发射方（如 `power.js`）或其他监听者（如 `led.js`）；
   - 后台定时/事件回调连续异常达到 `maxFaults`（默认 `3`，插件可导出覆写）：自动下线该服务（停定时器、退订事件、注销 D-Bus 路径、标为 `faulted` 并广播信号）；
   - **客户端非法入参豁免**：D-Bus 方法抛出的业务校验错误（如非法 profile 参数）直接回复 D-Bus Error 给调用方，**不计入后台故障数**，防止外部错误请求把健康服务 DoS 熔断。

---

## 二、D-Bus 设计详解

### 2.1 单 Bus Name + 树形 Object Path

为每个小服务单独申请 Bus Name 会浪费总线连接、策略配置与客户端发现成本。本范例遵循 D-Bus 标准对象树模型：**全进程只抢占 1 个总线名**，由控制面与各子服务分别挂载不同 Object Path：

```text
Bus Name: org.gumqjs.ModularDaemon  (自测模式附加 PID 避免冲突)
└── /org/gumqjs/Daemon              [org.gumqjs.Daemon1]      <- 宿主统一控制面
    ├── /Power                      [org.gumqjs.Power1]       <- services/power.js
    ├── /Led                        [org.gumqjs.Led1]         <- services/led.js
    └── /Telemetry                  [org.gumqjs.Telemetry1]   <- services/telemetry.js
```

- **自动对象树自省**：在 GDBus 上，当各子路径挂在同一条 `GDBusConnection` 下时，客户端对 `/org/gumqjs/Daemon` 调用 `org.freedesktop.DBus.Introspectable.Introspect`（或执行 `busctl tree org.gumqjs.ModularDaemon`）会自动枚举出所有在线子节点 `Led`、`Power`、`Telemetry`；某子服务停服或被删后，该节点自动从对象树消失。
- **零启动竞态顺序**：启动阶段严格遵循 **先加载全部初始子服务并导出对象路径 -> 导出控制面 -> 最后再 `ownName()`**。客户端一旦监听到服务名上线，所有子路径已全部就绪，不会出现 `UnknownObject` 竞态。
- **多 VM 共享单例连接（C 宿主关键原理）**：GLib 的 `g_bus_get()` 返回**进程级单例 `GDBusConnection`**。在 `main.c` 中，C 宿主与 N 个独立 `GumQuickVm` 自动复用同一条连接；`bindings/dbus/gumquickdbus.c` 按 VM 各自记录导出 ID，因此调用 `gum_quick_vm_close(vm)` 时**只会注销该故障/卸载 VM 自己的对象路径**，绝不影响宿主控制面及其他子服务。

### 2.2 控制面接口：`org.gumqjs.Daemon1`（路径 `/org/gumqjs/Daemon`）

| 成员 | 类型 | 签名 | 说明 |
| :--- | :---: | :--- | :--- |
| `ListServices` | Method | `() -> as` | 返回全部已发现子服务名（排序） |
| `GetStatus` | Method | `() -> a{sv}` | 返回 `busName`、`host`、`pid`、`watching`、`serviceCount`、`runningCount`、`failedCount`、`faultedCount`、`exportedPaths` |
| `GetServiceInfo` | Method | `(s name) -> a{sv}` | 返回单服务 `name`、`status`、`revision`、`faultCount`、`maxFaults`、`lastError`、`exportedPaths` |
| `StopService` | Method | `(s name) -> b` | 单独停止并注销某个子服务（触发 `exit(ctx)`），不影响其他服务 |
| `RestartService` | Method | `(s name) -> b` | 重启单个子服务（若磁盘文件有变更则同步加载最新代码） |
| `ServiceStateChanged` | Signal | `(s name, s status, s detail)` | 服务状态变更广播（`running` / `stopped` / `failed` / `faulted` / `removed`） |

### 2.3 业务子服务接口一览

| 插件文件 | Object Path | Interface | 暴露能力 |
| :--- | :--- | :--- | :--- |
| `services/power.js` | `/org/gumqjs/Daemon/Power` | `org.gumqjs.Power1` | `SetProfile(s) -> a{sv}`、读写属性 `Profile (s)`、信号 `ProfileChanged(s, u)` |
| `services/led.js` | `/org/gumqjs/Daemon/Led` | `org.gumqjs.Led1` | `SetBrightness(u) -> u`、异步 `BlinkAsync(u) -> u`、读写属性 `Brightness (u)` |
| `services/telemetry.js` | `/org/gumqjs/Daemon/Telemetry` | `org.gumqjs.Telemetry1` | 异步 `GetSnapshot() -> a{sv}`（汇聚采样数、跨服务指标与宿主硬件温度 `tempC`） |

---

## 三、插件契约与 `ctx` 接口设计

每个 `services/*.js` 都是标准 ES Module，只需导出对称的生命周期函数 `init` 与可选 `exit`：

```js
export const name = 'my_service';  // 可选：默认取文件名（不含 .js）
export const maxFaults = 3;        // 可选：后台连续异常熔断阈值，默认 3

export async function init(ctx) {
  // 1. 注册共享指标、进程内事件、定时采样或导出 D-Bus 对象
  ctx.exportObject(`${ctx.basePath}/MyService`, XML, handlers);
}

export async function exit(ctx) {
  // 2. 停服 / 热重载 / 删文件 / 熔断 / 进程退出前的对称收尾（如关灯、刷盘）
}
```

### 3.1 统一 `ctx` API 速查表

| 接口 | 用途 | 行为说明 |
| :--- | :--- | :--- |
| `ctx.bus` | 共享 `DBusConnection` | 已连接至 `--bus session\|system`，可直接发信号或发起客户端调用 |
| `ctx.basePath` / `ctx.file` | 路径常量 | 统一根路径 `/org/gumqjs/Daemon` 与当前插件规范化文件路径 |
| `ctx.exportObject(path, xml, handlers)` | 导出 D-Bus 对象 | 自动登记到该服务的生命周期，卸载/回滚/熔断时自动注销 |
| `ctx.on(topic, fn)` / `ctx.emit(topic, payload)` | 进程内事件总线 | 跨服务零 IPC 联动；监听异常自动隔离并归属到订阅者，卸载自动退订 |
| `ctx.setMetric(key, val)` / `ctx.getMetrics()` | 跨服务共享指标 | 键值存储（支持 `GVariant` 兼容的基本类型/对象/数组），单线程免锁 |
| `ctx.setInterval(fn, ms)` / `ctx.setTimeout(fn, ms)` | 托管定时器 | 自动捕获同步异常与 Promise rejection 计入该服务故障数，卸载自动取消 |
| `ctx.runTask(fn)` | 托管后台异步任务 | 捕获 fire-and-forget 异步异常，防止产生未归属的 unhandled rejection |
| `ctx.onStop(fn)` | 补充清理钩子 | 除顶层 `export exit(ctx)` 外，可在闭包内就近登记额外清理回调 |
| `ctx.host.readHardwareTemp()` | 宿主扩展控制接口 | 演示向所有插件暴露统一宿主能力（C 宿主走原生异步 `GumQuickPromise`，JS 宿主走异步模拟） |
| `ctx.log(...args)` | 规范化日志 | 常驻 `--serve` 模式下输出 `[serviceName] ...` |

### 3.2 严格生命周期与卸载顺序

```text
[加载/启动]
  import/compile -> init(ctx) --(失败)--> 立即回滚导出/定时器/监听 -> status = 'failed' (不调 exit)
                        │
                     (成功)
                        ▼
                status = 'running' -> 广播 ServiceStateChanged
                        │
         (StopService / 热重载 / 删文件 / 熔断 / 进程退出)
                        ▼
  1. 停止接新请求：取消定时器 -> 退订事件 -> 注销 D-Bus 对象
  2. 执行 await exit(ctx) 及 onStop 钩子（独立 try/catch + 1000ms 超时保护）
  3. 释放运行时（C 宿主调用 gum_quick_vm_close 彻底销毁 JSRuntime）
```

---

## 四、JS 版（`main.js`）与 C 版（`main.c`）差异对比

两套宿主对插件层和 D-Bus 客户端暴露的接口完全一致，核心差异在于**运行时隔离深度**与**原生扩展方式**：

| 对比维度 | `main.js`（纯 JS 宿主） | `main.c`（C 宿主 `libgumqjs`） |
| :--- | :--- | :--- |
| **运行形态** | 直接由 `gqjs` CLI 执行（支持 `#!` 直跑），无需编译 | 编译链接 `libgumqjs` 与 `gio-unix-2.0` 的独立二进制 |
| **VM 与隔离模型** | **1 线程 + 1 个 `GumQuickVm`**（所有插件共享同一 `JSRuntime`） | **1 线程 + N 个独立 `GumQuickVm`**（经 `gum_quick_vm_new(app->ctx, &err)` 共享 1 个 `GMainLoop`） |
| **全局作用域隔离** | 软隔离（依赖 ESM 模块作用域，插件若修改 `globalThis` 会互相可见） | **硬隔离**（每服务独立 `JSRuntime`/`JSContext`，互不可见） |
| **热重载实现与残留** | 通过 `Script.load("${file}?rev=N", src)` 绕过 ESM 路径缓存；旧模块定义在进程生命周期内驻留缓存 | 先等待 `exit(ctx)`，再 `gum_quick_vm_close(vm)` **100% 彻底销毁旧运行时**，新建 VM 重新加载，**零模块/闭包/内存残留** |
| **裸 `setInterval` 崩溃归属** | 仅托管 `ctx.setInterval` 可精准归属熔断；插件若直接调裸 `setInterval` 抛错无法精准定位到子服务 | **全量精准归属**：每 VM 独立绑定 `gum_quick_vm_set_error_handler()`，连插件里裸 `setInterval` 抛错也能精准计入该 VM 并自动熔断销毁 |
| **`Process.exit()` 影响** | 在单 VM 中会触发退出当前整个 `gqjs` VM | **仅退出该子服务 VM**（由 `on_exit_sweep` 回收并记为 `failed`/`stopped`），绝不影响宿主和其他服务 |
| **进程内事件与状态** | JS 内存 `Map` 与 `Set` | C 侧免锁 `GHashTable`（`GVariant`）+ 生命周期安全 `GumQuickCallback` 跨 VM 调用 |
| **原生控制接口扩展** | 仅限内置 GLib/GIO 绑定，或经子进程/D-Bus 协同外部服务 | 直接 `gum_quick_vm_register_module()` / `GumQuickBindingDef` 零锁注入任意 C/C++ 控制接口与异步 `GumQuickPromise` |
| **`SIGTERM` 下 `async exit()`** | `gqjs` CLI 采用 Node.js 信号语义，注册 `Process.onSignal('SIGTERM', ...)` 后信号让渡给 JS，可完整等待所有 `async exit(ctx)`（带 1s 超时）后再调用 `Process.exit(0)` 退出 | 宿主完全掌控 `GMainLoop`，`SIGTERM` 时**完整等待所有 `async exit(ctx)`**（带 1s 超时）后再安全退出 |
| **适合场景** | 快速编写轻量 Linux 自动化/桌面/边缘脚本，不想维护 C 构建 | 需要暴露大量原生 C/C++ 控制接口、要求长期 7×24 运行零热更内存积累、或希望隔离半可信子服务插件 |

### 4.1 性能实测参考与选型取舍

在 Debian aarch64（debug 构建，加载 `power` / `led` / `telemetry` 3 个子服务，连续 500 次 D-Bus 往返）上的实测参考数据：

| 指标 | `main.js`（纯 JS，1 VM） | `main.c`（C 宿主，3 独立 VM） | 差异原因 |
| :--- | :---: | :---: | :--- |
| **冷启动到总线就绪** | ~17 ms | ~12 ms | `main.c` 省去 `gqjs` CLI 解析与 JS 监督器编译开销 |
| **稳态内存（`VmRSS`）** | ~8.2–8.4 MB | ~8.8–8.9 MB | 每增加 1 个独立 `GumQuickVm` 约增加 ~200–300 KB |
| **`SetProfile` 跨服务联动** | ~0.151 ms/次（~6,625 req/s） | ~0.108 ms/次（~9,288 req/s） | `main.c` 省去 JS 监督器代理包装开销，快 ~40% |
| **`GetStatus` 控制面查询** | ~0.125 ms/次（~7,985 req/s） | ~0.122 ms/次（~8,171 req/s） | 两者均接近 `dbus-daemon` IPC 往返下限（~0.1 ms） |

- **常规 D-Bus 业务（3–10 个子服务）**：瓶颈主要在 D-Bus IPC 本身，两者都在 **~0.1 ms / ~8 MB** 同一量级，优先按开发方式与隔离需求选型。
- **偏好 `main.js`（单 VM）的场景**：
  - 进程内存在**超高频纯 JS 互调**（`ctx.emit` / `ctx.getMetrics` 直接传递 JS 对象引用，零序列化拷贝；多 VM 需走 `JSValue <-> GVariant` 编组）；
  - 子服务数量极多（如 30–50 个）且不常原地热更，需要把内存压到最低。
- **偏好 `main.c`（单线程多 VM）的场景**：
  - 需要频繁调用**原生 C/C++ 硬件控制接口**（直接通过 `GumQuickFuncDef` / `GumQuickBindingDef` 绑定，控制面不进 JS）；
  - **7×24 长期运行且高频热重载**（每次重载 `gum_quick_vm_close()` 彻底释放旧 `JSRuntime`，内存曲线平稳不涨）；
  - 要求硬隔离全局作用域、裸定时器崩溃自动归属熔断，以及 `SIGTERM` 完整等待异步 `exit(ctx)`。

> **架构天花板提醒**：两套实现均运行在单线程单进程中，能够完整隔离 JS/异步/初始化故障，但**无法拦截两类硬故障**：
> 1. **同步死循环 / 长时间阻塞 C 调用**（会卡住共享事件循环）——此类服务应拆分到独立线程 VM（参见 [`examples/04_embed_multithread.c`](../04_embed_multithread.c)，支持 `gum_quick_vm_interrupt()`/`terminate()` 强杀）；
> 2. **宿主原生 C 扩展或底层驱动缺陷引发进程级崩溃（`SIGSEGV`/`SIGABRT`）**——此类高危模块应拆分为独立进程，交由 systemd 守护隔离。

---

## 五、构建与实操体验

### 1. 运行内置全量自测（含热插拔与故障注入验证）

```bash
# 纯 JS 宿主自测
dbus-run-session -- gqjs run examples/08_modular_daemon/main.js

# C 宿主独立编译（meson install 之后）并自测
gcc examples/08_modular_daemon/main.c \
    $(pkg-config --cflags --libs gumqjs gio-unix-2.0) -o modular_daemon_c
dbus-run-session -- ./modular_daemon_c \
    --services-dir examples/08_modular_daemon/services
```

> 在源码仓库内可直接执行 `meson test -C <builddir> example_modular_daemon example_embed_modular_daemon --verbose` 一次验证两套宿主。

### 2. 以 `--serve` 常驻模式体验实时热插拔

```bash
# 终端 1：启动任意一套宿主（两套命令与 D-Bus 接口完全一致）
./examples/08_modular_daemon/main.js --serve
# 或：
# ./modular_daemon_c --serve --services-dir examples/08_modular_daemon/services

# 终端 2：查看统一 D-Bus 对象树与子服务状态
busctl --user tree org.gumqjs.ModularDaemon
busctl --user call org.gumqjs.ModularDaemon /org/gumqjs/Daemon org.gumqjs.Daemon1 ListServices
busctl --user call org.gumqjs.ModularDaemon /org/gumqjs/Daemon/Power org.gumqjs.Power1 SetProfile s performance
busctl --user call org.gumqjs.ModularDaemon /org/gumqjs/Daemon/Telemetry org.gumqjs.Telemetry1 GetSnapshot

# 实时热增 / 热改 / 热删体验：
# 往 services/ 新建一个导出 init(ctx)/exit(ctx) 的 .js -> 自动上线
# 修改保存 -> 自动先调旧 exit(ctx) 再热重载新版本
# rm 删除 -> 自动调用 exit(ctx) 并从 D-Bus 对象树移除
```
