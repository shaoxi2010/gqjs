# Binding 编程规划与全部 API 实现详解

本文档分为两大部分：
1. **Binding 编程规划与工程规范**：面向新增或重构原生绑定的开发者，完整说明目录分层、生命周期、宏体系、共享参数解析与 GVariant 引擎、对象托管与异步操作模型；
2. **现有全部 Binding 模块的逐项实现详解**：拆解项目中每一组公开 JS API 在 C 层与 `runtime/core.js` 层究竟是如何实现的。

---

## 第一部分：Binding 编程规划与工程规范

### 1.1 目录与职责分层规划

所有原生绑定位于 `bindings/` 目录，按能力域划分为 5 个子目录，并在 `meson.build` 中按组编入 `libgumqjs`：

| 目录 | 定位 | 暴露的顶层 JS 命名空间 / 类 | 依赖约束 |
| :--- | :--- | :--- | :--- |
| `bindings/native/` | 底层内存、动态库符号与 FFI 基础设施 | `Memory`、`Module` | POSIX `dlopen`/`dlsym` + `GumQuickCore` |
| `bindings/glib/` | 进程、信号、宿主机系统、路径、配置、XML、子进程、编解码与哈希 | `Process`（含 `SignalWatcher`）、`System`、`Path`、`TextEncoder`/`TextDecoder`、`Base64`、`KeyFile`、`Xml`、`Subprocess`、`Checksum`/`Crypto` | `glib-2.0`、`gio-2.0`、`gio-unix-2.0` |
| `bindings/io/` | 文件句柄、文件系统、inotify 监控、异步流与套接字 | `File`、`Fs`（含 `Fs.Dir`、`Fs.watch`）、`IOStream` / `Unix*Stream`、`Socket` | POSIX + `gio-2.0`、`gio-unix-2.0`（**零依赖 `bindings/glib/`**） |
| `bindings/dbus/` | D-Bus 客户端/服务端与类型化 GVariant 编组 | `DBus`、`DBusConnection` | `gio-2.0` + 共享 `gumquickvariant` |
| `bindings/storage/` | 嵌入式结构化存储（条件编译） | `SqliteDatabase`、`SqliteStatement`、`GumMemoryVfs` | 可选 `sqlite3` (`-DHAVE_SQLITE`) |

> **JS 命名空间规划原则**：
> - **彻底按功能域划分，不把 C 库名（如 `GLib`）泄漏到 JS 表面**；
> - **参照 Rust `std::fs` / `std::fs::File` 分离职责**：`File` 专注文件句柄与一次性/原子内容读写、`writeSysfs`、`mmap`；`Fs` 专注目录、元数据 `stat`、链接、权限、复制与 `Fs.watch`；
> - **所有系统/进程/路径查询统一方法调用风格**（`Process.getPid()` / `Process.getTid()` / `Process.getCwd()`、`System.getHostName()` / `System.getCpuCount()`、`Path.getTmpDir()`）；
> - **异步操作采用“C 层下划线回调原语 + `runtime/core.js` Promise 包装”**两层解耦（例如 `File._replaceContents` -> `File.replaceContents`，`Subprocess._exec` -> `Subprocess.exec`）。

---

### 1.2 Binding 四阶段生命周期与精确顺序

每个内置 Binding 结构体都内嵌在 `GumQjsScript`（`gumqjs/core/gumqjsscript.c`）中，**外部宿主通过 `GumQjsBindingDef` 注册的原生类也严格复用完全相同的四阶段协议**：

| 阶段 | 调用时机 | 是否在 `GumQuickScope` 内 | 核心职责 |
| :--- | :--- | :---: | :--- |
| **1. `_init(self, ns, core)`** | `gum_qjs_script_create_context()` | 是 | 分配本 `JSRuntime` 专属 `JSClassID`、创建原型/构造函数、挂接命名空间、初始化容器与 `GumQuickObjectManager` |
| **2. `_flush(self)`** | `gum_qjs_script_try_unload()`（脚本开始卸载） | 是 | 取消所有进行中的异步 `GCancellable`（`_gum_quick_object_manager_flush`），注销外部事件源（SignalWatcher/FileMonitor/DBus）并**释放全部持有的强引用 `JSValue`** |
| **3. `_dispose(self)`** | `gum_qjs_script_destroy_context()`（`JS_FreeContext` 之前） | 是 | 兜底清理剩余对 `JSValue` / `JSContext` 的引用（防止跳过 `_flush` 直接销毁上下文时触发 QuickJS GC 断言） |
| **4. `_finalize(self)`** | `gum_qjs_script_destroy_context()`（`JS_FreeRuntime` 之后） | **否** | 释放纯 C 资源（`GHashTable`、`GPtrArray`、取消注册 `GumMemoryVfs` 等）；**严禁再访问 `JSContext`/`JSValue`** |

**当前精确初始化顺序**（`gumqjsscript.c`，注意依赖关系）：
```text
Core -> Memory -> Module -> File -> Checksum(+Crypto) -> Stream -> Socket(依赖 Stream)
     -> Database(HAVE_SQLITE) -> Glib(Process/Signal/System/Path/Encoding+Base64/KeyFile/Xml)
     -> Fs(独立顶层 Fs + Fs.Dir) -> FileMonitor(挂 Fs.watch，依赖 Fs)
     -> Subprocess -> DBus -> [外部宿主 GumQjsBindingDef]
```
`_flush` / `_dispose` / `_finalize` 按相反顺序执行，确保依赖方先于被依赖方清理。

---

### 1.3 宏体系与统一参数解析器（`_gum_quick_args_parse` / `gum_qjs_call_parse_args`）

#### 1.3.1 内部声明与定义宏（`gumqjs/core/gumquickmacros.h`）

内置 `bindings/` 统一使用 `GUMJS_DECLARE_*` / `GUMJS_DEFINE_*` 宏族：
- `GUMJS_DEFINE_CONSTRUCTOR(fn)` / `GUMJS_DEFINE_FUNCTION(fn)`：自动取出 `core = JS_GetContextOpaque(ctx)`，初始化并在返回前销毁 `GumQuickArgs args`；
- `GUMJS_DEFINE_GETTER(fn)` / `GUMJS_DEFINE_SETTER(fn)`：自动传入 `core`；
- `GUMJS_DEFINE_FINALIZER(fn)` / `GUMJS_DEFINE_GC_MARKER(fn)`：从 `JS_GetRuntimeOpaque(rt)` 取出 `core`；
- `GUMJS_DEFINE_CALL_HANDLER(fn)`：用于可调用类对象（如 `NativeFunction`）。

外部宿主通过 `GumQjsCall` 调用 `gum_qjs_call_parse_args(call, fmt, ...)`，底层直接复用 `_gum_quick_args_parse_va()`，与内置 Binding **100% 共享同一份格式语法与自动内存回收逻辑**。

#### 1.3.2 全格式符速查（`gumqjs/core/gumquickvalue.c`）

| 格式符 | C 输出类型 | 接受的 JS 输入 | 自动内存管理 |
| :--- | :--- | :--- | :--- |
| `i` / `u` | `gint *` / `guint *` | `number` 或范围内 `BigInt` | 无 |
| `q` / `q~` | `gint64 *` | `number`、`BigInt`、`Int64`（`~` 额外支持十进制/`0x` 字符串） | 无 |
| `Q` / `Q~` | `guint64 *` | 非负 `number`、`BigInt`、`UInt64`（`~` 额外支持字符串） | 无 |
| `z` / `Z` | `gssize *` / `gsize *` | `number`、`BigInt`、`Int64`、`UInt64`（`Z` 要求非负） | 无 |
| `n` | `gdouble *` | `number` 或 `BigInt` | 无 |
| `t` | `gboolean *` | **严格 `boolean`** | 无 |
| `p` / `p~` | `gpointer *` | `NativePointer` 或含 `.handle` 的对象（`~` 额外支持字符串/数字/64位整数） | 无 |
| `s` / `s?` | `const char **` | 严格 `string`（`?` 允许 `null`） | 自动在 `args_destroy` 中 `JS_FreeCString` |
| `B` / `B?` | `GBytes **` | `ArrayBuffer`、`TypedArray`/`DataView`、`number[]`（`< 100 MiB`） | 自动 `g_bytes_unref`（需跨调用保留请调 `_steal_bytes` 或 `g_bytes_ref`） |
| `B~` / `B~?` | `GBytes **` | 同 `B` + UTF-8 `string` | 同上 |
| `G` / `G?` | `GVariant **` | 任意可转换为 `GVariant` 的 JS 值（基于共享 `gumquickvariant`；`?` 允许 `null`/`undefined` 返回 `NULL`） | 自动 `g_variant_unref`（需保留请调 `_steal_variant` 或 `g_variant_ref`） |
| `O` / `O?` | `JSValue *` | 非 `null` 对象（`?` 允许 `null`） | 借用（未 dup） |
| `A` / `A?` | `JSValue *` | `Array` | 借用 |
| `V` / `V?` | `JSValue *` | 对象或字符串 | 借用 |
| `v` | `JSValue *` | 任意 `JSValue` | 借用 |
| `F` / `F?` | `JSValue *` | 严格 `Function`（`?` 允许 `null`） | 借用（异步保存须 `JS_DupValue` 或 `gum_qjs_call_dup_callback`） |
| `F{a,b?}` | 多个 `JSValue *` | 从回调配置对象提取命名函数属性（`?` 表示可选，缺省返回 `JS_NULL`） | 自动追踪释放临时属性值 |
| `\|` | *(分隔符)* | 之后参数全部可选；遇到 `undefined` 即刻停止解析后续参数 | — |

---

### 1.4 类注册、对象托管与异步操作模型

#### 1.4.1 动态 `JSClassID` 与单层子类注册
由于项目支持多 `JSRuntime` 隔离（含多线程每线程独立 VM），**严禁**将 `JSClassID` 定义为全局静态变量，必须存放在 Binding 结构体中：
- 内部 Binding：`_gum_quick_create_class(ctx, &def, core, &self->cls, &proto)` / `_gum_quick_create_subclass(...)`
- 外部宿主 `GumQjsBindingDef`：`gum_qjs_vm_create_class(vm, &def, &cls, &proto)` / `gum_qjs_vm_create_subclass(...)` + `gum_qjs_vm_define_funcs(vm, proto, ...)` + `gum_qjs_vm_new_constructor(...)`
- **注意**：`JS_SetClassProto` 已接管 `proto` 所有权，因此 `out_proto` 是**借用引用**，切勿对其调用 `JS_FreeValue`。

#### 1.4.2 两种 C 对象所有权模式
1. **轻量句柄直管模式**（无异步挂起操作的同步对象，如 `KeyFile`、`Checksum`、`Module`、`File`、`Fs.Dir`、`SqliteDatabase`）：
   - `JS_SetOpaque(obj, native_ptr)`，在 `JSClassDef.finalizer` 中释放 `native_ptr`。
2. **`GumQuickObjectManager` 托管模式**（支持异步取消、并发串行化、卸载排空的 GObject，如 `IOStream`、`SocketListener`、`SocketConnection`、`Subprocess`、`DBusConnection`）：
   - `_gum_quick_object_manager_add(mgr, ctx, wrapper, gobject_handle)` 以 `handle` 指针为键查重（同一底层 `GObject *` 不可重复 `add`，单例需先 `_lookup()`），通过隐藏不可写属性 `$r` 自动随 GC 释放 `cancellable` 与 `handle`；可覆盖 `handle_destroy` 在 GC 时做额外清理（如 `Subprocess` 强杀残留子进程）。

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
- 在 `gumqjs/runtime/core.js` 中用 `promisify` 或 `promisifyPartial` 包装为 `Promise`。

#### 1.4.4 新增一个内置 Binding 的端到端 Checklist

1. 在 `bindings/<domain>/` 创建 `gumquick<name>.h/.c`，定义结构体与四阶段钩子（或若为应用专属扩展，直接通过公开 `GumQjsBindingDef` 注册，无需改动引擎源码）；
2. 将源文件加入 `meson.build` 对应分组；
3. 在 `gumqjs/core/gumqjsscript.c` 的 `GumQjsScript` 结构体、`create_context`、`try_unload`、`destroy_context` 与 `has_pending_activity` 接入四阶段钩子；
4. 若有异步原语或迭代器扩展，在 `gumqjs/runtime/core.js` 添加封装；
5. 在 `tests/engine/` 添加端到端测试并加入 `meson.build`。

---

## 第二部分：现有全部 Binding 模块逐项实现详解

### 2.1 `Core` 核心原语与共享 `GumQuickVariant`（`gumqjs/core/` + `runtime/*.js`）

- **挂接点**：根原语（`_setTimeout`/`_setInterval`/`clearTimeout`/`clearInterval`/`gc`/`_emitLog`/`_emitError`/`_setUnhandledExceptionCallback`）、`Script`、`Int64`、`UInt64`、`NativePointer`、`ArrayBuffer.{wrap,prototype.unwrap}`、`NativeFunction`、`SystemFunction`、`NativeCallback`、`SourceMap`。
- **关键实现**：
  - **定时器**：`GumQuickScheduledCallback` 封装 `g_idle_source_new`/`g_timeout_source_new`，统一在 `_gum_quick_scope_perform_pending_io()` attach 到 `js_context`。
  - **类型化日志/错误通道**：`console.*` 与 `error-handler.js` 直调 `_emitLog` / `_emitError`，零 JSON 序列化。
  - **共享 `GVariant <-> JS` 引擎（`gumquickvariant.{h,c}`）**：公开 `gum_qjs_variant[_take]_to_js`（64 位超安全整数自动保真为 `BigInt`）与动态 `gum_qjs_js_to_variant`（64 层循环引用保护、严格 `BigInt` 范围校验、`maybe` 保真容器内 `null`、`Int64`/`UInt64`/`NativePointer`/`ArrayBuffer`/`TypedArray`/`DataView`、拒绝已分离缓冲区与含 `\0` 字典键），同时提供内部类型化 `_gum_quick_js_to_variant_typed` 专供 D-Bus（严格校验 `o`/`g`/`s`、拒绝嵌入式 `\0`、支持 `a{is}`/`a{xs}`/`a{ts}` 等非字符串键字典与对齐动态规则的嵌套 `v`——含 `BigInt`/`Int64`/`UInt64`/`NativePointer` 且明确拒绝 `null`/`undefined`）。
  - **本地磁盘 ES Module 加载器与 Shebang（`gumqjsbackend.c`）**：`_gum_qjs_strip_shebang()` 将首行 `#!` 等长替换为 `//` 保持行号；模块规范化器优先查虚拟 `es_assets`，未命中时按相对/绝对路径在磁盘查找（自动补全 `.js`/`.mjs` 与目录 `index.js`/`index.mjs` 并经 `realpath` 去重确保 ESM 单例），同时注入 `import.meta.url` 与 `import.meta.dirname`。
  - **预编译运行时扩展（`gumqjs/runtime/`）**：除 `core.js`/`console.js`/`hexdump.js`/`error-handler.js` 外，提供 `cli.js`（零依赖 `Cli.parse`/`Cli.formatHelp`），并在 `core.js` 提供全局 `sleep(ms)` 与延迟缓存的 `Process.getStdin`/`getStdout`/`getStderr`。
  - **FFI (`NativeFunction`/`SystemFunction`/`NativeCallback`)**：基于 `libffi`；`scheduling: 'cooperative'` 调用前 suspend scope；`SystemFunction` 原子捕获 `errno`；`NativeCallback` 经 `ffi_closure` 重入并透传 `this.errno`。
  - **堆栈与 SourceMap**：`error-handler.js` 定制 `Error.prepareStackTrace` 配合 `gumsourcemap.c` 还原源码行列。

### 2.2 `Memory`（`bindings/native/gumquickmemory.{h,c}` + `core.js`）

- **挂接点**：`globalThis.Memory`。全同步：`alloc`/`allocUtf8String`/`allocUtf16String` 包装为带 `g_free` 的 `NativeResource`；`copy` 调 `memmove`；`dup` 在 `core.js` 组合实现。

### 2.3 `Module`（`bindings/native/gumquickmodule.{h,c}` + `gum.c` + `core.js`）

- **挂接点**：`globalThis.Module`（禁止 `new`）。底层 `GumModule` 封装 `dlopen(RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE)` 与 `dlsym`，调用期 suspend scope，避免 GC 卸载已被 `NativeFunction` 引用的共享库。

### 2.4 `Process` / `System` / `Path` / 编解码（`bindings/glib/` 按功能域分文件）

- **挂接点**：`gumquickglib.{h,c}` 仅作为薄协调层（提供 `_init`/`_flush`/`_dispose`/`_finalize` 生命周期转发与公共 `_gum_quick_define_namespace` / `_gum_quick_strv_to_js_array`），各功能命名空间独立成文件：
  - `Process`（`bindings/glib/gumquickprocess.c`）：`getPid`/`getTid`/`getCwd`/`chdir`/`getName`/`setName`/`getenv`/`setenv`/`unsetenv`/`listenv`/`sdNotify`、`getArgs`/`getScriptPath`、宿主安全退出 `exit`/`setExitCode`/`getExitCode`（使用 `JS_SetUncatchableError` + 退出通知，绝不调用 libc `exit()`）、`isTty`（以及由 `gumquicksignal.c` 挂接的 `onSignal`、`core.js` 挂接的 `getStdin`/`getStdout`/`getStderr`）；
  - `System`（`bindings/glib/gumquicksystem.c`）：`getHostName`/`getUserName`/`getRealName`/`getCpuCount`/`getOsInfo`/`which`/`getMonotonicTime`/`getRealTime`/`formatSize`；
  - `Path`（`bindings/glib/gumquickpath.c`）：`join`/`basename`/`dirname`/`isAbsolute`/`canonicalize` 与 8 个标准/XDG `get*Dir(s)` 方法；
  - `TextEncoder` / `TextDecoder` / `Base64`（`bindings/glib/gumquickencoding.c`）：纯 C 原生类实现 WHATWG UTF-8 编解码（复用 `gumqjs/core/gumquickvalue.c` 统一的 64 位 SWAR `_gum_quick_utf8_validate` 校验引擎、零拷贝输入视图、`encodeInto` 直接写入 `Uint8Array` 与 3 字节内联流式缓冲，兼容嵌入式 `\0` 与 Unicode 非字符）及 `Base64.{encode,decode}`。

### 2.5 Unix 信号 `SignalWatcher`（`bindings/glib/gumquicksignal.c`）

- **挂接点**：`Process.onSignal(sig, cb)`，返回不暴露构造器的 `SignalWatcher` 实例（`isCancelled` 只读属性 + 幂等 `cancel()`）。
- **实现**：`parse_unix_signal()` 同时支持信号名（`'SIGHUP'`/`'SIGINT'`/`'SIGTERM'`/`'SIGUSR1'`/`'SIGUSR2'`/`'SIGWINCH'`）与数字编号，底层 `g_unix_signal_source_new` attach 到 `js_context`，以原子引用计数结构体登记在 `glib->signal_sources` 哈希集合（纳入 `has_pending_activity` 保活）；回调严格返回 `false` 或调用 `watcher.cancel()` 或 VM `_flush` 时安全解绑。

### 2.6 `KeyFile` 与 `Xml`（`bindings/glib/gumquickkeyfile.c`、`gumquickxml.c` + `core.js`）

- **`KeyFile` 挂接点**：`globalThis.KeyFile`（支持 `new KeyFile()`）。`opaque` 存 `GKeyFile *`（保留注释），全部 `get*` 支持可选第 3 参默认值，`set*` 链式返回 `this`；异步 `save(path)` 经 `GumQuickModuleOperation` 调 `g_file_replace_contents_bytes_async` 原子写盘。
- **`Xml` 挂接点**：`globalThis.Xml`（纯 C 命名空间，零外部依赖，直接基于 GLib `GMarkupParseContext`）。提供 `parse`/`parseFile`（树形 `{ name, attributes, children }` 解析，合并相邻文本片段、O(1) 重复属性校验、防 `__proto__` 原型污染与最大深度护栏）、`parseStream`（SAX 风格事件流，支持 `passthrough` 注释/PI 透传与 JS 回调异常无损中止透传）、`stringify`（自动区分叶文本/混合内容/容器缩进与属性控制符转义）、`escape` 及 `find`/`findAll`/`textOf` 查询辅助。

### 2.7 `Subprocess`（`bindings/glib/gumquicksubprocess.{h,c}` + `core.js`）

- **挂接点**：`globalThis.Subprocess`（禁止 `new`）。基于 `GSubprocessLauncher` 提供 `spawn(argv, options?)`（支持 `{ cwd, env, clearEnv, stdin, stdout, stderr }`，stdio 可选 `'inherit'`/`'pipe'`/`'null'`/`'merge'`，并通过 `_gum_quick_stream_wrap_{input,output}` 复用 `GumQuickStream` 暴露只读属性 `proc.stdin`/`stdout`/`stderr`）、`exec(argv, options?)`（Promise 收集 `status`/`stdout`/`stderr`，支持 `{ cwd, env, clearEnv, stdin }`）、以及静态 Shell 工具 `shellQuote(str)`、`parseArgv(cmd)`。`spawn` 实例由 `GumQuickObjectManager` 托管，GC 或 `_flush` 时自动 `g_subprocess_force_exit()` 防孤儿进程。

### 2.8 `Checksum` 与 `Crypto`（`bindings/glib/gumquickchecksum.{h,c}`）

- **挂接点**：`globalThis.Checksum` 与 `globalThis.Crypto`（纯 C 直接挂接 `Crypto.randomUUID` 与 `Crypto.hash`）。支持 `sha256`/`sha384`/`sha512`/`sha1`/`md5` 一步计算、流式 `update`/`copy`/`peekString`/`peekDigest`/`getString`/`getDigest` 及随机 UUIDv4。

### 2.9 `File`（`bindings/io/gumquickfile.{h,c}` + `core.js`）

- **挂接点**：`globalThis.File`（含 `SEEK_SET`/`SEEK_CUR`/`SEEK_END`）。专注文件句柄（`new File(path, mode)` 封装 C `FILE*`）与一次性/原子内容 I/O（`readAllBytes`/`readAllText`/`writeAllBytes`/`writeAllText`/`replaceContents`/`writeSysfs`/`mmap`）。

### 2.10 `Fs` 与 `Fs.Dir`（`bindings/io/gumquickfs.{h,c}` + `core.js`）

- **挂接点**：独立顶层 `globalThis.Fs`（含 `Fs.Dir` 类与 `Fs.openDir` 快捷工厂，零依赖 `bindings/glib/`）。
- **实现**：18 项同步文件系统操作（`listDir`/`openDir`/`mkdir`/`mkdtemp`/`rmdir`/`exists`/`isFile`/`isDir`/`isSymlink`/`isExecutable`/`stat`/`unlink`/`remove`/`rename`/`copyFile`/`chmod`/`readLink`/`symlink`）；`Fs.Dir` 封装 `GDir *`，`core.js` 挂接 `Symbol.iterator` 支持 `for..of`。

### 2.11 `FileMonitor`（`bindings/io/gumquickfilemonitor.{h,c}`）

- **挂接点**：挂接在 `Fs.watch(path, cb)`，返回带 `isCancelled` / `cancel()` 的 `FileMonitor` 实例（零依赖 `bindings/glib/`）。内部通过 `g_file_monitor(..., WATCH_MOVES)` 映射 12 种事件，登记在 `self->monitors` 纳入 `has_pending_activity` 保活。

### 2.12 `Stream` 异步流族（`bindings/io/gumquickstream.{h,c}` + `core.js`）

- **挂接点**：`IOStream`、`InputStream`、`OutputStream`、`UnixInputStream`、`UnixOutputStream`。全部由 `GumQuickObjectManager` 托管，读写关闭经 `GumQuickObjectOperation` 异步执行，`readAll`/`writeAll`/`writeMemoryRegion` 失败时通过 `promisifyPartial` 附带 `partialData`/`partialSize`；并提供内部包装辅助 `_gum_quick_stream_wrap_input` / `_gum_quick_stream_wrap_output` 供 `Subprocess` 管道复用。

### 2.13 `Socket` 网络套接字族（`bindings/io/gumquicksocket.{h,c}` + `core.js`）

- **挂接点**：`Socket`、`SocketListener`、`SocketConnection`（继承 `IOStream`）。支持 IPv4/IPv6/Unix（含抽象名）监听与连接（可选 TLS）以及同步描述符探测 `type`/`localAddress`/`peerAddress`。

### 2.14 `DBus` 与 `DBusConnection`（`bindings/dbus/gumquickdbus.{h,c}` + `core.js`）

- **挂接点**：`globalThis.DBus`、`globalThis.DBusConnection`。纯基于 `GDBusConnection`：单例连接查重复用；`call`/`ownName`/`subscribeSignal`/`exportObject`/`emitSignal` 入口前置校验总线名/对象路径/接口名/成员名，避免非法参数触发 `g_return_if_fail` 挂起；`subscribeSignal`/`ownName`/`exportObject` 均纳入 `has_pending_activity` 并在 `_flush` 清理；导出方法支持 `async`/`Promise` 异步回复；所有 GVariant 编组直接复用共享的 `gum_qjs_variant_to_js` 与 `_gum_quick_js_to_variant_typed`（消除重复实现）。

### 2.15 `SqliteDatabase`、`SqliteStatement` 与 `GumMemoryVfs`（`bindings/storage/`）

- **挂接点**：`HAVE_SQLITE` 条件编译，暴露 `SqliteDatabase`。每脚本注册独立互斥锁保护的 `GumMemoryVfs` 支持 `openInline()`/`dump()`，全同步参数绑定与列元数据读取。

### 2.16 宿主统一绑定桥（`gumqjs/core/gumqjsvm.{h,c}`）

- **挂接点**：按 VM 实例动态注册函数表（`GumQjsFuncDef`）与四阶段原生类绑定（`GumQjsBindingDef`）。
- **实现**：
  - 所有宿主函数通过单一 `gum_qjs_vm_trampoline` 构造 `GumQjsCall` 并复用 `_gum_quick_args_parse_va()`；
  - `gum_qjs_vm_create_class`/`create_subclass`/`define_funcs`/`new_constructor`（独立 `host_ctor_class` 强制 `new` 调用）/`gum_qjs_call_new_instance`（按 `new.target.prototype` 分配实例以支持 ES6 `class Sub extends HostClass`）/`unwrap` 让外部类与内置 Binding 在行为和内存安全上完全一致；
  - 另提供 `gum_qjs_vm_set_args`、`gum_qjs_vm_set_script_path`、`gum_qjs_vm_get_exit_code` 将脚本参数与宿主安全退出码透传给宿主；
  - 所有跨线程操作依据 `owner_thread`（非后台模式）或 `js_thread`（后台模式）自动路由到 VM 绑定的 `GMainContext`，确保严格单线程亲和。
