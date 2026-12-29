# GumQJS JavaScript API 参考手册

本手册完整描述当前 `gqjs` / `libgumqjs` 运行时向 JavaScript 暴露的全部全局函数、对象、类、属性、行为约定与实战样例。你**无需查阅 C 源码**即可编写 Linux 系统脚本、网络服务、D-Bus 守护程序与嵌入式脚本插件。

> **引擎基础**：内置上游 `quickjs-ng v0.9.0`（支持 ES2023+、ES Modules、Top-Level `await`、`async`/`await`、`BigInt`、`Proxy`、`WeakRef`、`FinalizationRegistry`、`TypedArray`、`Promise.allSettled` 等）。脚本默认运行在严格模式（`'use strict'`）下；64 位大整数与弱引用析构请直接使用原生 ES2020 `BigInt` 与 ES2021 `WeakRef` / `FinalizationRegistry`。

---

## 目录

0. [执行模型总览：`[async]` / `[sync]` / `[callback]` 速查表](#0-执行模型总览async--sync--callback-速查表)
1. [全局基础：日志、定时器、`sleep`、`TextEncoder`/`TextDecoder` 与独立 `js/cli.js` 模块](#1-全局基础日志定时器sleeptextencodertextdecoder-与独立-jsclijs-模块)
2. [脚本与磁盘 ES Module (`Script` / `import.meta`)](#2-脚本与磁盘-es-module-script--importmeta)
3. [进程、系统、路径、OS 组件、Base64 与 Crypto (`Process` / `Os.Unix` / `System` / `Path` / `Base64` / `Crypto`)](#3-进程系统路径base64-与-crypto)
4. [INI 配置文件与轻量 XML (`KeyFile` / `Xml`)](#4-ini-配置文件与轻量-xml-keyfile--xml)
5. [子进程管理 (`Subprocess`)](#5-子进程管理-subprocess)
6. [哈希校验 (`Checksum` / `Crypto.hash`)](#6-哈希校验-checksum-sync)
7. [文件、文件系统与热监控 (`File` / `Fs` / `Fs.Dir` / `Fs.watch`)](#7-文件文件系统与热监控)
8. [异步流 (`IOStream` / `InputStream` / `OutputStream`)](#8-异步流-stream-async)
9. [网络套接字 (`Socket` / `SocketListener` / `SocketConnection` / `DatagramSocket`)](#9-网络套接字-socket--datagramsocket)
10. [D-Bus 进程间通信 (`DBus` / `DBusConnection`)](#10-d-bus-进程间通信-dbus)
11. [SQLite 数据库 (`SqliteDatabase` / `SqliteStatement`)](#11-sqlite-数据库可选编译-sync)
12. [与 Frida JS API 的快速差异对照](#12-与-frida-js-api-的快速差异对照)

---

## 0. 执行模型总览：`[async]` / `[sync]` / `[callback]` 速查表

在编写异步脚本或并发服务时，区分接口是否返回 `Promise`（以及是否会阻塞当前事件循环）至关重要。本手册全文统一使用以下三类标记：

| 标记 | 含义 | 使用方式与事件循环行为 |
| :--- | :--- | :--- |
| **`[async]`** | 返回原生 `Promise` | 使用 `await` 或 `.then()`；底层走 GIO 异步或宿主 Promise，**不阻塞事件循环**，挂起期间自动保活事件循环 |
| **`[sync]`** | 同步直接返回值 | 直接赋值调用；在 JS 线程立即执行完毕（不让出事件循环） |
| **`[callback]`** | 注册回调监听 / 定时器 | 接收 JS 回调函数（可触发 1 次或多次），返回 ID 或带 `.cancel()` 的句柄；活跃期间自动保活事件循环 |

### 全模块 API 执行模型一目了然

| 模块 | `[async]`（返回 `Promise`，需 `await`） | `[callback]`（事件/定时回调） | `[sync]`（同步直接返回） |
| :--- | :--- | :--- | :--- |
| **全局基础 / 取消与计时** | **`sleep(ms, opts?)`** | `setTimeout`、`setInterval`、`setImmediate`、`queueMicrotask`、`Script.nextTick` | `clearTimeout`、`clearInterval`、`clearImmediate`、`console.*`、`performance.now/timeOrigin`、`AbortController`/`AbortSignal`、`gc`、`TextEncoder`/`TextDecoder`（可选独立模块：`js/cli.js`） |
| **`Script` / ESM** | **`Script.load(name, src)`**、**动态 `import()`** | `Script.nextTick` | `Script.evaluate`、`pin`/`unpin`、静态磁盘 `import`、`import.meta.{url,dirname}` |
| **`File`** | **`File.readContents(path, opts?)`**、**`File.replaceContents(path, data, opts?)`**、**`File.openRead(path, opts?)`**、**`File.openWrite(path, opts?)`** | — | `File.readAllBytes`/`readAllText`/`writeAllBytes`/`writeAllText`、`new File()` 全部同步分块/随机流方法 |
| **`Fs`** | — | **`Fs.watch(path, cb, opts?)`**（返回 `FileMonitor`，调 `.cancel()` / `.setRateLimit()`） | `Fs.exists`/`stat`/`statfs`/`listDir`/`openDir`/`Fs.Dir`/`mkdir`/`mkdtemp`/`rmdir`/`unlink`/`remove`/`rename`/`copyFile`/`chmod`/`symlink`/`readLink` |
| **`KeyFile`** | **`kf.save(path, opts?)`** | — | `new KeyFile`、`loadFromFile`/`loadFromData`/`toData`/`saveSync`/`getStartGroup`/`setListSeparator`/`removeComment` 及全部 `get*`/`set*`/`has*`/`remove*` |
| **`Xml`** | — | `Xml.parseStream`（同步流式事件回调） | `Xml.parse`、`parseFile`、`stringify`、`escape`、`find`、`findAll`、`textOf` |
| **`Subprocess`** | **`Subprocess.exec(argv, opts?)`**（支持 `encoding: 'utf8'\|'binary'`）、**`proc.wait(opts?)`**（及 `proc.stdin`/`stdout`/`stderr` 流方法） | — | `Subprocess.spawn(argv, opts?)`、`shellQuote`、`parseArgv`、`proc.pid`/`stdin`/`stdout`/`stderr`/`sendSignal`/`forceExit` |
| **`Stream`** | **`input.read`/`readAll`/`close`**、**`output.write`/`writeAll`/`close`**、**`io.close`**（读写均支持 `{ signal, timeout }`） | — | `io.input`/`io.output`（Unix fd 流见 `Os.Unix.InputStream` / `OutputStream`） |
| **`Socket`** | **`Socket.listen`**、**`Socket.connect`**、**`Socket.bind`**、**`Socket.resolve`**、**`Socket.reverseResolve`**、**`listener.accept`/`close`**、**`conn.setNoDelay`**、**`dgram.send`/`receive`/`close`**（均支持 `{ signal, timeout }`） | — | `Socket.tlsSupported`、`listener.port`/`path`、`conn.setKeepAlive`/`setTimeout`/`localAddress`/`peerAddress`/`fd`、`dgram.localAddress`/`port`/`path`/`fd`/`setBroadcast`/`setMulticast*`/`join|leaveMulticastGroup` |
| **`Variant`** | — | — | **全部 `[sync]`**（`new Variant(type, value)`、`Variant.from`/`fromBytes`/`parse`、`.type`/`.isContainer`/`.length`/`.unpack()`/`.getChild()`/`.children()`/`.lookup()`/`.equals()`/`.toString()`/`.toBytes()`、`for..of`） |
| **`DBus`** | **`DBus.session`/`system`**、**`bus.call`**（支持 `noAutoStart`/`allowInteractiveAuthorization`）、**`bus.ownName`**（`session`/`system`/`call` 均支持 `{ signal, timeout }`，`exportObject` 导出方法支持 `async`） | **`bus.subscribeSignal`**（2 参 `(payload, meta)` + `arg0` 过滤）、**`bus.watchName`**、**`bus.exportObject`**（被动回调处理器） | `bus.uniqueName`/`isClosed`、`bus.emitSignal`、`unsubscribeSignal`/`unownName`/`unwatchName`/`unexportObject`（可选独立模块：`gumqjs/dbus.js`） |
| **`Process`** | *(借助 `getStdin`/`getStdout`/`getStderr` 返回的异步流)* | — | `getPid`/`getTid`/`getCwd`/`chdir`/`getName`/`setName`/`getenv`/`setenv`/`unsetenv`/`listenv`、`getArgs`/`getScriptPath`/`exit`/`setExitCode`/`getExitCode`/`getStdin`/`getStdout`/`getStderr`（systemd 通知见独立模块 `gumqjs/systemd.js`） |
| **`Os.Unix`** | **`Os.Unix.Socket.listen`/`connect`/`bind`**（及 `Os.Unix.InputStream`/`OutputStream` 异步流） | **`Os.Unix.onSignal(sig, cb)`**（返回 `SignalWatcher`，调 `.cancel()` 停止） | `getUid`/`getEuid`/`getGid`/`getEgid`、`isTty(fd)`、`mmap(path)`、`Os.Unix.Socket.{type,localAddress,peerAddress}(fd)`、`new Os.Unix.InputStream(fd, opts?)`/`OutputStream(fd, opts?)` |
| **`System` / `Path` / `Base64` / `Crypto` / `Checksum`** | — | — | **全部 `[sync]`**（含 `Crypto.hmac`） |
| **`SqliteDatabase`** | — | — | **全部 `[sync]`**（`open`/`openInline`/`exec`/`prepare`/`dump`/`close`、`stmt.*`） |
| **C 宿主扩展** | 宿主调用 `gum_quick_call_new_promise()` / `gum_quick_call_new_cancellable_promise()` 返回的任意函数 | 宿主保存 `GumQuickCallback` 触发的回调 | 宿主普通 `GumQuickFunc` 返回值 |

> **结构化错误约定（类 Node.js）**：所有经 GLib / GIO / POSIX `errno` 与 GDBus 产生的异常对象均自动挂载结构化元信息，可直接程序化分支处理而无需正则匹配错误文本：
> - **`err.code`**：标准化大写错误码（如 `'ENOENT'`、`'EACCES'`、`'EEXIST'`、`'EISDIR'`、`'ENOTDIR'`、`'ENOTEMPTY'`、`'ENOSPC'`、`'EADDRINUSE'`、`'ECONNREFUSED'`、`'ETIMEDOUT'`、`'ECANCELED'`、`'ENOTFOUND'`、`'KEY_NOT_FOUND'`、`'GROUP_NOT_FOUND'`、`'PARSE'` 等）；
> - **`err.domain`**：底层 GLib 错误域名称（如 `'g-io-error-quark'`、`'g-file-error-quark'`、`'g-key-file-error-quark'`、`'g-dbus-error-quark'`）；
> - **`err.dbusName`**：远端 D-Bus 错误名（如 `'org.freedesktop.DBus.Error.InvalidArgs'`、`'org.freedesktop.DBus.Error.NameHasNoOwner'` 或自定义业务错误名），且 `err.message` 已自动剥离冗长的 `GDBus.Error:...:` 前缀。

---

## 1. 全局基础：日志、定时器、`sleep`、`TextEncoder`/`TextDecoder` 与独立 `js/cli.js` 模块

### 1.1 `console` `[sync]`

全局日志对象，所有输出均通过类型化日志回调直接送达宿主（在 `gqjs` CLI 中，`log`/`info`/`debug` 输出至 `stdout`，`warn`/`error` 输出至 `stderr`）：

- `console.log(...args)` / `console.info(...args)` — `level: 'info'`
- `console.debug(...args)` — `level: 'debug'`
- `console.warn(...args)` — `level: 'warning'`
- `console.error(...args)` — `level: 'error'`
- `console.dir(value)` / `console.table(data)` — 格式化检查对象或键值表
- `console.assert(condition, ...args)` — 条件为假时以 `error` 级别输出 `Assertion failed`
- `console.count(label = 'default')` / `console.countReset(label = 'default')` — 命名计数器
- `console.time(label = 'default')` / `console.timeLog(label, ...args)` / `console.timeEnd(label)` — 基于 `performance.now()` 的高精度计时器

> **格式化特性**：普通对象、数组、`Map`、`Set`、`ArrayBuffer`、`DataView`、`TypedArray`、`BigInt`、`Date`、`RegExp`、`Error` 均支持结构化递归打印与循环引用保护（`[Circular]`）。

```js
console.log('启动成功:', { host: System.getHostName(), tags: [1, 2, 3] });
console.log(new Uint8Array([0xde, 0xad, 0xbe, 0xef])); // Uint8Array(4) [ 222, 173, 190, 239 ]
console.time('init');
console.timeEnd('init');
```

### 1.2 定时器、异步等待 `sleep` 与取消信号 (`AbortController` / `AbortSignal`) `[async]` / `[callback]` / `[sync]`

- **`[async]`** `sleep(ms: number, options?: AbortSignal | { signal?: AbortSignal, timeout?: number }): Promise<void>` — 非阻塞异步等待 `ms` 毫秒，支持通过 `AbortSignal` 或 `timeout` 提前取消
- `[callback]` `setTimeout(fn, delay = 0, ...args): number` / `[sync]` `clearTimeout(id): boolean`
- `[callback]` `setInterval(fn, delay, ...args): number` / `[sync]` `clearInterval(id): boolean`
- `[callback]` `setImmediate(fn, ...args): number` / `[sync]` `clearImmediate(id): boolean`
- `[callback]` `queueMicrotask(fn)` / `Script.nextTick(fn, ...args)` — 微任务与本轮末尾调度
- `[sync]` `performance.now(): number` / `performance.timeOrigin: number` — 高精度单调毫秒计时
- **`AbortController`** / **`AbortSignal`**（极简原生实现，无 DOM 依赖，默认错误为带 `name: 'AbortError' | 'TimeoutError'` 与 `code: 'ABORT_ERR' | 'TIMEOUT_ERR'` 的标准 `Error`）：
  - `controller.signal`、`controller.abort(reason?)`
  - `signal.aborted`、`signal.reason`、`signal.onabort`、`signal.throwIfAborted()`、`signal.addEventListener('abort', fn, opts?)` / `removeEventListener('abort', fn)`
  - `AbortSignal.abort(reason?)`、`AbortSignal.timeout(ms)`（仅在存在监听者期间保活事件循环，不会拖慢进程退出）、`AbortSignal.any(signals)`
  - 全部 GIO 异步操作（`Socket.*`、`Os.Unix.Socket.*`、`Stream.*`、`Subprocess.exec/wait`、`DBus.session/system/call`、`File.{readContents,replaceContents,openRead,openWrite}`、`KeyFile.save`、`sleep`）均支持单次操作级 `{ signal, timeout }`，底层通过级联 `GCancellable` 独立取消而不影响所属连接或对象继续复用

```js
const ac = new AbortController();
setTimeout(() => ac.abort('stop'), 50);
await sleep(5000, { signal: ac.signal }).catch(err => console.log('cancelled:', err));

const { stdout } = await Subprocess.exec(['sleep', '10'], { timeout: 100 }).catch(e => ({ stdout: e.code }));
console.log(stdout); // 'TIMEOUT_ERR'
```

### 1.3 垃圾回收 (`gc()`) `[sync]`

- `gc(): void` — 强制触发一次 QuickJS 垃圾回收（适合配合 `WeakRef` / `FinalizationRegistry` 或在测试中及时验证对象析构）。

### 1.4 Web 标准 UTF-8 编解码 (`TextEncoder` / `TextDecoder`) `[sync]`

内置纯 C 原生实现的 WHATWG UTF-8 编解码类（64 位 SWAR ASCII 批扫、零拷贝输入视图与零分配内联流式缓冲，完整支持嵌入式 `\0`、4 字节 Emoji、Unicode 非字符、孤立代理替换为 U+FFFD、BOM 处理与 `{ stream: true }` 分片解码）：

- **`new TextEncoder()`**：
  - `enc.encoding: 'utf-8'`（只读）
  - `enc.encode(input = ''): Uint8Array`
  - `enc.encodeInto(source: string, destination: Uint8Array): { read: number, written: number }`（绝不截断多字节字符或代理对）
- **`new TextDecoder(label = 'utf-8', options?)`**：
  - `label` 支持 `'utf-8'` / `'utf8'` / `'unicode-1-1-utf-8'` 等标准 UTF-8 别名（大小写不敏感，其他编码抛 `RangeError`）
  - `options`：`{ fatal?: boolean, ignoreBOM?: boolean }`（默认均为 `false`）
  - 只读属性：`dec.encoding`、`dec.fatal`、`dec.ignoreBOM`
  - `dec.decode(input?, options?): string`：`input` 支持 `ArrayBuffer`、`TypedArray`、`DataView` 或 `undefined`；`options.stream = true` 支持跨 chunk 的多字节 UTF-8 与 BOM 流式解码

```js
const enc = new TextEncoder();
const dec = new TextDecoder();
const bytes = enc.encode('你好 gqjs 🚀');
console.log(dec.decode(bytes)); // '你好 gqjs 🚀'
```

### 1.5 独立命令行参数解析模块 (`js/cli.js`) `[sync]`

零依赖声明式命令行解析 ES 模块（已移出核心运行时，不注入 `globalThis`，由脚本按需 `import`，安装路径为 `<prefix>/share/gumqjs/cli.js`；默认读取 `Process.getArgs()`）：

- `import { Cli } from 'gumqjs/cli.js'`（已安装环境自动解析 `<prefix>/share/gumqjs/cli.js`，开发期可通过 `GQJS_JS_DIR` 指定目录；亦支持相对路径与默认导入 `import Cli from '.../js/cli.js'`）
- `Cli.parse(spec, argv?): { command, values, positionals, namedPositionals, rest, helpText }`
- `Cli.formatHelp(spec, commandName?): string` — 生成格式化帮助文本
- **`spec` 配置项**：
  - `name?`（默认脚本文件名）、`version?`（设置后自动启用 `-V`/`--version`）、`description?`、`usage?`
  - `strict?`（默认 `true`，拒绝未知选项或多余位置参数）
  - `exitOnHelp?`（默认 `true`，命中 `-h`/`--help`/`-V`/`--version` 时打印并调用 `Process.exit(0)`；设 `false` 时返回 `{ help: true }` / `{ version: true }`）
  - `exitOnError?`（默认 `true`，校验失败打印错误至 `stderr` 并调用 `Process.exit(2)`；设 `false` 时抛 `Cli.CliError`）
  - `options`: `{ [longName]: { short?, type?: 'boolean'|'count'|'string'|'integer'|'number', default?, required?, multiple?, choices?, description?, placeholder?, negatable? } }`
    - 支持短选项组合（`-vp`）、紧贴/等号赋值（`-p8080`、`-p=8080`、`--port=8080`）、布尔取反（`--no-color`）、`--` 参数分隔、单 `-` 与负数字面量 `-42` 位置参数
  - `positionals`: `[{ name, type?, required?, default?, multiple?, choices?, description? }]`
  - `commands`: `{ [cmd]: { description?, aliases?, options?, positionals?, strict? } }` + `requireCommand?: boolean`

```js
#!/usr/bin/env gqjs
import { Cli } from '../js/cli.js';

const cli = Cli.parse({
  name: 'mytool',
  version: '1.0.0',
  description: '示例 CLI 工具',
  options: {
    verbose: { short: 'v', type: 'count', description: '日志详细级别 (-vv)' },
    port:    { short: 'p', type: 'integer', default: 8080, description: '监听端口' },
    color:   { type: 'boolean', default: true, description: '彩色输出 (--no-color 关闭)' },
  },
  positionals: [{ name: 'target', required: true }],
});
console.log(cli.values, cli.namedPositionals);
```

---

## 2. 脚本与磁盘 ES Module (`Script` / `import.meta`)

### 2.0 磁盘相对 ES Module、Shebang 与 `import.meta`

- **Shebang (`#!/usr/bin/env gqjs`)**：依托 `quickjs-ng` 原生 ES2023 Hashbang 语法跳过首行 `#!...`，完整保留 1-based 行号与堆栈列偏移（同时支持 `gqjs run`、内核直跑 `./script.js` 与 `gqjs compile`）。
- **磁盘相对 / 绝对 `import` 与多架构原生 `.so` 模块**：在磁盘脚本中可直接使用静态 `import { foo } from './helper.js'`、动态 `await import('./helper')`，或导入 Python SOABI 风格多架构原生 `.so` 扩展（`import addon, { fn } from './addon'` / `'./addon.so'`，或配置 `GQJS_MODULE_PATH` 后 `import addon from 'addon'` / `'pkg/sub'`）：
  - 优先查找已通过 `Script.load()` 注册的虚拟模块与 C 宿主预加载的原生模块；
  - 磁盘无后缀模块依次尝试精确路径、`.js`、`.mjs`、`.<SOABI>.so`、`.so` 与目录 `/index.{js,mjs,<SOABI>.so,so}`；显式 `.so` 导入优先匹配 `<stem>.<SOABI>.so` 再回退 `<stem>.so`，并全部经 `realpath` 规范化确保 ESM 单例语义；
  - 原生 `.so` 模块在 `gqjs` CLI 中默认开启，在嵌入式 `GumQuickVm` 中默认关闭（可按需由宿主开启白名单或显式预加载）。
- **`import.meta`**：所有 ES Module 均自动注入：
  - `import.meta.url: string`（如 `'file:///path/to/app.js'`）
  - `import.meta.dirname: string`（如 `'/path/to'`）

### 2.1 `Script` 静态属性与方法

| 成员 | 模式 | 签名 | 说明 |
| :--- | :---: | :--- | :--- |
| `Script.runtime` | `[sync]` | `string` | 恒为 `'QJS'` |
| `Script.version` | `[sync]` | `string` | GumQJS 版本号（如 `'0.2.0'`） |
| `Script.soabi` | `[sync]` | `string` | 原生模块 SOABI 标签（如 `'gqjs-abi1-x86_64-linux-gnu'`） |
| `Script.extSuffix` | `[sync]` | `string` | 原生模块多架构后缀（如 `'.gqjs-abi1-x86_64-linux-gnu.so'`） |
| `Script.evaluate(name, source)` | `[sync]` | `(string, string) => any` | 以严格全局模式即时编译并执行一段 JS，返回末表达式值；语法错时抛含文件名与行号的错误 |
| `Script.load(name, source)` | **`[async]`** | `(string, string) => Promise<ModuleNamespace>` | 动态注册并加载一个 ES Module（支持 `export` 与顶层 `await`），随后其他模块也可 `import(name)`；同名重复加载会抛错 |
| `Script.nextTick(cb, ...args)` | `[callback]` | `(Function, ...any) => void` | 投递下一次 tick 回调 |
| `Script.pin()` / `Script.unpin()` | `[sync]` | `() => void` | 手动增减活跃保活计数以保持事件循环存活/允许退出（**必须成对调用**，未 pin 时调用 `unpin()` 会抛错） |

> **提示**：监听对象垃圾回收请使用 QuickJS-NG 原生 ES2021 `FinalizationRegistry` 与 `WeakRef`。

```js
// 动态加载 ES Module
const mod = await Script.load('/virtual/math.js', `
  export const PI2 = Math.PI * 2;
  export function circleArea(r) { return Math.PI * r * r; }
`);
console.log(mod.circleArea(3));

// 使用原生 ES2021 FinalizationRegistry 监听对象回收
const reg = new FinalizationRegistry(tag => console.log(`${tag} 已被回收`));
let obj = { tag: 'temp' };
reg.register(obj, 'temp');
obj = null;
gc();
```

---

## 3. 进程、OS 组件、系统、路径、Base64 与 Crypto

所有基础系统能力按功能域拆分为独立顶层命名空间（已彻底移除旧的 `GLib` 全局对象），所有查询统一采用方法调用风格。

### 3.1 进程、环境变量、工作目录与退出 (`Process`)

| 方法 | 模式 | 返回类型 | 说明 |
| :--- | :---: | :--- | :--- |
| `Process.getPid()` / `Process.getTid()` | `[sync]` | `number` | 当前进程 PID / 线程 OS TID |
| `Process.getCwd()` / `Process.chdir(path)` | `[sync]` | `string` / `void` | 获取 / 切换当前工作目录（多线程宿主慎用 `chdir`） |
| `Process.getName()` / `Process.setName(name)` | `[sync]` | `string \| null` / `void` | 获取 / 设置进程程序名 |
| `Process.getenv(name)` | `[sync]` | `string \| null` | 读取环境变量 |
| `Process.setenv(name, value, overwrite = true)` | `[sync]` | `boolean` | 设置环境变量（多线程宿主慎用） |
| `Process.unsetenv(name)` | `[sync]` | `void` | 删除环境变量 |
| `Process.listenv()` | `[sync]` | `string[]` | 列出所有环境变量名 |
| `Process.getArgs()` | `[sync]` | `string[]` | 获取传给脚本的命令行参数数组（`gqjs script.js ...` 或宿主 `gum_quick_vm_set_args` 注入） |
| `Process.getScriptPath()` | `[sync]` | `string \| null` | 获取当前运行脚本的绝对路径（`eval` 模式返回 `null`） |
| `Process.exit(code?)` | `[sync]` | `never` | **宿主安全退出**：设置退出码（省略则保留当前 `exitCode`，默认 `0`）、立即以不可捕获异常中止当前 VM 并退出事件循环（**永不调用 libc `exit()`**，不会触发错误回调） |
| `Process.setExitCode(code)` / `Process.getExitCode()` | `[sync]` | `void` / `number` | 设置/读取退出码但不立即中断执行（正常结束后作为退出码返回） |
| `Process.getStdin()` / `getStdout()` / `getStderr()` | `[sync]` | `InputStream` / `OutputStream` | 延迟缓存的标准输入/输出/错误异步流（Unix 平台为 `Os.Unix.InputStream` / `OutputStream`，`autoClose: false`，绝不误关 fd 0/1/2） |

### 3.1.1 Unix 操作系统组件 (`Os.Unix`) 与独立 `gumqjs/systemd.js`

参照 Rust `std::os::unix` 的分层原则，Unix/POSIX 专属能力统一收口在 `Os.Unix` 命名空间下（不污染通用 `Process` / `File` / `Stream`）：

| 方法 / 类 | 模式 | 返回类型 | 说明 |
| :--- | :---: | :--- | :--- |
| `Os.Unix.getUid()` / `getEuid()` / `getGid()` / `getEgid()` | `[sync]` | `number` | 当前进程真实/有效 UID 与 GID |
| `Os.Unix.isTty(fd)` | `[sync]` | `boolean` | 检测文件描述符（如 `0`/`1`/`2`）是否连接交互终端（`isatty(fd) !== 0`） |
| `Os.Unix.mmap(path)` | `[sync]` | `ArrayBuffer` | Unix 零拷贝映射（`open(O_RDONLY \| O_CLOEXEC \| O_NONBLOCK)` + `MAP_PRIVATE` COW；非普通文件如目录/FIFO/设备分别报 `EISDIR`/`EINVAL`，不阻塞；只读文件与运行中二进制均可零拷贝映射且不触发 `IN_CLOSE_WRITE`/`ETXTBSY`，0 字节返回空 `ArrayBuffer`） |
| `Os.Unix.onSignal(sig, callback)` | `[callback]` | `SignalWatcher` | 监听 Unix 信号，`sig` 支持名称（`'SIGHUP'`/`'SIGINT'`/`'SIGTERM'`/`'SIGUSR1'`/`'SIGUSR2'`/`'SIGWINCH'`）或正整数信号编号；返回 `{ isCancelled, cancel() }` 句柄 |
| `Os.Unix.Socket.listen(opts)` / `connect(opts)` / `bind(opts)` | `[async]` | `SocketListener` / `SocketConnection` / `DatagramSocket` | Unix 域流式监听/连接与数据报绑定（`opts`: `{ path?, type?: 'path'\|'abstract'\|'abstract-padded'\|'anonymous', backlog?, tls?, reuseAddress?, signal?, timeout? }`） |
| `Os.Unix.Socket.type(fd)` / `localAddress(fd)` / `peerAddress(fd)` | `[sync]` | `string \| null` / `{ ip, port } \| { path } \| null` | 基于已打开 Unix 套接字描述符探测协议类型（`'tcp'`/`'udp'`/`'tcp6'`/`'udp6'`/`'unix:stream'`/`'unix:dgram'`）与本地/对端地址 |
| `new Os.Unix.InputStream(fd, options?)` / `OutputStream(fd, options?)` | `[sync]` 构造 / `[async]` I/O | `InputStream` / `OutputStream` | 将任意已打开的 Unix 文件描述符（管道、串口、socket 等）包装为异步流；`options` 可省略或传 `{ autoClose?: boolean }`（默认 `false`） |

**`Os.Unix.onSignal` 退订、保活与 CLI 信号语义**：
- 活跃期间自动保活事件循环；
- 调用 `watcher.cancel()`（幂等，支持在回调内部重入调用）或回调**严格返回 `false`** 即可取消监听；
- 在 `gqjs` CLI 中采用与 Node.js 一致的信号语义：当脚本注册了活跃的 `'SIGINT'` 或 `'SIGTERM'` 监听器时，信号将交给 JS 回调处理（可完成异步清理后自行调用 `Process.exit(code)`）；若无活跃监听器（或所有监听器取消后），`gqjs` 执行默认优雅中断退出。

```js
const sig = Os.Unix.onSignal('SIGUSR1', () => {
  console.log('收到 SIGUSR1，重新加载配置');
  return false; // 自动取消监听
});
// 也可显式取消：sig.cancel();
```

**systemd 通知模块（独立可选 `gumqjs/systemd.js`）**：
- `import { sdNotify } from 'gumqjs/systemd.js'`（纯 JS 基于 `DatagramSocket` 实现，不占用 C 核心）：
- `[async]` `await sdNotify(state, options?): Promise<boolean>` — 向 `$NOTIFY_SOCKET`（支持 `/path` 与 `@abstract`）发送 systemd 状态（如 `'READY=1'`）；未设置该环境变量时返回 `false`。

### 3.2 宿主机信息、硬件与高精度时钟 (`System`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `System.getHostName()` / `getUserName()` / `getRealName()` | `string` | 主机名、登录用户名、真实姓名 |
| `System.getCpuCount()` | `number` | 在线 CPU 核数 |
| `System.getOsInfo(key)` | `string \| null` | 读取 `/etc/os-release` 字段（如 `'ID'`、`'PRETTY_NAME'`） |
| `System.which(name)` | `string \| null` | 在 `$PATH` 中查找可执行文件绝对路径 |
| `System.getMonotonicTime()` | `number` | 单调时钟微秒数（适合耗时统计） |
| `System.getRealTime()` | `number` | Unix 纪元至今微秒数 |
| `System.formatSize(bytes)` | `string` | 人类可读容量（SI 1000 进制，如 `'1.5 MB'`） |

### 3.3 路径操作与标准/XDG 目录 (`Path`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `Path.join(...parts)` | `string` | 使用平台路径分隔符拼接路径 |
| `Path.basename(path)` / `Path.dirname(path)` | `string` | 提取文件名 / 父目录 |
| `Path.isAbsolute(path)` | `boolean` | 判断是否为绝对路径 |
| `Path.canonicalize(path, relativeTo = null)` | `string` | 词法规范化路径（消除 `..`/`.`；**`relativeTo` 若非 `null` 必须为绝对路径**） |
| `Path.getHomeDir()` / `Path.getTmpDir()` | `string` | 用户主目录 / 临时目录 |
| `Path.getUserConfigDir()` / `getUserDataDir()` / `getUserCacheDir()` / `getUserRuntimeDir()` | `string` | XDG 用户级目录 |
| `Path.getSystemConfigDirs()` / `getSystemDataDirs()` | `string[]` | XDG 系统级目录列表 |

### 3.4 编解码与加密随机数 (`Base64` / `Crypto`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `Base64.encode(data)` | `string` | 对 `string` / `ArrayBuffer` / `TypedArray` / `number[]` 做 Base64 编码 |
| `Base64.decode(text)` | `ArrayBuffer` | 严格按 RFC 4648（允许 ASCII 空白与可选尾部 `=` 填充）解码 Base64 为 `ArrayBuffer`，非法字符或错位填充抛错 |
| `Crypto.randomUUID()` | `string` | 生成随机 UUIDv4 字符串 |
| `Crypto.randomBytes(size)` | `Uint8Array` | 通过平台 CSPRNG（Windows `BCryptGenRandom`、Apple/BSD `arc4random_buf`、Linux `getrandom()` 回退 `/dev/urandom`）生成密码学安全随机字节 |
| `Crypto.getRandomValues(typedArray)` | `TypedArray` | 原地填充整数 `TypedArray` 的 CSPRNG 随机字节（单次上限 65536 字节，超限抛 `RangeError`） |
| `Crypto.hash(type, data)` | `string` | 一步计算摘要（等同 `Checksum.compute(type, data)`） |
| `Crypto.hmac(type, key, data)` | `string` | 基于 GLib `GHmac` 一步计算 HMAC 十六进制摘要（`key`/`data` 均支持字符串或二进制） |

---

## 4. INI 配置文件、轻量 XML 与通用 `Variant` (`KeyFile` / `Xml` / `Variant`)

### 4.1 INI 配置文件 (`KeyFile`)

直接挂在 `globalThis.KeyFile`，用于读写 INI / `.desktop` / systemd unit 风格配置文件（保留注释）；除 `kf.save(path)` 为 **`[async]`** 外，其余方法均为 **`[sync]`**：

- **构造与加载/导出**：
  - `[sync]` `new KeyFile()`
  - `[sync]` `kf.loadFromFile(path, options?): KeyFile` / `kf.loadFromData(text, options?): KeyFile`（返回 `this`；默认保留注释与多语言翻译，支持 `{ keepComments?: boolean, keepTranslations?: boolean }`）
  - `[sync]` `kf.toData(): string`（序列化为 INI 文本）
  - `[sync]` `kf.saveSync(path): void`（同步写盘）
  - **`[async]`** `kf.save(path, options?: { makeBackup?, private?, signal?, timeout? }): Promise<void>`（异步原子替换写盘，需 `await`）
- **结构检查、格式与删除**：
  - `kf.getStartGroup(): string | null` / `kf.getGroups(): string[]` / `kf.getKeys(group): string[]`
  - `kf.hasGroup(group): boolean` / `kf.hasKey(group, key): boolean`
  - `kf.removeGroup(group): void` / `kf.removeKey(group, key): void` / `kf.removeComment(group = null, key = null): KeyFile`
  - `kf.setListSeparator(sep: string): KeyFile`（设置列表分隔符，须为单字节 ASCII 字符，默认 `';'`）
- **读取（支持可选 `defaultValue`，找不到键或组时返回默认值而非抛错；格式错误仍抛 `INVALID_VALUE`）**：
  - `kf.getValue(group, key, defaultValue?)`（原始未转义值）
  - `kf.getString(group, key, defaultValue?)` / `kf.getLocaleString(group, key, locale = null, defaultValue?)`（读取 `.desktop` 等多语言键）
  - `kf.getInteger(group, key, defaultValue?)`（64 位整数，返回 JS `number`；超出安全整数范围 $\pm(2^{53}-1)$ 请使用 `getString` + `BigInt` 保持精度）
  - `kf.getDouble(group, key, defaultValue?)` / `kf.getBoolean(group, key, defaultValue?)`
  - `kf.getStringList` / `getIntegerList` / `getDoubleList` / `getBooleanList(group, key, defaultValue?)`
  - `kf.getComment(group = null, key = null): string | null`
- **写入（全部返回 `this` 支持链式调用）**：
  - `kf.setValue` / `setString` / `setLocaleString(group, key, locale, value)` / `setInteger` / `setDouble` / `setBoolean`
  - `kf.setStringList` / `setIntegerList` / `setDoubleList` / `setBooleanList(group, key, value)`
  - `kf.setComment(group, key, comment)`（`group`/`key` 可传 `null` 写顶部/组注释）

```js
const kf = new KeyFile();
kf.setString('display', 'theme', 'dark')
  .setInteger('display', 'brightness', 80)
  .setStringList('audio', 'outputs', ['hdmi', 'speaker'])
  .setComment('display', 'brightness', '0..100');
await kf.save('/tmp/app.ini');

const loaded = new KeyFile().loadFromFile('/tmp/app.ini');
console.log(loaded.getInteger('display', 'brightness', 50)); // 80
console.log(loaded.getString('display', 'missing', 'fallback')); // 'fallback'
```

### 4.2 轻量 XML 解析与序列化 (`Xml`) `[sync]`

直接挂在 `globalThis.Xml`，基于 GLib `GMarkup` 纯 C 实现（**零新增外部依赖，天然免疫 XXE 实体扩展**），适用于 D-Bus Introspection XML、polkit/fontconfig/XDG/设备配置文件与规整 UTF-8 XML 数据交换。

> **能力边界**：`GMarkup` 是 UTF-8 轻量 XML 子集，支持标准预定义实体（`&amp;`/`&lt;`/`&gt;`/`&quot;`/`&apos;` 及数字字符引用 `&#...;`/`&#x...;`）、CDATA、注释与处理指令透传；不支持 DTD 自定义实体、XPath/XSLT 与非 UTF-8 编码。

节点统一采用普通 JS 对象结构（可直接 `console.log`、解构或手写字面量传入 `Xml.stringify`）：

```ts
interface XmlElement {
  name: string;
  attributes: Record<string, string>;
  children: Array<XmlElement | string>;
}
```

- **解析与流式事件**：
  - `Xml.parse(text: string, options?): XmlElement` — 解析完整 UTF-8 XML 文档并返回根元素（禁止多根元素、重复属性、空文档与嵌入 NUL；相邻文本与实体自动合并为单个字符串）。
  - `Xml.parseFile(path: string, options?): XmlElement` — 直接从磁盘读取并解析 UTF-8 XML 文件。
  - `Xml.parseStream(text: string, handlers, options?): void` — SAX 风格流式解析。`handlers` 支持可选回调 `startElement(name, attrs)`、`endElement(name)`、`text(content)`、`passthrough(raw)`（接收注释、`<?...?>` 处理指令与未展开的 CDATA）；任意回调中 `throw` 都会立即中止解析并原样透传该 JS 异常。
  - `options`（可选，三者通用）：
    - `preserveWhitespace?: boolean`（默认 `false`：跳过仅由空白组成的缩进节点，保留非空白文本与混合内容的原始空格）
    - `treatCdataAsText?: boolean`（默认 `true`：将 `<![CDATA[...]]>` 解包并入文本；设为 `false` 时交由 `passthrough`）
    - `ignoreQualified?: boolean`（默认 `false`：设为 `true` 时忽略带 `ns:` 前缀的标签和属性）
    - `maxDepth?: number`（默认 `256`，上限 `4096`）
- **序列化与转义**：
  - `Xml.stringify(node: XmlElement, options?): string` — 将元素树序列化为 XML 字符串（自动校验合法标签/属性名、转义文本与属性中的特殊字符及换行/制表符、并防止循环引用）。
    - `options.indent?: number | string`（默认紧凑不缩进；传 `2` 或 `'\t'` 启用缩进，且仅对纯元素容器换行缩进，不破坏叶文本与混合内容）
    - `options.declaration?: boolean`（默认 `false`；设为 `true` 在顶部输出 `<?xml version="1.0" encoding="UTF-8"?>`）
    - `options.selfClosing?: boolean`（默认 `true`：空元素输出 `<tag/>`，设为 `false` 输出 `<tag></tag>`）
    - `options.maxDepth?: number`（默认 `256`）
  - `Xml.escape(text: string): string` — 转义 `& < > " '` 为 XML 实体（基于 `g_markup_escape_text`）。
- **树查询辅助**：
  - `Xml.find(node: XmlElement, name: string): XmlElement | null` — 返回第一个标签名为 `name` 的直接子元素。
  - `Xml.findAll(node: XmlElement, name?: string): XmlElement[]` — 返回匹配的直接子元素数组（省略 `name` 时返回全部直接子元素对象，自动过滤文本节点）。
  - `Xml.textOf(node: XmlElement | string, options?: { maxDepth?: number }): string` — 递归提取节点及其后代拼接后的纯文本内容（默认 `maxDepth: 256`，上限 `4096`）。

```js
// 解析 D-Bus Introspection XML
const doc = Xml.parse(
  '<node name="/org/demo"><interface name="org.demo.Echo"><method name="Ping"/></interface></node>'
);
const iface = Xml.find(doc, 'interface');
console.log(iface.attributes.name, Xml.findAll(iface, 'method').map(m => m.attributes.name));

// 生成格式化配置 XML
const out = Xml.stringify({
  name: 'config',
  attributes: { version: 1 },
  children: [
    { name: 'host', children: ['127.0.0.1'] },
    { name: 'port', children: [8080] },
    { name: 'tls', attributes: { enabled: true } },
  ],
}, { indent: 2, declaration: true });
```

### 4.3 通用类型化数据容器 (`Variant`，封装 GLib `GVariant`) `[sync]`

直接挂在 `globalThis.Variant`，面向整个 GLib/GIO 生态（D-Bus `Properties.Set`/`a{sv}`、C/C++ 宿主互操作 `gum_quick_call_parse_args("G", ...)`、`GVariant` 二进制/文本序列化与容器按子项拆分），实例内部直接托管不可变 `GVariant *`，构造即完成类型校验：

- **构造与工厂**：
  - `new Variant(type: string, value: any): Variant` — 按明确单完整 `GVariantType`（如 `'u'`、`'y'`、`'q'`、`'t'`、`'o'`、`'g'`、`'as'`、`'a{sv}'`、`'(su)'`、`'{su}'`、`'ms'`、`'v'`）即时编码并校验（支持 ES6 继承）。
  - `Variant.from(value: any): Variant` — 从任意非空 JS 值自动推断构造 `Variant`（若本身已是 `Variant` 则零拷贝保真原类型）。
  - `Variant.fromBytes(type: string, bytes: ArrayBuffer | TypedArray | DataView): Variant` — 从 `GVariant` 二进制字节安全反序列化并做正规化校验。
  - `Variant.parse(type: string | null, text: string): Variant` — 解析 GLib `GVariant` 文本格式（`type` 为 `null` 时自动推断类型，语法错误带 `err.code === 'PARSE'`）。
- **只读属性、拆包与容器拆分**：
  - `v.type: string` — GLib 类型签名（如 `'u'`、`'a{sv}'`、`'(su)'`）。
  - `v.isContainer: boolean` / `v.length: number` — 是否为容器及直接子项数量（标量 `length === 0`）。
  - `v.unpack(): any` — 递归解包为原生 JS 值（等价于 C 层 `gum_quick_variant_to_js`）。
  - `v.getChild(index: number): Variant` / `v.children(): Variant[]` / `for (const child of v)` — 保留精确类型的容器子项拆分（适用于元组、数组、字典项、`'v'` 拆箱与 `'m*'`）。
  - `v.lookup(key: string): Variant | null` — 针对 `a{s*}` / `a{sv}` 字典按字符串键查找子项（`a{sv}` 遵循 GLib `g_variant_lookup_value` 自动拆开外层 `'v'` 返回内层精确类型 `Variant`）。
  - `v.equals(other): boolean` — 严格按类型 + 值比较（`new Variant('u', 1).equals(new Variant('i', 1)) === false`）。
  - `v.toString(typeAnnotate = true): string` — GLib 标准可读打印格式（如 `'uint32 80'`）。
  - `v.toBytes(): ArrayBuffer` — `GVariant` 原生二进制序列化。
- **跨边界零拷贝直通**：传给 `DBusConnection.call`/`emitSignal`、C 宿主 `gum_quick_call_parse_args("G", ...)` 或 `gum_quick_vm_eval`/`call` 返回值时直接复用底层 `GVariant *`；在目标为 `'v'` 的位置自动装箱，目标为具体签名且类型一致时零重编码直通，类型不符时报错。

```js
const dict = new Variant('a{sv}', {
  brightness: new Variant('u', 80),
  dns: new Variant('as', ['1.1.1.1', '8.8.8.8']),
});
console.log(dict.lookup('brightness').type); // 'u'
console.log(dict.unpack());                  // { brightness: 80, dns: ['1.1.1.1', '8.8.8.8'] }
const restored = Variant.fromBytes('a{sv}', dict.toBytes());
console.log(restored.equals(dict));          // true
```

---

## 5. 子进程管理 (`Subprocess`)

不可直接 `new Subprocess()`，请使用静态方法 `exec`（**`[async]`**）或 `spawn`（`[sync]` 启动 + **`[async]`** `wait()` 与管道流）：

- **`[async]`** `Subprocess.exec(argv: string[], options?): Promise<{ status: number, stdout: string | ArrayBuffer, stderr: string | ArrayBuffer }>`
  - 启动子进程并异步收集全部 `stdout`/`stderr`（默认 UTF-8 字符串；`options.encoding: 'binary'` 时返回原始 `ArrayBuffer`）；`status` 为退出码（若被信号终止则为 `128 + signum`）。
  - `options`（可选）：
    - `cwd?: string` — 子进程工作目录
    - `env?: Record<string, string | null>` — 覆盖环境变量（值为 `null`/`undefined` 表示取消该变量）
    - `clearEnv?: boolean` — 设为 `true` 时先清空继承环境再应用 `env`
    - `stdin?: string | ArrayBuffer | ArrayBufferView` — 一次性写入子进程标准输入并关闭 stdin 管道
    - `encoding?: 'utf8' | 'binary'` — 输出解码方式（默认 `'utf8'`）
    - `signal?: AbortSignal` / `timeout?: number` — 单次取消或超时（毫秒）
- `[sync]` `Subprocess.spawn(argv: string[], options?): Subprocess`
  - 同步启动子进程，返回 `Subprocess` 实例：
    - `options`（可选）：`cwd`、`env`、`clearEnv`、以及标准 I/O 重定向：
      - `stdin?: 'null' | 'inherit' | 'pipe'`（默认 `'null'`）
      - `stdout?: 'inherit' | 'pipe' | 'null'`（默认 `'inherit'`）
      - `stderr?: 'inherit' | 'pipe' | 'null' | 'merge'`（默认 `'inherit'`；`'merge'` 将 stderr 合并至 stdout）
    - `[sync]` `proc.pid: string | null` — 只读属性，子进程 PID 字符串（退出后为 `null`）
    - `[sync]` `proc.stdin: OutputStream | null` — 仅 `stdin: 'pipe'` 时非 `null`（异步 `.write`/`.writeAll`/`.close`）
    - `[sync]` `proc.stdout: InputStream | null` — 仅 `stdout: 'pipe'` 时非 `null`（异步 `.read`/`.readAll`/`.close`）
    - `[sync]` `proc.stderr: InputStream | null` — 仅 `stderr: 'pipe'` 时非 `null`
    - **`[async]`** `proc.wait(options?: { signal?, timeout? }): Promise<number>` — 异步等待退出并返回退出码
    - `[sync]` `proc.sendSignal(signum: number): void` — 向子进程发送信号（如 `15` `SIGTERM`）
    - `[sync]` `proc.forceExit(): void` — 立即强杀子进程（`SIGKILL`）
- **Shell 命令行辅助 `[sync]`**：
  - `[sync]` `Subprocess.shellQuote(raw: string): string` — POSIX Shell 安全单引号转义
  - `[sync]` `Subprocess.parseArgv(cmd: string): string[]` — 按 POSIX Shell 语法拆分命令行为参数数组

```js
// 1. 一次性执行命令（指定 cwd、env 与 stdin 输入）
const { status, stdout } = await Subprocess.exec(['tr', 'a-z', 'A-Z'], {
  cwd: '/tmp',
  env: { LANG: 'C' },
  stdin: 'hello subprocess\n',
});
console.log(`exit=${status}:`, stdout.trim()); // HELLO SUBPROCESS

// 2. 双向管道流式交互（Subprocess.spawn + TextEncoder/TextDecoder）
const proc = Subprocess.spawn(['cat'], { stdin: 'pipe', stdout: 'pipe' });
await proc.stdin.writeAll(new TextEncoder().encode('stream ok\n'));
await proc.stdin.close();
const reply = new TextDecoder().decode(await proc.stdout.read(256));
console.log(reply.trim(), 'exit=', await proc.wait());
```

---

## 6. 哈希校验 (`Checksum`) `[sync]`

支持算法：`'sha256'`、`'sha384'`、`'sha512'`、`'sha1'`、`'md5'`。

- **一步计算**：`Checksum.compute(type, data): string`（别名 `Crypto.hash(type, data)`） — `data` 支持 `string` / `ArrayBuffer` / `TypedArray` / `number[]`，返回小写十六进制摘要。
- **增量流式计算**：
  - `new Checksum(type)`
  - `cs.update(data): Checksum` — 追加数据块，返回 `this`（一旦调用 `getString`/`getDigest` 后再调用会抛 `Error('checksum is closed')`）
  - `cs.copy(): Checksum` — 克隆当前哈希状态
  - `cs.peekString(): string` / `cs.peekDigest(): ArrayBuffer` — **无损**读取当前摘要（可继续 `update()`）
  - `cs.getString(): string` / `cs.getDigest(): ArrayBuffer` — 读取最终摘要并关闭实例

```js
console.log(Checksum.compute('sha256', 'hello'));

const cs = new Checksum('sha256');
cs.update('part-1').update(new Uint8Array([1, 2, 3]));
console.log('中间态:', cs.peekString());
cs.update('part-2');
console.log('最终摘要:', cs.getString());
```

---

## 7. 文件、文件系统与热监控

### 7.1 `File`（一次性静态读写 + 流式文件句柄）

> 除 `File.readContents()`、`File.replaceContents()`、`File.openRead()` 与 `File.openWrite()` 为 **`[async]`** 外，其余 `File` 静态方法与 `new File()` 流式句柄方法均为 **`[sync]`**。

- **静态常量**：`File.SEEK_SET`、`File.SEEK_CUR`、`File.SEEK_END`
- **静态方法**：
  - `[sync]` `File.readAllBytes(path): ArrayBuffer`（零拷贝封装）
  - `[sync]` `File.readAllText(path): string`（RFC 3629 严格 UTF-8 校验，允许 `/proc/<pid>/cmdline` 等含嵌入式 `\0` 的文本）
  - **`[async]`** `File.readContents(path, options?): Promise<ArrayBuffer | string>`（异步整文件读取，类似 Node.js `fs.promises.readFile`：省略或 `'binary'` 返回 `ArrayBuffer`，传 `'utf8'` 或 `{ encoding: 'utf8', signal?, timeout? }` 返回 UTF-8 字符串）
  - `[sync]` `File.writeAllBytes(path, bytes): void`（原子写，`bytes` 须为二进制类型，不接受 `string`）
  - `[sync]` `File.writeAllText(path, text): void`（原子写完整 UTF-8 文本，保留嵌入式 `\0`）
  - **`[async]`** `File.replaceContents(path, data, options?: { makeBackup?, private?, signal?, timeout? }): Promise<void>`（异步原子替换写，需 `await`，`data` 支持字符串或二进制；`private: true` 设 `G_FILE_CREATE_PRIVATE` 仅当前用户可读，`makeBackup: true` 生成 `~` 备份）
  - **`[async]`** `File.openRead(path, options?: { signal?, timeout? }): Promise<InputStream>`（基于 GIO `g_file_read_async` 打开标准跨平台异步输入流，适合大文件非阻塞分块读取）
  - **`[async]`** `File.openWrite(path, options?: { append?, makeBackup?, private?, signal?, timeout? }): Promise<OutputStream>`（基于 GIO `g_file_replace_async` / `g_file_append_to_async` 打开标准跨平台异步输出流，`append: true` 追加写入且不可与 `makeBackup: true` 同用；默认替换写入使用 `G_FILE_CREATE_REPLACE_DESTINATION` 并支持 `makeBackup`/`private`）
- **流式句柄 `new File(path, mode)` `[sync]`**（封装 C `fopen`，如 `'r'`, `'w'`, `'a+'`, `'rb'`）：
  - `f.tell(): number` / `f.seek(offset, whence = File.SEEK_SET): number`
  - `f.readBytes(n?): ArrayBuffer` / `f.readText(n?): string`（省略 `n` 读至文件尾）
  - `f.readLine(): string`（保留行尾 `\n`，EOF 返回 `''`）
  - `f.write(data): void`（支持字符串或二进制）
  - `f.flush(): void` / `f.close(): void`（注意：`close()` 不可重复调用）

```js
await File.replaceContents('/tmp/demo.txt', 'line1\nline2\n');
const f = new File('/tmp/demo.txt', 'r');
try {
  console.log('第一行:', f.readLine().trim());
  console.log('剩余文本:', f.readText().trim());
} finally {
  f.close();
}
```

### 7.2 文件系统操作 (`Fs` 与 `Fs.Dir`) `[sync]`

参照 Rust `std::fs` 与 `std::fs::File` 的职责边界，`Fs` 独立负责目录、元数据、链接、权限与监听：

| 方法 | 说明 |
| :--- | :--- |
| `Fs.listDir(path): string[]` | 列出目录下所有条目名（不含 `.` 和 `..`） |
| `Fs.openDir(path): Fs.Dir` | 打开目录流迭代器（等同 `new Fs.Dir(path)` / `Fs.Dir.open(path)`） |
| `Fs.mkdir(path, mode = 0o755)` | 递归创建目录（类似 `mkdir -p`，已存在不报错） |
| `Fs.mkdtemp(tmpl = null): string` | 在系统临时目录创建唯一目录（如 `'app-XXXXXX'`） |
| `Fs.rmdir(path)` / `Fs.unlink(path)` / `Fs.remove(path)` | 删除空目录 / 删除文件 / 删除文件或空目录 |
| `Fs.rename(oldPath, newPath)` / `Fs.copyFile(src, dst, overwrite = true)` | 重命名 / 复制文件 |
| `Fs.chmod(path, mode)` | 修改文件或目录权限（切换工作目录请用 `Process.chdir(path)`） |
| `Fs.symlink(target, linkPath)` / `Fs.readLink(path): string` | 创建符号链接 / 读取符号链接目标 |
| `Fs.exists(path)` / `isFile(path)` / `isDir(path)` / `isSymlink(path)` / `isExecutable(path)` | 布尔路径探测（`exists` 跟随软链） |
| `Fs.stat(path, followSymlinks = true)` | 返回 `{ size, mode, uid, gid, nlink, isFile, isDir, isSymlink, isChar, isBlock, isFifo, isSocket, atime, mtime, ctime }` |
| `Fs.statfs(path)` | 基于 GIO `g_file_query_filesystem_info` 查询挂载点容量与属性，返回 `{ total, free, used, type, readonly }` |

**目录迭代器 `Fs.Dir`**：
- `Fs.openDir(path)`、`new Fs.Dir(path)` 或 `Fs.Dir.open(path)`
- `dir.readName(): string | null`、`dir.rewind(): void`、`dir.close(): void`（幂等）
- 实现 `[Symbol.iterator]()`，可直接 `for (const name of dir)` 遍历（建议 `try ... finally { dir.close(); }`）。

### 7.3 异步文件监控 (`Fs.watch`) `[callback]`

- `const mon = Fs.watch(path, (eventName, changedPath, otherPath) => { ... }, options?)`
  - `eventName` 取值：`'changed'`, `'changes-done-hint'`, `'deleted'`, `'created'`, `'attribute-changed'`, `'pre-unmount'`, `'unmounted'`, `'moved'`, `'renamed'`, `'moved-in'`, `'moved-out'`, `'unknown'`。
  - `options`（可选）：`{ watchMoves?: boolean (默认 true), watchHardLinks?: boolean, watchMounts?: boolean, rateLimit?: number (毫秒) }`。
  - 活跃期间自动保活事件循环；用完调用 `mon.cancel()`（幂等），支持 `mon.setRateLimit(ms)` 动态调节限流，可用 `mon.isCancelled` 查询状态。

```js
const mon = Fs.watch('/tmp/conf.d', (ev, p) => {
  console.log(`[inotify] ${ev}: ${p}`);
  if (ev === 'changes-done-hint') mon.cancel();
});
```

---

## 8. 异步流 (`Stream`) `[async]`

所有读写与关闭方法均为 **`[async]`** 并返回 `Promise`（需 `await`）：

- **`IOStream`**（抽象基类，如 `SocketConnection` 继承自此类）：
  - `[sync]` `io.input: InputStream`（只读）
  - `[sync]` `io.output: OutputStream`（只读）
  - **`[async]`** `io.close(): Promise<boolean>`（取消并等待读写空闲后关闭双工流）
- **`InputStream`**（抽象基类）：
  - **`[async]`** `input.read(size: number, options?: { signal?, timeout? }): Promise<ArrayBuffer>` — 最多读取 `size` 字节；对端干净 EOF 时返回长度为 `0` 的 `ArrayBuffer`
  - **`[async]`** `input.readAll(size: number, options?: { signal?, timeout? }): Promise<ArrayBuffer>` — 精确读取 `size` 字节；若提前 EOF、出错或超时取消，拒绝错误上附带 **`err.partialData`**（`ArrayBuffer`）
  - **`[async]`** `input.close(): Promise<boolean>`
- **`OutputStream`**（抽象基类）：
  - **`[async]`** `output.write(bytes, options?: { signal?, timeout? }): Promise<number>` — 写入部分或全部二进制数据（`ArrayBuffer`/`TypedArray`/`number[]`，**不接受 `string`**），返回实际写入字节数
  - **`[async]`** `output.writeAll(bytes, options?: { signal?, timeout? }): Promise<number>` — 完整写入全部字节；失败或取消时拒绝错误上附带 **`err.partialSize`**
  - **`[async]`** `output.close(): Promise<boolean>`
- **Unix fd 子类**（见第 3.1.1 节 `Os.Unix.InputStream(fd, options?)` & `Os.Unix.OutputStream(fd, options?)`）：继承自 `InputStream` / `OutputStream`，将任意已打开的 Unix 文件描述符包装为异步流。

---

## 9. 网络套接字 (`Socket` / `DatagramSocket`)

- `[sync]` `Socket.tlsSupported: boolean` — 查询当前系统 GIO TLS 后端（如 `glib-networking`）是否可用（`libgumqjs` 本身零 OpenSSL 编译依赖）
- 通用 `Socket` 专注 **IPv4 / IPv6** 网络；Unix 域套接字（路径、`abstract`、`anonymous`）收口于 **`Os.Unix.Socket.{listen,connect,bind}`**，返回完全一致的 `SocketListener` / `SocketConnection` / `DatagramSocket`。

### 9.1 `Socket.listen(options?)` 与 `SocketListener` `[async]`

```js
const listener = await Socket.listen({
  family: 'ipv4',       // null(默认) | 'ipv4' | 'ipv6'
  host: '127.0.0.1',    // IP 字面量（非域名），null 则按 family 绑定通配地址
  port: 0,              // 0 表示内核自动分配端口
  backlog: 10,          // 监听队列长度
  tls: null,            // 可选 GIO TLS 服务端: { cert?|certFile?, key?|keyFile?, ca?|caFile?, authMode?: 'none'|'requested'|'required', rejectUnauthorized? }
  signal: undefined,    // 可选 AbortSignal
  timeout: undefined,   // 可选超时毫秒数
});
```

- `[sync]` `listener.port`（IP 监听时的实际端口）或 `listener.path`（经 `Os.Unix.Socket.listen()` 监听时的路径）
- **`[async]`** `await listener.accept(options?: { signal?, timeout? }): Promise<SocketConnection>`（启用 `tls` 时自动完成异步 TLS 握手；单次取消/超时不影响后续 `accept`）
- **`[async]`** `await listener.close(): Promise<void>`

### 9.2 `Socket.connect(options)` 与 `SocketConnection` `[async]`

```js
const conn = await Socket.connect({
  family: 'ipv4',       // null | 'ipv4' | 'ipv6'
  host: 'localhost',    // 主机名或 IP（默认 'localhost'）
  port: 8080,           // 目标端口
  keepAlive: false,     // 是否开启 TCP KeepAlive
  tls: false,           // boolean 或对象 { ca?|caFile?, cert?|certFile?, key?|keyFile?, serverName?, rejectUnauthorized?: true }
  signal: undefined,    // 可选 AbortSignal
  timeout: undefined,   // 可选超时毫秒数
});
```

- `SocketConnection` 继承自 `IOStream`（具备 `.input` / `.output` / `.close()`），并额外提供：
  - **`[async]`** `await conn.setNoDelay(noDelay = true): Promise<boolean>` — 开关 `TCP_NODELAY`
  - `[sync]` `conn.setKeepAlive(enabled = true)` / `conn.setTimeout(ms)`
  - `[sync]` `conn.localAddress` / `conn.peerAddress` / `conn.fd`

### 9.3 `Socket.bind(options?)` 与 `DatagramSocket` (UDP / Unix DGRAM) `[async]`

```js
const udp = await Socket.bind({
  family: 'ipv4',          // 'ipv4'(默认) | 'ipv6'
  host: '0.0.0.0',         // 绑定地址
  port: 0,                 // 0 自动分配端口
  reuseAddress: true,      // SO_REUSEADDR
  broadcast: false,        // SO_BROADCAST
  multicastLoopback: true, // IP_MULTICAST_LOOP
  multicastTtl: 1,         // [0, 255]
  signal: undefined,       // 可选 AbortSignal
  timeout: undefined,      // 可选超时毫秒数
});
// Unix 域数据报请使用：await Os.Unix.Socket.bind({ path, type?, reuseAddress?, signal?, timeout? })
```

- `[sync]` `udp.localAddress`、`udp.port`、`udp.path`、`udp.fd`
- **`[async]`** `await udp.send(data, { host, port } | { path, type? }, options?)` 或 `await udp.send(data, host, port, options?): Promise<number>`（`data` 支持 `string`/`ArrayBuffer`/`TypedArray`/`number[]`；支持 `{ signal, timeout }`）
- **`[async]`** `await udp.receive(maxSize = 65536, options?: { signal?, timeout? }): Promise<{ data: ArrayBuffer, address: { ip, port } | { path } | null }>`
- `[sync]` `udp.setBroadcast(enabled)`、`udp.setMulticastTtl(ttl)`、`udp.setMulticastLoopback(enabled)`、`udp.joinMulticastGroup(group, iface?)`、`udp.leaveMulticastGroup(group, iface?)`
- **`[async]`** `await udp.close(): Promise<void>`

### 9.4 异步 DNS 解析 (`GResolver`)

- **`[async]`** `await Socket.resolve(host: string, options?: { family?: 'ipv4' | 'ipv6' | null, signal?, timeout? }): Promise<string[]>` — 基于 GIO `GResolver` 异步正向解析主机名，返回 IP 字符串数组
- **`[async]`** `await Socket.reverseResolve(ip: string, options?: { signal?, timeout? }): Promise<string>` — 异步反向解析 IP 地址为主机名
- *(基于裸整数 `fd` 的套接字内省见第 3.1.1 节 `Os.Unix.Socket.type(fd)` / `localAddress(fd)` / `peerAddress(fd)`)*

### 9.5 TCP 回显服务实战样例

```js
const enc = s => Array.from(s, c => c.charCodeAt(0));
const dec = ab => String.fromCharCode(...new Uint8Array(ab));

const server = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
const clientTask = (async () => {
  const cli = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: server.port });
  await cli.setNoDelay(true);
  await cli.output.writeAll(enc('ping'));
  const reply = await cli.input.readAll(4);
  console.log('client got:', dec(reply)); // 'ping'
  await cli.close();
})();

const peer = await server.accept();
const req = await peer.input.readAll(4);
await peer.output.writeAll(req);
await peer.close();
await server.close();
await clientTask;
```

---

## 10. D-Bus 进程间通信 (`DBus`)

支持完整客户端调用、信号订阅/发送、服务名抢占以及同步/异步方法与属性导出。

### 10.1 获取总线连接 `[async]`

- **`[async]`** `const bus = await DBus.session(options?: { signal?, timeout? }): Promise<DBusConnection>` — 连接会话总线
- **`[async]`** `const bus = await DBus.system(options?: { signal?, timeout? }): Promise<DBusConnection>` — 连接系统总线
  *(重复调用会自动复用同一个 `DBusConnection` 包装实例；只读属性 `bus.uniqueName: string | null`、`bus.isClosed: boolean`。显式类型化 Variant 请直接使用第 4.3 节的全局 `new Variant(type, value)`。)*

### 10.2 客户端调用、信号订阅与名称监听 `[async]` / `[callback]`

- **`[async]`** `await bus.call(busName, path, iface, method, sig = null, args = null, options?: { noAutoStart?, allowInteractiveAuthorization?, signal?, timeout? }): Promise<any>`
  - 前置校验合法 D-Bus 总线名、对象路径、接口名与方法名（非法参数立即 reject，绝不挂起）；
  - `options.noAutoStart = true` 传递 `G_DBUS_CALL_FLAGS_NO_AUTO_START`（抑制自动激活）；`options.allowInteractiveAuthorization = true` 允许 polkit 交互授权；
  - 无参调用：`sig` 与 `args` 传 `null` 或省略；
  - 返回值自动解包：0 个输出参数 -> `undefined`；1 个输出参数 -> 直接返回该值；$\ge 2$ 个输出参数 -> 返回数组 `[out0, out1, ...]`；
  - 远端 D-Bus 异常自动挂载 `err.dbusName` 并剥离 `GDBus.Error:...:` 前缀。
- **`[callback]`** `const subId = bus.subscribeSignal(sender, iface, member, path, callback, options?): number`
  - 前 4 项均可传 `null` 表示通配；可选 `options`：`{ arg0?: string, matchArg0Namespace?: boolean, matchArg0Path?: boolean }`（在 dbus-daemon 侧直接按首参过滤，如按接口名过滤 `PropertiesChanged`）；
  - `callback(payload, meta)` 接收解包后的信号参数与元数据 `meta = { sender, path, iface, member }`（兼容只声明 1 参的回调）；
  - 订阅活跃期间自动保活事件循环，使用 `[sync]` `bus.unsubscribeSignal(subId): boolean` 取消。
- **`[callback]`** `const watchId = bus.watchName(name, { onAppeared?(name, owner), onVanished?(name), autoStart? }): number`
  - 基于 GLib `g_bus_watch_name_on_connection` 监听服务上下线与重启；活跃期间自动保活，使用 `[sync]` `bus.unwatchName(watchId): boolean` 取消。

### 10.3 导出 D-Bus 服务（`ownName` / `exportObject` / `emitSignal`）

- **`[async]`** `const nameId = await bus.ownName('org.example.Demo', options?): Promise<number>` — 申请总线名；`[sync]` `bus.unownName(nameId): boolean` 释放。
  - **Node.js 风格独占默认**：未传 `options` 时默认 `G_BUS_NAME_OWNER_FLAGS_NONE`（`replace: false, allowReplacement: false, doNotQueue: false`）——若总线名已被占用，立即以 `err.code === 'EADDRINUSE'` reject 而绝不静默抢占；
  - 支持 `{ replace?: boolean, allowReplacement?: boolean, doNotQueue?: boolean, onLost?: (name: string) => void }`，已获名后若中途丢名会先释放内部槽位再触发 `onLost(name)`。
- `[callback]` `const expId = bus.exportObject(path, introspectionXml, handlers): number` — 按标准 D-Bus XML 导出一个或多个接口，返回导出 ID；`[sync]` `bus.unexportObject(expId): boolean` 注销。
  - `handlers` 支持按接口名分组 `{ 'org.example.Iface': { methods: {...}, properties: {...} } }` 或扁平对象；
  - 方法可直接返回值或返回 **`Promise`（`async` 方法）**；单输出参数直接返回该值，多输出参数返回数组；
  - 同步/异步方法与属性 `get`/`set` 抛出的错误若带有合法 `err.dbusName`（或使用 `gumqjs/dbus.js` 的 `new DBusError(name, msg)`），将原样作为 D-Bus Error Name 返回给对端（否则回退 `'org.gumqjs.Error.Failed'`）；
  - 属性支持常量值，或 `{ get() { ... }, set(val) { ... } }` 访问器。
- `[sync]` `bus.emitSignal(dest, path, iface, name, sig?, args?): void` — 发送 D-Bus 信号（`dest = null` 表示广播）。

### 10.4 独立高层 D-Bus 封装模块 (`js/dbus.js`)

不占用核心运行时与 `globalThis`，按需 `import { DBusProxy, DBusError, emitPropertiesChanged } from 'gumqjs/dbus.js'`（安装路径 `<prefix>/share/gumqjs/dbus.js`）：
- `new DBusError(dbusName, message?)` — 带 `dbusName` 的 `Error` 子类，供导出服务端直接 `throw`；
- `emitPropertiesChanged(bus, path, iface, changed = {}, invalidated = [], dest = null)` — 一步广播标准 `org.freedesktop.DBus.Properties.PropertiesChanged`；
- `new DBusProxy(bus, busName, path, iface, defaultOptions?)` — 面向对象代理，提供 `call` / `get` / `set(prop, val, sig?, opts?)` / `getAll` / `introspect` / `onSignal` / `onPropertiesChanged` / `watchOwner`（均返回带 `.cancel()` 的句柄），以及一键清理全部订阅的 `proxy.dispose()`。

### 10.5 GVariant ↔ JS 类型映射与常见陷阱

| D-Bus 签名 | 方向：D-Bus -> JS | 方向：JS -> D-Bus | 注意事项 |
| :--- | :--- | :--- | :--- |
| `b` | `boolean` | `boolean` | — |
| `y`, `n`, `q`, `i`, `u`, `d` | `number` | `number` | 整数字段按目标位宽截断 |
| `x`, `t` | `number` 或 `BigInt` | `number` / `BigInt` | 安全整数范围内返 `number`，超出 $\pm(2^{53}-1)$ 自动返精确 `BigInt`；超 64 位范围将拒收 |
| `s`, `o`, `g` | `string` | `string` | **`o` 必须是合法对象路径（如 `'/a/b'`），`g` 必须是合法签名；均拒绝嵌入 `\0` 字节** |
| `ay` | `ArrayBuffer` | `ArrayBuffer` / `TypedArray` / `DataView` / `number[]` / `string` | 返回独立拷贝的 `ArrayBuffer`，可安全读写 |
| `as`, `ai`, `a*` | `Array` | `Array` | **传单个数组参数时须再包一层数组**：例如 `call(..., 'as', [['a', 'b']])`！ |
| `a{*}` | 普通 JS 对象 `{ k: v }` | 普通 JS 对象 | 支持字符串/路径/签名键（`a{s*}`、`a{o*}`）及数值/布尔键字典（`a{i*}`、`a{u*}`、`a{x*}`、`a{t*}` 等） |
| `v` (variant) | 自动拆箱为内层 JS 值 | 若为 `new Variant(type, val)` 则零拷贝复用并按其精确类型装箱（若自身已是 `'v'` 则直接传递不重复装箱）；否则自动推断：`bool -> b`；32 位整数 -> `i`；53 位安全整数 -> `x`；其余数值（含 `-0.0`）-> `d`；`BigInt` -> `x`/`t`；`Array -> av`；`ArrayBuffer`/`TypedArray`/`DataView` -> `ay`；普通对象 -> `a{sv}`；其余 -> `s` | 拒绝 `null`/`undefined`、已分离（detached）缓冲区与含 `\0` 的键/字符串；自动递归封箱/拆箱（内置 64 层深度防循环引用） |
| `( ... )` | `Array` | `Array` | 顶层单个结构体参数可直接使用 `'(su)'`（传入 `[['k', 1]]`），亦兼容外层参数元组写法 `'((su))'` |

### 10.6 D-Bus 服务端 + 客户端完整样例

```js
const bus = await DBus.session();

const xml = `
<node>
  <interface name="org.example.Echo">
    <method name="Ping">
      <arg type="s" name="msg" direction="in"/>
      <arg type="s" name="reply" direction="out"/>
    </method>
    <property name="Version" type="i" access="readwrite"/>
    <signal name="Pong"><arg type="s" name="text"/></signal>
  </interface>
</node>`;

let version = 1;
const expId = bus.exportObject('/org/example/Echo', xml, {
  'org.example.Echo': {
    methods: {
      async Ping(msg) {
        bus.emitSignal(null, '/org/example/Echo', 'org.example.Echo', 'Pong', 's', msg);
        return `echo:${msg}`;
      },
    },
    properties: {
      Version: { get: () => version, set: v => { version = v; } },
    },
  },
});

const nameId = await bus.ownName('org.example.EchoService');
const subId = bus.subscribeSignal(null, 'org.example.Echo', 'Pong', '/org/example/Echo', txt => {
  console.log('收到信号 Pong:', txt);
});

const reply = await bus.call('org.example.EchoService', '/org/example/Echo', 'org.example.Echo', 'Ping', 's', 'hello');
console.log('调用结果:', reply); // 'echo:hello'

bus.unsubscribeSignal(subId);
bus.unownName(nameId);
bus.unexportObject(expId);
```

---

## 11. SQLite 数据库（可选编译） `[sync]`

当构建环境中安装了 `sqlite3` 时全局存在 `SqliteDatabase`（可用 `if ('SqliteDatabase' in globalThis)` 探测）。

- **打开与内存导入**：
  - `SqliteDatabase.open(file, options?)`
    - `file`：文件路径或 `':memory:'`；
    - `options.flags`：默认 `['readwrite', 'create']`，可选组合 `['readonly']`、`['readwrite']`、`['readwrite', 'create']`。
  - `SqliteDatabase.openInline(encodedString)` — 解码 `dump()` 生成的 Base64(+Gzip) 数据库快照并在内存 VFS 中打开（支持完整读写、`ORDER BY` 临时表、`VACUUM` 与再次 `dump()`）。
- **数据库方法**：
  - `db.exec(sql: string): void` — 执行一条或多条 DDL/DML SQL
  - `db.prepare(sql: string): SqliteStatement` — 预编译参数化查询
  - `db.dump(): string` — 将磁盘或 `openInline` 数据库 gzip + Base64 打包为字符串（不支持对 `':memory:'` 调用）
  - `db.close(): void` — 关闭数据库（幂等）
- **预编译语句 `SqliteStatement`**（不支持 `new`，由 `db.prepare()` 返回）：
  - 只读元数据属性：`stmt.columnNames: string[]`、`stmt.columnTypes: ('integer'|'float'|'text'|'blob'|'null')[]`、`stmt.declaredTypes: (string|null)[]`、`stmt.paramsCount: number`
  - 绑定方法（`index` 从 **`1`** 开始）：
    - `bindInteger(index, value)`（支持 `number` / `BigInt`）
    - `bindFloat(index, value)`
    - `bindText(index, value)`
    - `bindBlob(index, bytes)`（支持 `ArrayBuffer`/`TypedArray`/`number[]`/`string`，含 0 字节 `BLOB`）
    - `bindNull(index)`
  - 执行：`stmt.step(): any[] | null`（有行返回列值数组，结束返回 `null`；整数列返回 JS `number`，超出 $\pm(2^{53}-1)$ 时建议在 SQL 中 `CAST(col AS TEXT)` 后转 `BigInt`；若所属 `db` 已 `close()` 则抛 `'resource is closed'`）、`stmt.reset(): void`（重置以便再次绑定执行）

```js
const db = SqliteDatabase.open(':memory:');
db.exec('CREATE TABLE kv (k TEXT PRIMARY KEY, v INTEGER);');

const ins = db.prepare('INSERT INTO kv (k, v) VALUES (?, ?)');
for (const [k, v] of [['cpu', 8], ['ram', 16]]) {
  ins.bindText(1, k);
  ins.bindInteger(2, v);
  ins.step();
  ins.reset();
}

const sel = db.prepare('SELECT k, v FROM kv ORDER BY k');
let row;
while ((row = sel.step()) !== null) {
  console.log(row[0], '=', row[1]);
}
db.close();
```

---

## 12. 与 Frida JS API 的快速差异对照

如果你熟悉 Frida，以下清单可以让你在 10 秒内掌握 GumQJS 的定位差异：

| 类别 | 现状说明 |
| :--- | :--- |
| **保留并精炼的核心绑定** | `Script.{evaluate,load,nextTick,pin,unpin}`、`File`、`IOStream`/`InputStream`/`OutputStream`、`Socket`/`SocketListener`/`SocketConnection`、`Checksum`、`SqliteDatabase`、`console`、`gc`、`setTimeout`/`setInterval`/`setImmediate` |
| **GumQJS 新增（面向 GLib/GIO 通用层与系统化 OS 组件）** | `AbortController`/`AbortSignal`（全异步单次 `{ signal, timeout }`）、独立 ES 模块 `js/{cli,dbus,systemd}.js`、`TextEncoder`/`TextDecoder`、`sleep(ms, opts?)`、本地磁盘相对 ES Module `import` + `import.meta.{url,dirname}`、`#!/usr/bin/env gqjs` Shebang 直跑、`Fs`（19 项文件系统 API + `Fs.Dir` + `Fs.openDir` + `Fs.watch`）、`Path`（路径拼接规范化 + XDG 目录）、`Process`（`getPid`/`getTid`/`getCwd`/`chdir`/环境变量/`getArgs`/`getScriptPath`/`exit`/`setExitCode`/`getExitCode`/`getStdin`/`getStdout`/`getStderr`）、`Os.Unix`（`getUid`~`getEgid`/`isTty`/`onSignal`/`mmap`/`Socket`/`InputStream`/`OutputStream`）、`System`（宿主机信息/时钟/`which`/`formatSize`）、`Base64`、`Crypto`（`randomUUID`/`randomBytes`/`getRandomValues`/`hash`/`hmac`）、`KeyFile`、`Xml`（基于 `GMarkup` 的解析/流式/序列化）、`Subprocess.{exec,spawn,shellQuote,parseArgv}`（含 `{cwd,env,clearEnv,stdin,stdout,stderr}` 管道流）、`Socket.bind` (`DatagramSocket`) 与 GIO TLS、`DBus`/`DBusConnection`、`File.{readContents,replaceContents,openRead,openWrite}`、以及面向 C 宿主的显式循环/多线程 `GumQuickVm` + `GumQuickFuncDef` + 四阶段 `GumQuickBindingDef` |
| **刻意移除（不再属于本项目范围）** | 旧杂烩 `GLib` 全局对象、全部动态插桩与裸内存/FFI 对象（`Frida`、`rpc`、`send`、`recv`、`Thread`、`Interceptor`、`Stalker`、`CModule`、`Kernel`、`ObjC`、`Java`、`Swift`、`Worker`、`DebugSymbol`、`ApiResolver`、`Instruction`、`Memory`、`Module`、`NativePointer`/`ptr`/`NULL`、`NativeFunction`、`SystemFunction`、`NativeCallback`、`ArrayBuffer.{wrap,unwrap}`、`OutputStream.writeMemoryRegion`），以及可由现代 ES 标准替代的历史包装（`Int64`/`UInt64` -> `BigInt`、`Script.{bindWeak,unbindWeak}` -> `WeakRef`/`FinalizationRegistry`、`SourceMap`/`hexdump`）；原生 C 能力统一由宿主经 `GumQuickVm` 安全授予 |
