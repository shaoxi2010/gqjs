# Binding 编程规划与全部 API 实现详解

本文档分为两大部分：
1. **Binding 编程规划与工程规范**：面向新增或重构原生绑定的开发者，完整说明目录分层、生命周期、宏体系、共享参数解析与 GVariant 引擎、对象托管与异步操作模型；
2. **现有全部 Binding 模块的逐项实现详解**：拆解项目中每一组公开 JS API 在 C 层与 `runtime/core.js` 层究竟是如何实现的。

---

## 第一部分：Binding 编程规划与工程规范

### 1.1 目录与职责分层规划

所有原生绑定位于 `bindings/` 目录，按能力域划分为 4 个子目录，并在 `meson.build` 中按组编入 `libgumqjs`：

| 目录 | 定位 | 暴露的顶层 JS 命名空间 / 类 | 依赖约束 |
| :--- | :--- | :--- | :--- |
| `bindings/glib/` | 进程、信号、宿主机系统、路径、配置、XML、子进程、编解码与哈希 | `Process`（含 `SignalWatcher`）、`System`、`Path`、`TextEncoder`/`TextDecoder`、`Base64`、`KeyFile`、`Xml`、`Subprocess`、`Checksum`/`Crypto` | `glib-2.0`、`gio-2.0`、`gio-unix-2.0` |
| `bindings/io/` | 文件句柄、文件系统、inotify 监控、异步流与套接字（含 TLS / 数据报） | `File`、`Fs`（含 `Fs.Dir`、`Fs.watch`）、`IOStream` / `Unix*Stream`、`Socket` / `DatagramSocket` | POSIX + `gio-2.0`、`gio-unix-2.0`（**零依赖 `bindings/glib/`**） |
| `bindings/dbus/` | D-Bus 客户端/服务端与类型化 GVariant 编组 | `DBus`、`DBusConnection` | `gio-2.0` + 共享 `gumquickvariant` |
| `bindings/storage/` | 嵌入式结构化存储（条件编译） | `SqliteDatabase`、`SqliteStatement`、`GumMemoryVfs` | 可选 `sqlite3` (`-DHAVE_SQLITE`) |

> **JS 命名空间规划原则**：
> - **彻底按功能域划分，不把 C 库名（如 `GLib`）泄漏到 JS 表面**；
> - **参照 Rust `std::fs` / `std::fs::File` 分离职责**：`File` 专注文件句柄与一次性/原子内容读写、`writeSysfs`、`mmap`；`Fs` 专注目录、元数据 `stat`、链接、权限、复制与 `Fs.watch`；
> - **所有系统/进程/路径查询统一方法调用风格**（`Process.getPid()` / `Process.getTid()` / `Process.getCwd()`、`System.getHostName()` / `System.getCpuCount()`、`Path.getTmpDir()`）；
> - **异步操作采用“C 层下划线回调原语 + `runtime/core.js` Promise 包装”**两层解耦（例如 `File._replaceContents` -> `File.replaceContents`，`Subprocess._exec` -> `Subprocess.exec`）。

---

### 1.2 Binding 四阶段生命周期与精确顺序

每个内置 Binding 结构体都直接内嵌在 `GumQuickVm`（`gumqjs/core/gumquickvm.c`）中，**外部宿主通过 `GumQuickBindingDef` 注册的原生类也严格复用完全相同的四阶段协议**：

| 阶段 | 调用时机 | 是否在 `GumQuickScope` 内 | 核心职责 |
| :--- | :--- | :---: | :--- |
| **1. `_init(self, ns, core)`** | `gum_quick_vm_do_init_context()` | 是 | 分配本 `JSRuntime` 专属 `JSClassID`、创建原型/构造函数、挂接命名空间、初始化容器与 `GumQuickObjectManager` |
| **2. `_flush(self)`** | `gum_quick_vm_do_start_unload()`（VM 开始卸载） | 是 | 取消所有进行中的异步 `GCancellable`（`_gum_quick_object_manager_flush`），注销外部事件源（SignalWatcher/FileMonitor/DBus）并**释放全部持有的强引用 `JSValue`** |
| **3. `_dispose(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeContext` 之前） | 是 | 兜底清理剩余对 `JSValue` / `JSContext` 的引用（防止跳过 `_flush` 直接销毁上下文时触发 QuickJS GC 断言） |
| **4. `_finalize(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeRuntime` 之后） | **否** | 释放纯 C 资源（`GHashTable`、`GPtrArray`、取消注册 `GumMemoryVfs` 等）；**严禁再访问 `JSContext`/`JSValue`** |

**当前精确初始化顺序**（`gumqjs/core/gumquickvm.c`，注意依赖关系）：
```text
Core -> File -> Checksum(+Crypto) -> Stream -> Socket(依赖 Stream)
     -> Database(HAVE_SQLITE) -> Glib(Process/Signal/System/Path/Encoding+Base64/KeyFile/Xml)
     -> Fs(独立顶层 Fs + Fs.Dir) -> FileMonitor(挂 Fs.watch，依赖 Fs)
     -> Subprocess -> DBus -> [外部宿主 GumQuickBindingDef]
```
`_flush` / `_dispose` / `_finalize` 按相反顺序执行，确保依赖方先于被依赖方清理。

---

### 1.3 宏体系与统一参数解析器（`_gum_quick_args_parse` / `gum_quick_call_parse_args`）

#### 1.3.1 内部声明与定义宏（`gumqjs/core/gumquickmacros.h`）

内置 `bindings/` 统一使用 `GUMJS_DECLARE_*` / `GUMJS_DEFINE_*` 宏族：
- `GUMJS_DEFINE_CONSTRUCTOR(fn)` / `GUMJS_DEFINE_FUNCTION(fn)`：自动取出 `core = JS_GetContextOpaque(ctx)`，初始化并在返回前销毁 `GumQuickArgs args`；
- `GUMJS_DEFINE_GETTER(fn)` / `GUMJS_DEFINE_SETTER(fn)`：自动传入 `core`；
- `GUMJS_DEFINE_FINALIZER(fn)` / `GUMJS_DEFINE_GC_MARKER(fn)`：从 `JS_GetRuntimeOpaque(rt)` 取出 `core`；
- `GUMJS_DEFINE_CALL_HANDLER(fn)`：用于可调用类对象（如宿主构造器类）。

外部宿主通过 `GumQuickCall` 调用 `gum_quick_call_parse_args(call, fmt, ...)`，底层直接复用 `_gum_quick_args_parse_va()`，与内置 Binding **100% 共享同一份格式语法与自动内存回收逻辑**。

#### 1.3.2 全格式符速查（`gumqjs/core/gumquickvalue.c`）

| 格式符 | C 输出类型 | 接受的 JS 输入 | 自动内存管理 |
| :--- | :--- | :--- | :--- |
| `i` / `u` | `gint *` / `guint *` | `number` 或范围内 `BigInt` | 无 |
| `q` / `q~` | `gint64 *` | `number`、`BigInt`（`~` 额外支持十进制/`0x` 字符串） | 无 |
| `Q` / `Q~` | `guint64 *` | 非负 `number`、`BigInt`（`~` 额外支持字符串） | 无 |
| `z` / `Z` | `gssize *` / `gsize *` | `number`、`BigInt`（`Z` 要求非负） | 无 |
| `n` | `gdouble *` | `number` 或 `BigInt` | 无 |
| `t` | `gboolean *` | **严格 `boolean`** | 无 |
| `s` / `s?` | `const char **` | 严格 `string`（`?` 允许 `null`） | 自动在 `args_destroy` 中 `JS_FreeCString` |
| `B` / `B?` | `GBytes **` | `ArrayBuffer`、`TypedArray`/`DataView`、`number[]`（`< 100 MiB`） | 自动 `g_bytes_unref`（需跨调用保留请调 `_steal_bytes` 或 `g_bytes_ref`） |
| `B~` / `B~?` | `GBytes **` | 同 `B` + UTF-8 `string` | 同上 |
| `G` / `G?` | `GVariant **` | 任意可转换为 `GVariant` 的 JS 值（基于共享 `gumquickvariant`；`?` 允许 `null`/`undefined` 返回 `NULL`） | 自动 `g_variant_unref`（需保留请调 `_steal_variant` 或 `g_variant_ref`） |
| `O` / `O?` | `JSValue *` | 非 `null` 对象（`?` 允许 `null`） | 借用（未 dup） |
| `A` / `A?` | `JSValue *` | `Array` | 借用 |
| `V` / `V?` | `JSValue *` | 对象或字符串 | 借用 |
| `v` | `JSValue *` | 任意 `JSValue` | 借用 |
| `F` / `F?` | `JSValue *` | 严格 `Function`（`?` 允许 `null`） | 借用（异步保存须 `JS_DupValue` 或 `gum_quick_call_dup_callback`） |
| `F{a,b?}` | 多个 `JSValue *` | 从回调配置对象提取命名函数属性（`?` 表示可选，缺省返回 `JS_NULL`） | 自动追踪释放临时属性值 |
| `\|` | *(分隔符)* | 之后参数全部可选；遇到 `undefined` 即刻停止解析后续参数 | — |

---

### 1.4 类注册、对象托管与异步操作模型

#### 1.4.1 动态 `JSClassID` 与单层子类注册
由于项目支持多 `JSRuntime` 隔离（含多线程每线程独立 VM），**严禁**将 `JSClassID` 定义为全局静态变量，必须存放在 Binding 结构体中：
- 内部 Binding：`_gum_quick_create_class(ctx, &def, core, &self->cls, &proto)` / `_gum_quick_create_subclass(...)`
- 外部宿主 `GumQuickBindingDef`：`gum_quick_vm_create_class(vm, &def, &cls, &proto)` / `gum_quick_vm_create_subclass(...)` + `gum_quick_vm_define_funcs(vm, proto, ...)` + `gum_quick_vm_new_constructor(...)`
- **注意**：`JS_SetClassProto` 已接管 `proto` 所有权，因此 `out_proto` 是**借用引用**，切勿对其调用 `JS_FreeValue`。

#### 1.4.2 两种 C 对象所有权模式
1. **轻量句柄直管模式**（无异步挂起操作的同步对象，如 `KeyFile`、`Checksum`、`File`、`Fs.Dir`、`SqliteDatabase`）：
   - `JS_SetOpaque(obj, native_ptr)`，在 `JSClassDef.finalizer` 中释放 `native_ptr`。
2. **`GumQuickObjectManager` 托管模式**（支持异步取消、并发串行化、卸载排空的 GObject，如 `IOStream`、`SocketListener`、`SocketConnection`、`DatagramSocket`、`Subprocess`、`DBusConnection`）：
   - `_gum_quick_object_manager_add(mgr, ctx, wrapper, gobject_handle)` 以 `handle` 指针为键查重（同一底层 `GObject *` 不可重复 `add`，单例需先 `_lookup()`），通过原生 `JSClassDef.finalizer = _gum_quick_object_finalize`（对 JS 不可见的 C 层 opaque）自动随 GC 释放 `cancellable` 与 `handle`；可覆盖 `handle_destroy` 在 GC 时做额外清理（如 `Subprocess` 强杀残留子进程）。

#### 1.4.3 异步操作规范（`GumQuickObjectOperation` / `GumQuickModuleOperation`）

```c
typedef struct {
  GumQuickModuleOperation parent;
  gchar * path;
  GBytes * data;
} MyAsyncOp;

MyAsyncOp * op = _gum_quick_module_operation_new (MyAsyncOp, module, cb,
    my_op_start, my_op_dispose);
op->path = g_strdup (path);
op->data = _gum_quick_args_steal_bytes (args, bytes);
_gum_quick_module_operation_schedule (op);
```

- 需等待其他对象操作空闲后再执行（如 `IOStream.close()` 等 `input`/`output` 结束）时使用 `_gum_quick_object_operation_schedule_when_idle(op, deps)`；
- 在 `gumqjs/runtime/core.js` 中用 `promisifyCancelable` 包装为支持 `{ signal, timeout }` 的 `Promise`（带 `propName` 时自动在失败错误上附带 `partialData`/`partialSize`）。

#### 1.4.4 新增一个内置 Binding 的端到端 Checklist

1. 在 `bindings/<domain>/` 创建 `gumquick<name>.h/.c`，定义结构体与四阶段钩子（或若为应用专属扩展，直接通过公开 `GumQuickBindingDef` 注册，无需改动引擎源码）；
2. 将源文件加入 `meson.build` 对应分组；
3. 在 `gumqjs/core/gumquickvm.c` 的 `GumQuickVm` 结构体、`do_init_context`、`do_start_unload`、`do_destroy_context` 与 `has_pending_activity` 接入四阶段钩子；
4. 若有异步原语或迭代器扩展，在 `gumqjs/runtime/core.js` 添加封装；
5. 在 `tests/engine/` 添加端到端测试并加入 `meson.build`。

---

## 第二部分：现有全部 Binding 模块逐项实现详解

### 2.1 `Core` 核心原语、ESM 加载器与共享 `GumQuickVariant`（`gumqjs/core/` + `runtime/*.js`）

- **挂接点**：根原语（`_setTimeout`/`_setInterval`/`clearTimeout`/`clearInterval`/`_setTimerKeepAlive`/`_createCancellable`/`gc`/`_emitLog`/`_emitError`/`_setUnhandledExceptionCallback`）、`Script`（`runtime`/`version`/`evaluate`/`load`/`nextTick`/`pin`/`unpin`），以及由 `GumQuickObjectManager` 共享的原生 `JSClassDef.finalizer`（`_gum_quick_object_finalize`）。
- **关键实现**：
  - **定时器与单次操作取消**：`GumQuickScheduledCallback` 封装 `g_idle_source_new`/`g_timeout_source_new`（支持 `keep_alive` 控制，供 `AbortSignal.timeout` 按需保活），统一在 `_gum_quick_scope_perform_pending_io()` attach 到 `js_context`；`_createCancellable` 返回带 `.cancel()`/`.isCancelled` 的 `Cancellable` 对象，将 JS `AbortSignal` 级联映射到底层 `GCancellable`。
  - **类型化日志/错误通道**：`console.*` 与 `error-handler.js` 直调 `_emitLog` / `_emitError`，零 JSON 序列化；`error-handler.js` 定制 V8 兼容的 `Error.prepareStackTrace`（格式化 quickjs-ng `CallSite[]` 堆栈与行列号）。
  - **共享 `GVariant <-> JS` 引擎（`gumquickvariant.{h,c}`）**：公开 `gum_quick_variant[_take]_to_js`（64 位超安全整数自动保真为 `BigInt`）与动态 `gum_quick_js_to_variant`（64 层循环引用保护、严格 `BigInt` 十进制范围校验、`maybe` 保真容器内 `null`、`ArrayBuffer`/`TypedArray`/`DataView`、拒绝已分离缓冲区与含 `\0` 字典键），同时提供内部类型化 `_gum_quick_js_to_variant_typed` 专供 D-Bus（严格校验 `o`/`g`/`s`、拒绝嵌入式 `\0`、支持 `a{is}`/`a{xs}`/`a{ts}` 等非字符串键字典与对齐动态规则的嵌套 `v`）。
  - **独立 ESM / 字节码加载器（`gumquickesm.{h,c}`）**：首行 `#!` 直接复用上游 `quickjs-ng` 原生 ES2023 Hashbang 解析（零拷贝保留行号）；模块规范化器优先查虚拟 `es_assets`，未命中时按相对/绝对路径在磁盘查找（自动补全 `.js`/`.mjs` 与目录 `index.js`/`index.mjs` 并经 `realpath` 去重确保 ESM 单例），同时注入 `import.meta.url` 与 `import.meta.dirname`；内置运行时经 `gum_es_program_load_runtime()` 同步加载。
  - **内建运行时扩展（`gumqjs/runtime/`）**：包含 `core.js`（异步 `promisify` 包装、`sleep(ms, opts?)` 与延迟缓存的 `Process.getStdin`/`getStdout`/`getStderr`）、`abort.js`（零 DOM 依赖 `AbortController`/`AbortSignal`）、`console.js` 与 `error-handler.js`；应用层命令行解析器 `js/cli.js` 已拆分为独立 ES 模块，不耦合核心运行时。

### 2.2 `Process` / `System` / `Path` / 编解码（`bindings/glib/` 按功能域分文件）

- **挂接点**：`gumquickglib.{h,c}` 仅作为薄协调层（提供 `_init`/`_flush`/`_dispose`/`_finalize` 生命周期转发与公共 `_gum_quick_define_namespace` / `_gum_quick_strv_to_js_array`），各功能命名空间独立成文件：
  - `Process`（`bindings/glib/gumquickprocess.c`）：`getPid`/`getTid`/`getCwd`/`chdir`/`getName`/`setName`/`getenv`/`setenv`/`unsetenv`/`listenv`/`sdNotify`、`getArgs`/`getScriptPath`、宿主安全退出 `exit`/`setExitCode`/`getExitCode`（使用 `JS_SetUncatchableError` + 退出通知，绝不调用 libc `exit()`）、`isTty`（以及由 `gumquicksignal.c` 挂接的 `onSignal`、`core.js` 挂接的 `getStdin`/`getStdout`/`getStderr`）；
  - `System`（`bindings/glib/gumquicksystem.c`）：`getHostName`/`getUserName`/`getRealName`/`getCpuCount`/`getOsInfo`/`which`/`getMonotonicTime`/`getRealTime`/`formatSize`；
  - `Path`（`bindings/glib/gumquickpath.c`）：`join`/`basename`/`dirname`/`isAbsolute`/`canonicalize` 与 8 个标准/XDG `get*Dir(s)` 方法；
  - `TextEncoder` / `TextDecoder` / `Base64`（`bindings/glib/gumquickencoding.c`）：纯 C 原生类实现 WHATWG UTF-8 编解码（复用 `gumqjs/core/gumquickvalue.c` 统一的 64 位 SWAR `_gum_quick_utf8_validate` 校验引擎、零拷贝输入视图、`encodeInto` 直接写入 `Uint8Array` 与 3 字节内联流式缓冲，兼容嵌入式 `\0` 与 Unicode 非字符）及 `Base64.{encode,decode}`。

### 2.3 Unix 信号 `SignalWatcher`（`bindings/glib/gumquicksignal.c`）

- **挂接点**：`Process.onSignal(sig, cb)`，返回不暴露构造器的 `SignalWatcher` 实例（`isCancelled` 只读属性 + 幂等 `cancel()`）。
- **实现**：`parse_unix_signal()` 同时支持信号名（`'SIGHUP'`/`'SIGINT'`/`'SIGTERM'`/`'SIGUSR1'`/`'SIGUSR2'`/`'SIGWINCH'`）与数字编号。内部按 6 个支持信号维护固定 `GumQuickSignalSlot` 槽位（同信号多监听器共用 1 个 `g_unix_signal_source_new` 并按注册顺序派发），通过原子 `signal_active_counts`/`signal_dispatch_counts` 同步纳入 `has_pending_activity` 保活与 `gum_quick_vm_has_signal_handler()` 线程安全查询（供 `gqjs` CLI 按 Node.js 语义将 `SIGINT`/`SIGTERM` 让渡给活跃 JS 监听器）；回调严格返回 `false`、调用 `watcher.cancel()` 或 VM `_flush` 时安全解绑。

### 2.4 `KeyFile` 与 `Xml`（`bindings/glib/gumquickkeyfile.c`、`gumquickxml.c` + `core.js`）

- **`KeyFile` 挂接点**：`globalThis.KeyFile`（支持 `new KeyFile()`）。`opaque` 存 `GKeyFile *`（保留注释），全部 `get*` 支持可选第 3 参默认值，`set*` 链式返回 `this`；异步 `save(path)` 经 `GumQuickModuleOperation` 调 `g_file_replace_contents_bytes_async` 原子写盘。
- **`Xml` 挂接点**：`globalThis.Xml`（纯 C 命名空间，零外部依赖，直接基于 GLib `GMarkupParseContext`）。提供 `parse`/`parseFile`（树形 `{ name, attributes, children }` 解析，合并相邻文本片段、O(1) 重复属性校验、防 `__proto__` 原型污染与最大深度护栏）、`parseStream`（SAX 风格事件流，支持 `passthrough` 注释/PI 透传与 JS 回调异常无损中止透传）、`stringify`（自动区分叶文本/混合内容/容器缩进与属性控制符转义）、`escape` 及 `find`/`findAll`/`textOf` 查询辅助。

### 2.5 `Subprocess`（`bindings/glib/gumquicksubprocess.{h,c}` + `core.js`）

- **挂接点**：`globalThis.Subprocess`（禁止 `new`）。基于 `GSubprocessLauncher` 提供 `spawn(argv, options?)`（支持 `{ cwd, env, clearEnv, stdin, stdout, stderr }`，stdio 可选 `'inherit'`/`'pipe'`/`'null'`/`'merge'`，并通过 `_gum_quick_stream_wrap_{input,output}` 复用 `GumQuickStream` 暴露只读属性 `proc.stdin`/`stdout`/`stderr`）、`exec(argv, options?)`（Promise 收集 `status`/`stdout`/`stderr`，支持 `{ cwd, env, clearEnv, stdin }`）、以及静态 Shell 工具 `shellQuote(str)`、`parseArgv(cmd)`。`spawn` 实例由 `GumQuickObjectManager` 托管，GC 或 `_flush` 时自动 `g_subprocess_force_exit()` 防孤儿进程。

### 2.6 `Checksum` 与 `Crypto`（`bindings/glib/gumquickchecksum.{h,c}`）

- **挂接点**：`globalThis.Checksum` 与 `globalThis.Crypto`（纯 C 直接挂接 `Crypto.randomUUID`、`Crypto.randomBytes`、`Crypto.getRandomValues` 与 `Crypto.hash`）。支持 `sha256`/`sha384`/`sha512`/`sha1`/`md5` 一步计算、流式 `update`/`copy`/`peekString`/`peekDigest`/`getString`/`getDigest`、密码学安全随机字节及随机 UUIDv4。

### 2.7 `File`（`bindings/io/gumquickfile.{h,c}` + `core.js`）

- **挂接点**：`globalThis.File`（含 `SEEK_SET`/`SEEK_CUR`/`SEEK_END`）。专注文件句柄（`new File(path, mode)` 封装 C `FILE*`）与一次性/原子内容 I/O（`readAllBytes`/`readAllText`/`writeAllBytes`/`writeAllText`/`replaceContents`/`writeSysfs`/`mmap`）。

### 2.8 `Fs` 与 `Fs.Dir`（`bindings/io/gumquickfs.{h,c}` + `core.js`）

- **挂接点**：独立顶层 `globalThis.Fs`（含 `Fs.Dir` 类与 `Fs.openDir` 快捷工厂，零依赖 `bindings/glib/`）。
- **实现**：18 项同步文件系统操作（`listDir`/`openDir`/`mkdir`/`mkdtemp`/`rmdir`/`exists`/`isFile`/`isDir`/`isSymlink`/`isExecutable`/`stat`/`unlink`/`remove`/`rename`/`copyFile`/`chmod`/`readLink`/`symlink`）；`Fs.Dir` 封装 `GDir *`，`core.js` 挂接 `Symbol.iterator` 支持 `for..of`。

### 2.9 `FileMonitor`（`bindings/io/gumquickfilemonitor.{h,c}`）

- **挂接点**：挂接在 `Fs.watch(path, cb)`，返回带 `isCancelled` / `cancel()` 的 `FileMonitor` 实例（零依赖 `bindings/glib/`）。内部通过 `g_file_monitor(..., WATCH_MOVES)` 映射 12 种事件，登记在 `self->monitors` 纳入 `has_pending_activity` 保活。

### 2.10 `Stream` 异步流族（`bindings/io/gumquickstream.{h,c}` + `core.js`）

- **挂接点**：`IOStream`、`InputStream`、`OutputStream`、`UnixInputStream`、`UnixOutputStream`。全部由 `GumQuickObjectManager` 托管，读写关闭经 `GumQuickObjectOperation` 异步执行（支持单次 `{ signal, timeout }` 级联取消），`readAll`/`writeAll` 失败时通过 `promisifyCancelable` 附带 `partialData`/`partialSize`；并提供内部包装辅助 `_gum_quick_stream_wrap_input` / `_gum_quick_stream_wrap_output` 供 `Subprocess` 管道复用。

### 2.11 `Socket` 网络套接字族（`bindings/io/gumquicksocket.{h,c}`、`gumquicktls.c`、`gumquickdatagram.c` + `core.js`）

- **挂接点**：`Socket`、`SocketListener`、`SocketConnection`（继承 `IOStream`）、`DatagramSocket`。支持 IPv4/IPv6/Unix（含抽象名）TCP 监听与连接（含零 OpenSSL 编译依赖的 GIO TLS 客户端/服务端）、UDP/Unix 数据报（含广播与多播组）以及同步描述符探测 `type`/`localAddress`/`peerAddress`。

### 2.12 `DBus` 与 `DBusConnection`（`bindings/dbus/gumquickdbus.{h,c}` + `core.js`）

- **挂接点**：`globalThis.DBus`、`globalThis.DBusConnection`。纯基于 `GDBusConnection`：单例连接查重复用；`call`/`ownName`/`subscribeSignal`/`exportObject`/`emitSignal` 入口前置校验总线名/对象路径/接口名/成员名，避免非法参数触发 `g_return_if_fail` 挂起；`subscribeSignal`/`ownName`/`exportObject` 均纳入 `has_pending_activity` 并在 `_flush` 清理；导出方法支持 `async`/`Promise` 异步回复；所有 GVariant 编组直接复用共享的 `gum_quick_variant_to_js` 与 `_gum_quick_js_to_variant_typed`（消除重复实现）。

### 2.13 `SqliteDatabase`、`SqliteStatement` 与 `GumMemoryVfs`（`bindings/storage/`）

- **挂接点**：`HAVE_SQLITE` 条件编译，暴露 `SqliteDatabase`。每 VM 注册独立互斥锁保护的 `GumMemoryVfs` 支持 `openInline()`/`dump()`，全同步参数绑定与列元数据读取。

### 2.14 宿主统一绑定桥与原生 `.so` 模块（`gumqjs/core/gumquickvm.h` + `gumquickhost.c` / `gumquickeval.c`）

- **挂接点**：按 VM 实例动态注册函数表（`GumQuickFuncDef`）、四阶段原生类绑定（`GumQuickBindingDef`）以及可按需加载的原生 `.so` 扩展模块（`GumQuickModuleDef` / `GUM_QUICK_MODULE` / `GUM_QUICK_MODULE_DEFINE`）。
- **实现**：
  - 所有宿主函数通过单一 `gum_quick_vm_trampoline` 构造 `GumQuickCall` 并复用 `_gum_quick_args_parse_va()`；
  - `gum_quick_vm_create_class`/`create_subclass`/`define_funcs`/`new_constructor`（独立 `host_ctor_class` 强制 `new` 调用）/`gum_quick_call_new_instance`（按 `new.target.prototype` 分配实例以支持 ES6 `class Sub extends HostClass`）/`unwrap` 让外部类与内置 Binding 在行为和内存安全上完全一致；
  - 原生 `.so` 模块通过 `gum_quick_vm_set_native_module_policy`（`DISABLED` / `ALLOWLIST` / `ALLOW_ALL`）、`gum_quick_vm_add_native_module_dir` 与 `gum_quick_vm_load_native_module` 管理，先校验 ABI 与描述符符号后再 `RTLD_NODELETE` 驻留，并按 VM 独立执行 `init`/`flush`/`dispose`/`finalize` 四阶段协议；
  - 另提供 `gum_quick_vm_set_args`、`gum_quick_vm_set_script_path`、`gum_quick_vm_get_exit_code`、`gum_quick_vm_has_signal_handler` 将脚本参数、宿主安全退出码与信号监听状态透传给宿主；
  - 所有跨线程操作依据 `owner_thread` 自动路由到 VM 绑定的 `GMainContext`，确保严格单线程亲和。
