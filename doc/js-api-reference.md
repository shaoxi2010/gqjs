# GumQJS JavaScript API 参考手册

本手册采用 **Frida API 文档风格**，完整描述当前 `gqjs` / `libgumqjs` 运行时向 JavaScript 暴露的全部全局函数、对象、类、属性、行为约定与实战样例。你**无需查阅 C 源码**即可编写系统脚本、原生 FFI 封装、网络服务与 D-Bus 守护程序。

> **引擎基础**：内置上游 `quickjs-ng v0.9.0`（支持 ES2023+、ES Modules、Top-Level `await`、`async`/`await`、`BigInt`、`Proxy`、`WeakRef`、`FinalizationRegistry`、`TypedArray`、`Promise.allSettled` 等）。脚本默认运行在严格模式（`'use strict'`）下。

---

## 目录

0. [执行模型总览：`[async]` / `[sync]` / `[callback]` 速查表](#0-执行模型总览async--sync--callback-速查表)
1. [全局基础：日志、定时器、`sleep`、`TextEncoder`/`TextDecoder` 与 `Cli`](#1-全局基础日志定时器sleeptextencodertextdecoder-与-cli)
2. [脚本、磁盘 ES Module 与源码映射 (`Script` / `import.meta` / `SourceMap`)](#2-脚本磁盘-es-module-与源码映射-script--importmeta--sourcemap)
3. [64 位整数与原生指针 (`Int64` / `UInt64` / `NativePointer` / `ArrayBuffer`)](#3-64-位整数与原生指针-int64--uint64--nativepointer--arraybuffer-sync)
4. [原生内存、动态库与 FFI (`Memory` / `Module` / `NativeFunction` / `SystemFunction` / `NativeCallback`)](#4-原生内存动态库与-ffi)
5. [进程、系统、路径、Base64 与 Crypto (`Process` / `System` / `Path` / `Base64` / `Crypto`)](#5-进程系统路径base64-与-crypto)
6. [INI 配置文件与轻量 XML (`KeyFile` / `Xml`)](#6-ini-配置文件与轻量-xml-keyfile--xml)
7. [子进程管理 (`Subprocess`)](#7-子进程管理-subprocess)
8. [哈希校验 (`Checksum` / `Crypto.hash`)](#8-哈希校验-checksum-sync)
9. [文件、文件系统与热监控 (`File` / `Fs` / `Fs.Dir` / `Fs.watch`)](#9-文件文件系统与热监控)
10. [异步流 (`IOStream` / `InputStream` / `OutputStream` / `UnixInputStream` / `UnixOutputStream`)](#10-异步流-stream-async)
11. [网络套接字 (`Socket` / `SocketListener` / `SocketConnection`)](#11-网络套接字-socket)
12. [D-Bus 进程间通信 (`DBus` / `DBusConnection`)](#12-d-bus-进程间通信-dbus)
13. [SQLite 数据库 (`SqliteDatabase` / `SqliteStatement`)](#13-sqlite-数据库可选编译-sync)
14. [与 Frida JS API 的快速差异对照](#14-与-frida-js-api-的快速差异对照)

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
| **全局基础 / 取消与计时 / CLI** | **`sleep(ms, opts?)`** | `setTimeout`、`setInterval`、`setImmediate`、`queueMicrotask`、`Script.nextTick`、`Script.bindWeak` | `clearTimeout`、`clearInterval`、`clearImmediate`、`console.*`、`performance.now/timeOrigin`、`AbortController`/`AbortSignal`、`hexdump`、`gc`、`TextEncoder`/`TextDecoder`、`Cli.parse`/`formatHelp` |
| **`Script` / ESM / `SourceMap`** | **`Script.load(name, src)`**、**动态 `import()`** | `Script.nextTick`、`Script.bindWeak` | `Script.evaluate`、`pin`/`unpin`、`unbindWeak`、`registerSourceMap`、`new SourceMap`、静态磁盘 `import`、`import.meta.{url,dirname}` |
| **`File`** | **`File.replaceContents(path, data, opts?)`** | — | `File.readAllBytes`/`readAllText`/`writeAllBytes`/`writeAllText`/`writeSysfs`/`mmap`、`new File()` 全部流方法 |
| **`Fs`** | — | **`Fs.watch(path, cb)`**（返回 `FileMonitor`，调 `.cancel()` 停止） | `Fs.exists`/`stat`/`listDir`/`openDir`/`Fs.Dir`/`mkdir`/`mkdtemp`/`rmdir`/`unlink`/`remove`/`rename`/`copyFile`/`chmod`/`symlink`/`readLink` |
| **`KeyFile`** | **`kf.save(path, opts?)`** | — | `new KeyFile`、`loadFromFile`/`loadFromData`/`toData`/`saveSync` 及全部 `get*`/`set*`/`has*`/`remove*` |
| **`Xml`** | — | `Xml.parseStream`（同步流式事件回调） | `Xml.parse`、`parseFile`、`stringify`、`escape`、`find`、`findAll`、`textOf` |
| **`Subprocess`** | **`Subprocess.exec(argv, opts?)`**、**`proc.wait(opts?)`**（及 `proc.stdin`/`stdout`/`stderr` 流方法） | — | `Subprocess.spawn(argv, opts?)`、`shellQuote`、`parseArgv`、`proc.pid`/`stdin`/`stdout`/`stderr`/`sendSignal`/`forceExit` |
| **`Stream`** | **`input.read`/`readAll`/`close`**、**`output.write`/`writeAll`/`writeMemoryRegion`/`close`**、**`io.close`**（读写均支持 `{ signal, timeout }`） | — | `new UnixInputStream`/`UnixOutputStream`、`io.input`/`io.output` |
| **`Socket`** | **`Socket.listen`**、**`Socket.connect`**、**`Socket.bind`**、**`listener.accept`/`close`**、**`conn.setNoDelay`**、**`dgram.send`/`receive`/`close`**（均支持 `{ signal, timeout }`） | — | `Socket.tlsSupported`、`Socket.type`/`localAddress`/`peerAddress`、`listener.port`/`path`、`conn.setKeepAlive`/`setTimeout`/`localAddress`/`peerAddress`/`fd`、`dgram.localAddress`/`port`/`path`/`fd`/`setBroadcast`/`setMulticast*`/`join|leaveMulticastGroup` |
| **`DBus`** | **`DBus.session`/`system`**、**`bus.call`**、**`bus.ownName`**（`session`/`system`/`call` 均支持 `{ signal, timeout }`，`exportObject` 导出方法支持 `async`） | **`bus.subscribeSignal`**、`bus.exportObject`（被动回调处理器） | `bus.emitSignal`、`unsubscribeSignal`/`unownName`/`unexportObject` |
| **`Process`** | *(借助 `getStdin`/`getStdout`/`getStderr` 返回的异步流)* | **`Process.onSignal(sig, cb)`**（返回 `SignalWatcher`，调 `.cancel()` 停止） | `getPid`/`getTid`/`getCwd`/`chdir`/`getName`/`setName`/`getenv`/`setenv`/`unsetenv`/`listenv`/`sdNotify`、`getArgs`/`getScriptPath`/`exit`/`setExitCode`/`getExitCode`/`getStdin`/`getStdout`/`getStderr`/`isTty` |
| **`System` / `Path` / `Base64` / `Crypto` / `Checksum`** | — | — | **全部 `[sync]`** |
| **`SqliteDatabase`** | — | — | **全部 `[sync]`**（`open`/`openInline`/`exec`/`prepare`/`dump`/`close`、`stmt.*`） |
| **FFI (`Memory`/`Module`/`Native*`)** | — | `new NativeCallback`（供 C 侧回调） | **全部 `[sync]`**（`NativeFunction` 默认 `cooperative` 会释放锁但不返回 `Promise`） |
| **C 宿主扩展** | 宿主调用 `gum_qjs_call_new_promise()` 返回的任意函数 | 宿主保存 `GumQjsCallback` 触发的回调 | 宿主普通 `GumQjsFunc` 返回值 |

---

## 1. 全局基础：日志、定时器、`sleep`、`TextEncoder`/`TextDecoder` 与 `Cli`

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

> **格式化特性**：顶层传入 `ArrayBuffer` 自动输出 `hexdump` 十六进制视图；普通对象、数组、`Map`、`Set`、`TypedArray`、`Date`、`RegExp`、`Error`、`NativePointer`/`Int64`/`UInt64` 均支持结构化递归打印与循环引用保护（`[Circular]`）。

```js
console.log('启动成功:', { host: System.getHostName(), tags: [1, 2, 3] });
console.log(new Uint8Array([0xde, 0xad, 0xbe, 0xef]).buffer); // 自动 hexdump 输出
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
  - 全部 GIO 异步操作（`Socket.*`、`Stream.*`、`Subprocess.exec/wait`、`DBus.session/system/call`、`File.replaceContents`、`KeyFile.save`、`sleep`）均支持单次操作级 `{ signal, timeout }`，底层通过级联 `GCancellable` 独立取消而不影响所属连接或对象继续复用

```js
const ac = new AbortController();
setTimeout(() => ac.abort('stop'), 50);
await sleep(5000, { signal: ac.signal }).catch(err => console.log('cancelled:', err));

const { stdout } = await Subprocess.exec(['sleep', '10'], { timeout: 100 }).catch(e => ({ stdout: e.code }));
console.log(stdout); // 'TIMEOUT_ERR'
```

### 1.3 `hexdump(target, options?)` 与 `gc()` `[sync]`

- `hexdump(target, options?): string` — 生成经典十六进制 + ASCII 转储文本：
  - `target`：`ArrayBuffer`、`NativePointer` 或含 `.handle` 属性的对象；
  - `options`：
    - `offset`（默认 `0`）：起始偏移；
    - `length`：`ArrayBuffer` 默认至末尾，`NativePointer` 默认 `256` 字节；
    - `header`（默认 `true`）：是否显示列头 `0 1 ... F`；
    - `ansi`（默认 `false`）：是否启用终端 ANSI 颜色；
    - `address`（`NativePointer`）：自定义左侧显示基址。
- `gc(): void` — 强制触发一次 QuickJS 垃圾回收。

```js
const raw = Memory.allocUtf8String('Hello GumQJS!\n');
console.log(hexdump(raw, { length: 16, header: true, ansi: false }));
```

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

### 1.5 内置命令行参数解析 (`Cli`) `[sync]`

零依赖声明式命令行解析器，专为 `#!/usr/bin/env gqjs` 独立 Linux 脚本设计（默认读取 `Process.getArgs()`）：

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

## 2. 脚本、磁盘 ES Module 与源码映射 (`Script` / `import.meta` / `SourceMap`)

### 2.0 磁盘相对 ES Module、Shebang 与 `import.meta`

- **Shebang (`#!/usr/bin/env gqjs`)**：脚本首行 `#!...` 会自动等长替换为 `//...`，完整保留 1-based 行号与堆栈列偏移（同时支持 `gqjs run`、内核直跑 `./script.js` 与 `gqjs compile`）。
- **磁盘相对 / 绝对 `import`**：在磁盘脚本中可直接使用静态 `import { foo } from './helper.js'` 或动态 `await import('./helper')`：
  - 优先查找已通过 `Script.load()` 或 `📦` 包注册的虚拟模块；
  - 未命中时自动在磁盘按相对/绝对路径解析，依次尝试精确路径、`.js`、`.mjs` 与目录 `/index.js`、`/index.mjs`，并经 `realpath` 规范化确保 ESM 单例语义。
- **`import.meta`**：所有 ES Module 均自动注入：
  - `import.meta.url: string`（如 `'file:///path/to/app.js'`）
  - `import.meta.dirname: string`（如 `'/path/to'`）

### 2.1 `Script` 静态属性与方法

| 成员 | 模式 | 签名 | 说明 |
| :--- | :---: | :--- | :--- |
| `Script.runtime` | `[sync]` | `string` | 恒为 `'QJS'` |
| `Script.version` | `[sync]` | `string` | GumQJS 版本号（如 `'0.2.0'`） |
| `Script.evaluate(name, source)` | `[sync]` | `(string, string) => any` | 以严格全局模式即时编译并执行一段 JS，返回末表达式值；语法错时抛含文件名与行号的错误 |
| `Script.load(name, source)` | **`[async]`** | `(string, string) => Promise<ModuleNamespace>` | 动态注册并加载一个 ES Module（支持 `export` 与顶层 `await`），随后其他模块也可 `import(name)`；同名重复加载会抛错 |
| `Script.nextTick(cb, ...args)` | `[callback]` | `(Function, ...any) => void` | 投递下一次 tick 回调 |
| `Script.pin()` / `Script.unpin()` | `[sync]` | `() => void` | 手动增减内部活跃计数以保持事件循环存活/允许退出（**必须成对调用**） |
| `Script.bindWeak(target, cb)` | `[callback]` | `(object, () => void) => number` | 绑定弱引用析构回调：当 `target` 被 GC 回收（或脚本卸载）时异步调用 `cb`，返回 ID |
| `Script.unbindWeak(id)` | `[sync]` | `(number) => boolean` | 解除指定弱引用绑定并触发其回调，存在返回 `true` |
| `Script.registerSourceMap(name, json)` | `[sync]` | `(string, string) => void` | 为指定脚本/模块名注册 Source Map v3 JSON，用于还原 `Error.stack` 原始文件名与行号 |

```js
// 动态加载 ES Module
const mod = await Script.load('/virtual/math.js', `
  export const PI2 = Math.PI * 2;
  export function circleArea(r) { return Math.PI * r * r; }
`);
console.log(mod.circleArea(3));

// 监听对象被 GC 回收
let obj = { tag: 'temp' };
Script.bindWeak(obj, () => console.log('obj 已被回收'));
obj = null;
gc();
```

### 2.2 `SourceMap` `[sync]`

- `new SourceMap(json: string)` — 解析标准 Source Map v3 字符串（格式非法抛 `Error('invalid source map')`）
- `map.resolve({ line, column? }): { source, line, column, name } | null` — 查询生成代码位置对应的原始源码位置（`line` 为 1-based，`column` 为 0-based）。脚本异常堆栈会自动查找已注册或内联 `//# sourceMappingURL=data:application/json;base64,...` 的 SourceMap。

---

## 3. 64 位整数与原生指针 (`Int64` / `UInt64` / `NativePointer` / `ArrayBuffer`) `[sync]`

JavaScript `number` 仅能精确表示 $\pm(2^{53}-1)$ 以内整数，处理 64 位 C 整数与内存地址时请使用 `Int64`、`UInt64` 与 `NativePointer`。

### 3.1 `Int64` / `int64(v)` 与 `UInt64` / `uint64(v)`

- **构造**：`new Int64(v)` 或快捷函数 `int64(v)`；`new UInt64(v)` 或 `uint64(v)`。`v` 支持 `number`、`BigInt`、同类对象、十进制或 `'0x...'` 十六进制字符串。
- **运算与转换方法**（均返回新对象，原对象不可变）：
  - `add(rhs)` / `sub(rhs)` / `and(rhs)` / `or(rhs)` / `xor(rhs)` / `shr(rhs)` / `shl(rhs)` / `not()`
  - `compare(rhs): -1 | 0 | 1` / `equals(rhs): boolean`
  - `toNumber(): number`（超过 53 位精度时会转为 IEEE 754 `double`）
  - `toString(radix = 10): string`（仅支持 `10` 或 `16`；16 进制不带 `0x` 前缀）
  - `toJSON(): string`（十进制字符串）
  - `valueOf(): number`（返回数值；超出 IEEE 754 53 位精度的大整数如需无损表示请使用 `toString()` / `toString(16)`）

```js
const a = uint64('0x1000000000000000');
const b = a.add(255).xor(0x0f);
console.log(b.toString(16)); // '10000000000000f0'
```

### 3.2 `NativePointer` / `ptr(v)` / `NULL`

- **构造**：`new NativePointer(v)` 或 `ptr(v)`（支持 `'0x...'`/十进制字符串、`number`、`Int64`、`UInt64`、`NativePointer` 或含 `.handle` 的对象）；全局常量 `NULL` 等价于 `ptr('0')`。
- **地址运算与格式化**：
  - `isNull(): boolean`
  - `add(rhs)` / `sub(rhs)` / `and(rhs)` / `or(rhs)` / `xor(rhs)` / `shr(rhs)` / `shl(rhs)` / `not()`
  - `compare(rhs): -1 | 0 | 1` / `equals(rhs): boolean`
  - `toInt32(): number` / `toUInt32(): number`
  - `toString(radix?): string` — **省略参数**返回 `'0x<hex>'`；传 `16` 返回无前缀 `'<hex>'`；传 `10` 返回十进制
  - `toJSON(): string` — 返回 `'0x<hex>'`

- **直接内存读方法**（所有方法均支持可选 `offset` 字节偏移；读取空指针或无效地址会直接导致进程段错误，请确保地址有效）：

| 方法签名 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `readPointer(offset = 0)` | `NativePointer` | 读平台字长指针 |
| `readS8` / `readU8(offset = 0)` | `number` | 8 位有/无符号整数 |
| `readS16` / `readU16` / `readShort` / `readUShort(offset = 0)` | `number` | 16 位 / C `short` |
| `readS32` / `readU32` / `readInt` / `readUInt(offset = 0)` | `number` | 32 位 / C `int` |
| `readS64` / `readLong(offset = 0)` | `Int64` | 64 位 / C `long` 有符号 |
| `readU64` / `readULong(offset = 0)` | `UInt64` | 64 位 / C `ulong` 无符号 |
| `readFloat` / `readDouble(offset = 0)` | `number` | 32/64 位 IEEE 浮点数 |
| `readByteArray(length, offset = 0)` | `ArrayBuffer \| null` | 拷贝 `length` 字节（地址为 `NULL` 返回 `null`） |
| `readCString(length = -1, offset = 0)` | `string \| null` | 容错 UTF-8 替换解码（`-1` 读至 `\0`） |
| `readUtf8String(length = -1, offset = 0)` | `string \| null` | 严格 UTF-8 校验解码（非法字节抛错） |
| `readUtf16String(length = -1, offset = 0)` | `string \| null` | UTF-16 解码为 JS 字符串 |

- **直接内存写方法**（**全部返回 `this` 支持链式调用**，均支持可选 `offset` 字节偏移）：
  - `writePointer(p, offset?)`
  - `writeS8` / `writeU8` / `writeS16` / `writeU16` / `writeShort` / `writeUShort` / `writeS32` / `writeU32` / `writeInt` / `writeUInt(val, offset?)`
  - `writeS64` / `writeU64` / `writeLong` / `writeULong(val, offset?)`
  - `writeFloat` / `writeDouble(val, offset?)`
  - `writeByteArray(bytes, offset?)`（`bytes` 支持 `ArrayBuffer` / `TypedArray` / `number[]`）
  - `writeUtf8String(str, offset?)`（写入 UTF-8 字节并追加 `\0`）
  - `writeUtf16String(str, offset?)`（写入 UTF-16 并追加 `\0`）

### 3.3 零拷贝内存视图：`ArrayBuffer.wrap` 与 `ArrayBuffer.prototype.unwrap`

- `ArrayBuffer.wrap(address: NativePointer, size: number): ArrayBuffer` — 创建直接映射到原生内存 `[address, address + size)` 的**非托管零拷贝** `ArrayBuffer`（不负责释放内存，使用期间务必保证原生内存存活）。
- `arrayBuffer.unwrap(): NativePointer` — 获取任意非空 `ArrayBuffer` 的底层 C 内存首地址。

```js
const buf = Memory.alloc(16);
buf.writeS32(100, 0).writeS32(200, 4).writeDouble(3.14, 8);

const i32 = new Int32Array(ArrayBuffer.wrap(buf, 8));
console.log(i32[0], i32[1], buf.readDouble(8)); // 100 200 3.14
```

---

## 4. 原生内存、动态库与 FFI

> 本节所有 API 均为 **`[sync]`** 同步调用（`NativeCallback` 为供 C 回调的 `[callback]` 包装）；`NativeFunction` 默认 `scheduling: 'cooperative'` 会在调用 C 期间释放锁以便重入，但本身同步返回而非返回 `Promise`。

### 4.1 `Memory` `[sync]`

| 方法 | 返回 | 说明 |
| :--- | :--- | :--- |
| `Memory.alloc(size)` | `NativePointer` | 分配 `size` 字节并清零（`0 < size <= 0x7fffffff`），内存由 GC 自动 `g_free`，**传递给 C 异步使用或长期持有时必须在 JS 中保留返回值引用** |
| `Memory.copy(dst, src, size)` | `void` | 等价于 `memmove(dst, src, size)`（重叠安全） |
| `Memory.dup(mem, size)` | `NativePointer` | 等价于 `Memory.alloc(size)` + `Memory.copy` |
| `Memory.allocUtf8String(str)` | `NativePointer` | 分配以 `\0` 结尾的 UTF-8 C 字符串（GC 自动释放） |
| `Memory.allocUtf16String(str)` | `NativePointer` | 分配以 `\0` 结尾的 UTF-16 字符串（GC 自动释放） |

### 4.2 `Module`

- `Module.load(name: string): Module` — 通过 `dlopen(name, RTLD_LAZY | RTLD_LOCAL)` 加载共享库，失败抛 `Error`。
- `Module.findGlobalExportByName(symbol: string): NativePointer | null` — 在全局符号表（`RTLD_DEFAULT`，含 `libc` 及导出符号的宿主程序）查找符号，未找到返回 `null`。
- `Module.getGlobalExportByName(symbol: string): NativePointer` — 同上，未找到时直接抛 `Error`。
- 实例属性与方法：
  - `mod.name: string` — 文件基名（如 `'libm.so.6'`）
  - `mod.path: string` — 传给 `Module.load()` 的路径字符串
  - `mod.findExportByName(symbol: string): NativePointer | null`
  - `mod.getExportByName(symbol: string): NativePointer`
  - `mod.toJSON(): { name, path }`

> **生命周期提示**：底层通过 `dlopen(..., RTLD_NODELETE)` 加载共享库，因此即使 `Module` 包装对象被垃圾回收，已导出的 `NativeFunction` 指针依然安全有效；在面向对象封装中仍建议将 `mod` 保存在实例字段中便于按需继续查找导出符号（参考 `examples/02_ffi_custom_hal.js`）。

### 4.3 `NativeFunction` 与 `SystemFunction`

用于直接调用任意 C/C ABI 函数指针（基于 `libffi`）：

```js
new NativeFunction(address, retType, argTypes[, abiOrOptions])
new SystemFunction(address, retType, argTypes[, abiOrOptions])
```

- **`retType` / `argTypes` 支持的 21 种标量类型**：
  `'void'`, `'pointer'`, `'int'`, `'uint'`, `'long'`, `'ulong'`, `'char'`, `'uchar'`, `'size_t'`, `'ssize_t'`, `'float'`, `'double'`, `'int8'`, `'uint8'`, `'int16'`, `'uint16'`, `'int32'`, `'uint32'`, `'int64'`, `'uint64'`, `'bool'`
  > **注意**：`'bool'` 底层映射为有符号字节，传入/返回值为整数 `0`/`1`（而非 JS `true`/`false`）。
- **按值传递/返回 C 结构体**：用嵌套数组表示字段类型，如 `['int32', 'int32', 'double']`，调用时同样用对应长度的 JS 数组传参/接收返回值。
- **可变参数（Variadic）**：在 `argTypes` 非首位插入 `'...'`，如 `['pointer', '...', 'int', 'pointer']`。
- **`abiOrOptions`**：可传 ABI 字符串（如 `'default'`、`'unix64'`、`'sysv'`、`'vfp'`），或选项对象：
  - `{ abi?: string, scheduling?: 'cooperative' | 'exclusive' }`
  - 默认 `'cooperative'`：在进入 C 函数期间释放 JS 引擎锁，允许其他线程/回调安全重入；`'exclusive'` 适合极短无阻塞函数以减少加解锁开销。
- **返回值区别**：
  - `NativeFunction` 直接返回 C 返回值；
  - `SystemFunction` 在调用前后原子捕获线程 `errno`，返回 **`{ value, errno }`** 对象，专为 POSIX 系统调用设计。
- **继承与方法**：两者均是 `NativePointer` 子类，额外提供 `.call([targetPtr, ...args])` 与 `.apply(targetPtr, argsArray)`，传入非空 `NativePointer` 作为首个参数可动态替换目标函数地址。

### 4.4 `NativeCallback`

将 JavaScript 函数包装成可供 C 代码调用的真实函数指针（继承自 `NativePointer`）：

```js
new NativeCallback(func, retType, argTypes[, abi])
```

- 在 `func` 内部，`this.errno` 可读取并修改返回给 C 调用方的线程 `errno`；
- **必须保持返回的 `NativeCallback` 实例存活**（存到类成员或全局变量），直到 C 侧不再回调它，否则 GC 回收闭包跳板后会引发崩溃。

### 4.5 FFI 综合实战样例

```js
// 1. 调用 libm.so.6 数学函数
const libm = Module.load('libm.so.6');
const hypot = new NativeFunction(libm.getExportByName('hypot'), 'double', ['double', 'double']);
console.log('hypot(3, 4) =', hypot(3, 4)); // 5

// 2. 用 SystemFunction 捕获 syscall errno
const cOpen = new SystemFunction(Module.getGlobalExportByName('open'), 'int', ['pointer', 'int']);
const res = cOpen(Memory.allocUtf8String('/no/such/file'), 0);
console.log('open -> value:', res.value, 'errno:', res.errno); // -1, 2 (ENOENT)

// 3. 把 JS 比较函数传给 libc qsort()
const qsort = new NativeFunction(
  Module.getGlobalExportByName('qsort'), 'void', ['pointer', 'size_t', 'size_t', 'pointer']
);
const cmp = new NativeCallback((a, b) => a.readS32() - b.readS32(), 'int', ['pointer', 'pointer']);
const mem = Memory.alloc(16);
const arr = new Int32Array(ArrayBuffer.wrap(mem, 16));
arr.set([42, -7, 100, 3]);
qsort(mem, 4, 4, cmp);
console.log('sorted:', Array.from(arr)); // [-7, 3, 42, 100]
```

---

## 5. 进程、系统、路径、Base64 与 Crypto

所有基础系统能力按功能域拆分为 5 个顶层命名空间（已彻底移除旧的 `GLib` 全局对象），所有查询统一采用方法调用风格。

### 5.1 进程、环境变量、工作目录与信号 (`Process`)

| 方法 | 模式 | 返回类型 | 说明 |
| :--- | :---: | :--- | :--- |
| `Process.getPid()` / `Process.getTid()` | `[sync]` | `number` | 当前进程 PID / 线程 OS TID |
| `Process.getCwd()` / `Process.chdir(path)` | `[sync]` | `string` / `void` | 获取 / 切换当前工作目录（多线程宿主慎用 `chdir`） |
| `Process.getName()` / `Process.setName(name)` | `[sync]` | `string \| null` / `void` | 获取 / 设置进程程序名 |
| `Process.getenv(name)` | `[sync]` | `string \| null` | 读取环境变量 |
| `Process.setenv(name, value, overwrite = true)` | `[sync]` | `boolean` | 设置环境变量（多线程宿主慎用） |
| `Process.unsetenv(name)` | `[sync]` | `void` | 删除环境变量 |
| `Process.listenv()` | `[sync]` | `string[]` | 列出所有环境变量名 |
| `Process.sdNotify(state)` | `[sync]` | `boolean` | 向 `$NOTIFY_SOCKET` 发送 systemd 状态（如 `'READY=1'`）；无该环境变量返回 `false` |
| `Process.getArgs()` | `[sync]` | `string[]` | 获取传给脚本的命令行参数数组（`gqjs script.js ...` 或宿主 `gum_qjs_vm_set_args` 注入） |
| `Process.getScriptPath()` | `[sync]` | `string \| null` | 获取当前运行脚本的绝对路径（`eval` 模式返回 `null`） |
| `Process.exit(code?)` | `[sync]` | `never` | **宿主安全退出**：设置退出码（省略则保留当前 `exitCode`，默认 `0`）、立即以不可捕获异常中止当前 VM 并退出事件循环（**永不调用 libc `exit()`**，不会触发错误回调） |
| `Process.setExitCode(code)` / `Process.getExitCode()` | `[sync]` | `void` / `number` | 设置/读取退出码但不立即中断执行（正常结束后作为退出码返回） |
| `Process.getStdin()` / `getStdout()` / `getStderr()` | `[sync]` | `UnixInputStream` / `UnixOutputStream` | 延迟缓存的标准输入/输出/错误异步流（`autoClose: false`，绝不误关 fd 0/1/2） |
| `Process.isTty(fd)` | `[sync]` | `boolean` | 检测文件描述符（如 `0`/`1`/`2`）是否连接交互终端（`isatty(fd) !== 0`） |
| `Process.onSignal(sig, callback)` | `[callback]` | `SignalWatcher` | 监听 Unix 信号，`sig` 支持名称（`'SIGHUP'`/`'SIGINT'`/`'SIGTERM'`/`'SIGUSR1'`/`'SIGUSR2'`/`'SIGWINCH'`）或正整数信号编号；返回 `{ isCancelled, cancel() }` 句柄 |

**`Process.onSignal` 退订与保活规则**：
- 活跃期间自动保活事件循环；
- 调用 `watcher.cancel()`（幂等，支持在回调内部重入调用）或回调**严格返回 `false`** 即可取消监听。

```js
const sig = Process.onSignal('SIGUSR1', () => {
  console.log('收到 SIGUSR1，重新加载配置');
  return false; // 自动取消监听
});
// 也可显式取消：sig.cancel();
```

### 5.2 宿主机信息、硬件与高精度时钟 (`System`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `System.getHostName()` / `getUserName()` / `getRealName()` | `string` | 主机名、登录用户名、真实姓名 |
| `System.getCpuCount()` | `number` | 在线 CPU 核数 |
| `System.getOsInfo(key)` | `string \| null` | 读取 `/etc/os-release` 字段（如 `'ID'`、`'PRETTY_NAME'`） |
| `System.which(name)` | `string \| null` | 在 `$PATH` 中查找可执行文件绝对路径 |
| `System.getMonotonicTime()` | `number` | 单调时钟微秒数（适合耗时统计） |
| `System.getRealTime()` | `number` | Unix 纪元至今微秒数 |
| `System.formatSize(bytes)` | `string` | 人类可读容量（SI 1000 进制，如 `'1.5 MB'`） |

### 5.3 路径操作与标准/XDG 目录 (`Path`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `Path.join(...parts)` | `string` | 使用平台路径分隔符拼接路径 |
| `Path.basename(path)` / `Path.dirname(path)` | `string` | 提取文件名 / 父目录 |
| `Path.isAbsolute(path)` | `boolean` | 判断是否为绝对路径 |
| `Path.canonicalize(path, relativeTo = null)` | `string` | 词法规范化路径（消除 `..`/`.`；**`relativeTo` 若非 `null` 必须为绝对路径**） |
| `Path.getHomeDir()` / `Path.getTmpDir()` | `string` | 用户主目录 / 临时目录 |
| `Path.getUserConfigDir()` / `getUserDataDir()` / `getUserCacheDir()` / `getUserRuntimeDir()` | `string` | XDG 用户级目录 |
| `Path.getSystemConfigDirs()` / `getSystemDataDirs()` | `string[]` | XDG 系统级目录列表 |

### 5.4 编解码与加密随机数 (`Base64` / `Crypto`) `[sync]`

| 方法 | 返回类型 | 说明 |
| :--- | :--- | :--- |
| `Base64.encode(data)` | `string` | 对 `string` / `ArrayBuffer` / `TypedArray` / `number[]` 做 Base64 编码 |
| `Base64.decode(text)` | `ArrayBuffer` | Base64 解码为 `ArrayBuffer` |
| `Crypto.randomUUID()` | `string` | 生成随机 UUIDv4 字符串 |
| `Crypto.randomBytes(size)` | `Uint8Array` | 通过 Linux `getrandom()`（回退 `/dev/urandom`）生成密码学安全随机字节 |
| `Crypto.getRandomValues(typedArray)` | `TypedArray` | 原地填充整数 `TypedArray` 的 CSPRNG 随机字节（单次上限 65536 字节，超限抛 `RangeError`） |
| `Crypto.hash(type, data)` | `string` | 一步计算摘要（等同 `Checksum.compute(type, data)`） |

---

## 6. INI 配置文件与轻量 XML (`KeyFile` / `Xml`)

### 6.1 INI 配置文件 (`KeyFile`)

直接挂在 `globalThis.KeyFile`，用于读写 INI / `.desktop` / systemd unit 风格配置文件（保留注释）；除 `kf.save(path)` 为 **`[async]`** 外，其余方法均为 **`[sync]`**：

- **构造与加载/导出**：
  - `[sync]` `new KeyFile()`
  - `[sync]` `kf.loadFromFile(path): KeyFile`（返回 `this`）
  - `[sync]` `kf.loadFromData(text): KeyFile`（返回 `this`）
  - `[sync]` `kf.toData(): string`（序列化为 INI 文本）
  - `[sync]` `kf.saveSync(path): void`（同步写盘）
  - **`[async]`** `kf.save(path): Promise<void>`（异步原子替换写盘，需 `await`）
- **结构检查与删除**：
  - `kf.getGroups(): string[]` / `kf.getKeys(group): string[]`
  - `kf.hasGroup(group): boolean` / `kf.hasKey(group, key): boolean`
  - `kf.removeGroup(group): void` / `kf.removeKey(group, key): void`
- **读取（支持可选 `defaultValue`，找不到键或组时返回默认值而非抛错）**：
  - `kf.getString(group, key, defaultValue?)`
  - `kf.getInteger(group, key, defaultValue?)`（64 位整数）
  - `kf.getDouble(group, key, defaultValue?)`
  - `kf.getBoolean(group, key, defaultValue?)`
  - `kf.getStringList(group, key, defaultValue?)`
  - `kf.getIntegerList(group, key, defaultValue?)`（32 位整数数组）
  - `kf.getComment(group = null, key = null): string | null`
- **写入（全部返回 `this` 支持链式调用）**：
  - `kf.setString` / `setInteger` / `setDouble` / `setBoolean` / `setStringList` / `setIntegerList(group, key, value)`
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

### 6.2 轻量 XML 解析与序列化 (`Xml`) `[sync]`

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
  - `Xml.textOf(node: XmlElement | string): string` — 递归提取节点及其后代拼接后的纯文本内容。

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

---

## 7. 子进程管理 (`Subprocess`)

不可直接 `new Subprocess()`，请使用静态方法 `exec`（**`[async]`**）或 `spawn`（`[sync]` 启动 + **`[async]`** `wait()` 与管道流）：

- **`[async]`** `Subprocess.exec(argv: string[], options?): Promise<{ status: number, stdout: string, stderr: string }>`
  - 启动子进程并异步收集全部 `stdout`/`stderr`（UTF-8 字符串）；`status` 为退出码（若被信号终止则为 `128 + signum`）。
  - `options`（可选）：
    - `cwd?: string` — 子进程工作目录
    - `env?: Record<string, string | null>` — 覆盖环境变量（值为 `null`/`undefined` 表示取消该变量）
    - `clearEnv?: boolean` — 设为 `true` 时先清空继承环境再应用 `env`
    - `stdin?: string | ArrayBuffer | ArrayBufferView` — 一次性写入子进程标准输入并关闭 stdin 管道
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
    - **`[async]`** `proc.wait(): Promise<number>` — 异步等待退出并返回退出码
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

## 8. 哈希校验 (`Checksum`) `[sync]`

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

## 9. 文件、文件系统与热监控

### 9.1 `File`（一次性静态读写 + 流式文件句柄）

> 除 `File.replaceContents()` 为 **`[async]`** 外，其余 `File` 静态方法与 `new File()` 流式句柄方法均为 **`[sync]`**（如需真正非阻塞异步文件/管道流，请使用第 10 节 `UnixInputStream` / `UnixOutputStream`）。

- **静态常量**：`File.SEEK_SET`、`File.SEEK_CUR`、`File.SEEK_END`
- **静态方法**：
  - `[sync]` `File.readAllBytes(path): ArrayBuffer`（零拷贝封装）
  - `[sync]` `File.readAllText(path): string`（RFC 3629 严格 UTF-8 校验，允许 `/proc/<pid>/cmdline` 等含嵌入式 `\0` 的文本）
  - `[sync]` `File.writeAllBytes(path, bytes): void`（原子写，`bytes` 须为二进制类型，不接受 `string`）
  - `[sync]` `File.writeAllText(path, text): void`（原子写完整 UTF-8 文本，保留嵌入式 `\0`）
  - **`[async]`** `File.replaceContents(path, data): Promise<void>`（异步原子替换写，需 `await`，`data` 支持字符串或二进制）
  - `[sync]` `File.writeSysfs(path, data): number`（直写 `open/write/close`，专为 `/sys`、`/proc` 虚拟文件设计，返回写入字节数）
  - `[sync]` `File.mmap(path): ArrayBuffer`（内存映射返回 `ArrayBuffer`：可写文件零拷贝映射；只读文件自动降级为可写内存副本以避免写入触发段错误；0 字节文件返回空 `ArrayBuffer`）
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

### 9.2 文件系统操作 (`Fs` 与 `Fs.Dir`) `[sync]`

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

**目录迭代器 `Fs.Dir`**：
- `Fs.openDir(path)`、`new Fs.Dir(path)` 或 `Fs.Dir.open(path)`
- `dir.readName(): string | null`、`dir.rewind(): void`、`dir.close(): void`（幂等）
- 实现 `[Symbol.iterator]()`，可直接 `for (const name of dir)` 遍历（建议 `try ... finally { dir.close(); }`）。

### 9.3 异步文件监控 (`Fs.watch`) `[callback]`

- `const mon = Fs.watch(path, (eventName, changedPath, otherPath) => { ... })`
  - `eventName` 取值：`'changed'`, `'changes-done-hint'`, `'deleted'`, `'created'`, `'attribute-changed'`, `'pre-unmount'`, `'unmounted'`, `'moved'`, `'renamed'`, `'moved-in'`, `'moved-out'`, `'unknown'`。
  - 活跃期间自动保活事件循环；用完调用 `mon.cancel()`（幂等），可用 `mon.isCancelled` 查询状态。

```js
const mon = Fs.watch('/tmp/conf.d', (ev, p) => {
  console.log(`[inotify] ${ev}: ${p}`);
  if (ev === 'changes-done-hint') mon.cancel();
});
```

---

## 10. 异步流 (`Stream`) `[async]`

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
  - **`[async]`** `output.writeMemoryRegion(address: NativePointer, length: number, options?: { signal?, timeout? }): Promise<number>` — 直接写出原生内存区（异步期间务必保持指针所属内存有效）
  - **`[async]`** `output.close(): Promise<boolean>`
- **`UnixInputStream(fd, options?)` & `UnixOutputStream(fd, options?)`**（构造 `[sync]`，读写关闭 **`[async]`**）：
  - 将任意已打开的 Unix 文件描述符（管道、串口、socket 等）包装为异步流；
  - `options` 可省略或传 `{}`（默认 `autoClose: false`），或显式指定 `{ autoClose: true | false }`。

---

## 11. 网络套接字 (`Socket` / `DatagramSocket`)

- `[sync]` `Socket.tlsSupported: boolean` — 查询当前系统 GIO TLS 后端（如 `glib-networking`）是否可用（`libgumqjs` 本身零 OpenSSL 编译依赖）

### 11.1 `Socket.listen(options?)` 与 `SocketListener` `[async]`

```js
const listener = await Socket.listen({
  family: 'ipv4',       // null(默认) | 'ipv4' | 'ipv6' | 'unix'
  host: '127.0.0.1',    // IP 字面量（非域名），null 则按 family 绑定通配地址
  port: 0,              // 0 表示内核自动分配端口
  type: null,           // unix 时: 'path'(默认) | 'abstract' | 'abstract-padded' | 'anonymous'
  path: null,           // unix 套接字路径或抽象名
  backlog: 10,          // 监听队列长度
  tls: null,            // 可选 GIO TLS 服务端: { cert?|certFile?, key?|keyFile?, ca?|caFile?, authMode?: 'none'|'requested'|'required', rejectUnauthorized? }
  signal: undefined,    // 可选 AbortSignal
  timeout: undefined,   // 可选超时毫秒数
});
```

- `[sync]` `listener.port`（IP 监听时的实际端口）或 `listener.path`（Unix 监听时的路径）
- **`[async]`** `await listener.accept(options?: { signal?, timeout? }): Promise<SocketConnection>`（启用 `tls` 时自动完成异步 TLS 握手；单次取消/超时不影响后续 `accept`）
- **`[async]`** `await listener.close(): Promise<void>`

### 11.2 `Socket.connect(options)` 与 `SocketConnection` `[async]`

```js
const conn = await Socket.connect({
  family: 'ipv4',       // null | 'ipv4' | 'ipv6' | 'unix'
  host: 'localhost',    // 主机名或 IP（默认 'localhost'）
  port: 8080,           // 目标端口
  type: null,           // unix 地址类型
  path: null,           // 指定 path 时自动走 Unix 套接字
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

### 11.3 `Socket.bind(options?)` 与 `DatagramSocket` (UDP / Unix DGRAM) `[async]`

```js
const udp = await Socket.bind({
  family: 'ipv4',          // 'ipv4'(默认) | 'ipv6' | 'unix'
  host: '0.0.0.0',         // 绑定地址
  port: 0,                 // 0 自动分配端口
  path: null,              // family: 'unix' 时的套接字路径
  type: null,              // unix 地址类型
  reuseAddress: true,      // SO_REUSEADDR
  broadcast: false,        // SO_BROADCAST
  multicastLoopback: true, // IP_MULTICAST_LOOP
  multicastTtl: 1,         // [0, 255]
});
```

- `[sync]` `udp.localAddress`、`udp.port`、`udp.path`、`udp.fd`
- **`[async]`** `await udp.send(data, { host, port } | { path, type? }, options?)` 或 `await udp.send(data, host, port, options?): Promise<number>`（`data` 支持 `string`/`ArrayBuffer`/`TypedArray`/`number[]`；支持 `{ signal, timeout }`）
- **`[async]`** `await udp.receive(maxSize = 65536, options?: { signal?, timeout? }): Promise<{ data: ArrayBuffer, address: { ip, port } | { path } | null }>`
- `[sync]` `udp.setBroadcast(enabled)`、`udp.setMulticastTtl(ttl)`、`udp.setMulticastLoopback(enabled)`、`udp.joinMulticastGroup(group, iface?)`、`udp.leaveMulticastGroup(group, iface?)`
- **`[async]`** `await udp.close(): Promise<void>`

### 11.4 描述符探测辅助 `[sync]`

- `Socket.type(fd): 'tcp' | 'udp' | 'tcp6' | 'udp6' | 'unix:stream' | 'unix:dgram' | null`
- `Socket.localAddress(fd)` / `Socket.peerAddress(fd)`: `{ ip, port } | { path } | null`

### 11.4 TCP 回显服务实战样例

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

## 12. D-Bus 进程间通信 (`DBus`)

支持完整客户端调用、信号订阅/发送、服务名抢占以及同步/异步方法与属性导出。

### 12.1 获取总线连接 `[async]`

- **`[async]`** `const bus = await DBus.session(): Promise<DBusConnection>` — 连接会话总线
- **`[async]`** `const bus = await DBus.system(): Promise<DBusConnection>` — 连接系统总线
  *(重复调用会自动复用同一个 `DBusConnection` 包装实例。)*

### 12.2 客户端调用与信号订阅 `[async]` / `[callback]`

- **`[async]`** `await bus.call(busName, path, iface, method, sig = null, args = null): Promise<any>`
  - 前置校验合法 D-Bus 总线名、对象路径、接口名与方法名（非法参数立即 reject，绝不挂起）；
  - 无参调用：`sig` 与 `args` 传 `null` 或省略；
  - 返回值自动解包：0 个输出参数 -> `undefined`；1 个输出参数 -> 直接返回该值；$\ge 2$ 个输出参数 -> 返回数组 `[out0, out1, ...]`。
- **`[callback]`** `const subId = bus.subscribeSignal(sender, iface, member, path, callback): number`
  - 前 4 项均可传 `null` 表示通配；
  - `callback(payload)` 接收解包后的信号参数（0 参 `undefined`、1 参单值、多参数组）；
  - 订阅活跃期间自动保活事件循环，使用 `[sync]` `bus.unsubscribeSignal(subId): boolean` 取消。

### 12.3 导出 D-Bus 服务（`ownName` / `exportObject` / `emitSignal`）

- **`[async]`** `const nameId = await bus.ownName('org.example.Demo'): Promise<number>` — 申请总线名；`[sync]` `bus.unownName(nameId): boolean` 释放。
- `[callback]` `const expId = bus.exportObject(path, introspectionXml, handlers): number` — 按标准 D-Bus XML 导出一个或多个接口，返回导出 ID；`[sync]` `bus.unexportObject(expId): boolean` 注销。
  - `handlers` 支持按接口名分组 `{ 'org.example.Iface': { methods: {...}, properties: {...} } }` 或扁平对象；
  - 方法可直接返回值或返回 **`Promise`（`async` 方法）**；单输出参数直接返回该值，多输出参数返回数组，抛出异常会自动回复 D-Bus 错误；
  - 属性支持常量值，或 `{ get() { ... }, set(val) { ... } }` 访问器。
- `[sync]` `bus.emitSignal(dest, path, iface, name, sig?, args?): void` — 发送 D-Bus 信号（`dest = null` 表示广播）。

### 12.4 GVariant ↔ JS 类型映射与常见陷阱

| D-Bus 签名 | 方向：D-Bus -> JS | 方向：JS -> D-Bus | 注意事项 |
| :--- | :--- | :--- | :--- |
| `b` | `boolean` | `boolean` | — |
| `y`, `n`, `q`, `i`, `u`, `d` | `number` | `number` | 整数字段按目标位宽截断 |
| `x`, `t` | `number` 或 `BigInt` | `number` / `BigInt` / `Int64` / `UInt64` | 安全整数范围内返 `number`，超出 $\pm(2^{53}-1)$ 自动返精确 `BigInt`；超 64 位范围将拒收 |
| `s`, `o`, `g` | `string` | `string` | **`o` 必须是合法对象路径（如 `'/a/b'`），`g` 必须是合法签名；均拒绝嵌入 `\0` 字节** |
| `ay` | `ArrayBuffer` | `ArrayBuffer` / `TypedArray` / `DataView` / `number[]` / `string` | 返回独立拷贝的 `ArrayBuffer`，可安全读写 |
| `as`, `ai`, `a*` | `Array` | `Array` | **传单个数组参数时须再包一层数组**：例如 `call(..., 'as', [['a', 'b']])`！ |
| `a{*}` | 普通 JS 对象 `{ k: v }` | 普通 JS 对象 | 支持字符串/路径/签名键（`a{s*}`、`a{o*}`）及数值/布尔键字典（`a{i*}`、`a{u*}`、`a{x*}`、`a{t*}` 等） |
| `v` (variant) | 自动拆箱为内层 JS 值 | `bool -> b`；32 位整数 -> `i`；53 位安全整数 -> `x`；其余数值（含 `-0.0`）-> `d`；`BigInt`/`Int64`/`UInt64`/`NativePointer` -> `x`/`t`；`Array -> av`；`ArrayBuffer`/`TypedArray`/`DataView` -> `ay`；普通对象 -> `a{sv}`；其余 -> `s` | 拒绝 `null`/`undefined`、已分离（detached）缓冲区与含 `\0` 的键/字符串；自动递归封箱/拆箱（内置 64 层深度防循环引用） |
| `( ... )` | `Array` | `Array` | **顶层仅含单个结构体参数 `(su)` 时须使用外层参数元组签名 `'((su))'`**，例如 `call(..., '((su))', [['k', 1]])`（因为单层 `'(su)'` 表示两个参数 `s` 与 `u`） |

### 12.5 D-Bus 服务端 + 客户端完整样例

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

## 13. SQLite 数据库（可选编译） `[sync]`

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
    - `bindInteger(index, value)`（支持 `number`/`BigInt`/`Int64`）
    - `bindFloat(index, value)`
    - `bindText(index, value)`
    - `bindBlob(index, bytes)`（支持 `ArrayBuffer`/`TypedArray`/`number[]`/`string`，含 0 字节 `BLOB`）
    - `bindNull(index)`
  - 执行：`stmt.step(): any[] | null`（有行返回列值数组，结束返回 `null`）、`stmt.reset(): void`（重置以便再次绑定执行）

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

## 14. 与 Frida JS API 的快速差异对照

如果你熟悉 Frida，以下清单可以让你在 10 秒内掌握 GumQJS 的定位差异：

| 类别 | 现状说明 |
| :--- | :--- |
| **完全保留（高度兼容 Frida）** | `Script.{evaluate,load,nextTick,pin,unpin,bindWeak,unbindWeak,registerSourceMap}`、`SourceMap`、`Int64`/`int64`、`UInt64`/`uint64`、`NativePointer`/`ptr`/`NULL`、`ArrayBuffer.{wrap,unwrap}`、`Memory.{alloc,copy,dup,allocUtf8String,allocUtf16String}`、`Module.{load,findGlobalExportByName,getGlobalExportByName,findExportByName,getExportByName}`、`NativeFunction`、`SystemFunction`、`NativeCallback`、`File`、`IOStream`/`InputStream`/`OutputStream`/`UnixInputStream`/`UnixOutputStream`、`Socket`/`SocketListener`/`SocketConnection`、`Checksum`、`SqliteDatabase`、`console`、`hexdump`、`setTimeout`/`setInterval`/`setImmediate` |
| **GumQJS 新增（面向 Linux 系统脚本与嵌入式宿主）** | `Cli`（零依赖命令行解析）、`TextEncoder`/`TextDecoder`、`sleep(ms)`、本地磁盘相对 ES Module `import` + `import.meta.{url,dirname}`、`#!/usr/bin/env gqjs` Shebang 直跑、`Fs`（17 项文件系统 API + `Fs.Dir` + `Fs.openDir` + `Fs.watch`）、`Path`（路径拼接规范化 + XDG 目录）、`Process`（`getPid`/`getTid`/`getCwd`/`chdir`/环境变量/`getArgs`/`getScriptPath`/`exit`/`setExitCode`/`getExitCode`/`getStdin`/`getStdout`/`getStderr`/`isTty`/`onSignal`/`sdNotify`）、`System`（宿主机信息/时钟/`which`/`formatSize`）、`Base64`、`Crypto`（`randomUUID`/`hash`）、`KeyFile`、`Subprocess.{exec,spawn,shellQuote,parseArgv}`（含 `{cwd,env,clearEnv,stdin,stdout,stderr}` 管道流）、`DBus`/`DBusConnection`、`File.{replaceContents,writeSysfs,mmap}`、以及面向 C 宿主的显式循环/多线程 `GumQjsVm` + `GumQjsFuncDef` + 四阶段 `GumQjsBindingDef` |
| **刻意移除（不再属于本项目范围）** | 旧杂烩 `GLib` 全局对象、以及 Frida 逆向插桩对象：`Frida`、`rpc`、`send`、`recv`、Frida 逆向 `Process.*`（如 `enumerateThreads`/`enumerateModules`）、`Thread`、`Interceptor`、`Stalker`、`CModule`、`Kernel`、`ObjC`、`Java`、`Swift`、`Worker`、`DebugSymbol`、`ApiResolver`、`Instruction`、`Memory.{scan,protect,patchCode,allocAnsiString}`、`NativePointer.{sign,strip,blend,readVolatile,writeVolatile}`、`Module.{ensureInitialized,findSymbolByName}` |
