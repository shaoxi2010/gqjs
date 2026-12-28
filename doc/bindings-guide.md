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
| `bindings/glib/` | 通用进程、宿主机系统、路径、配置、XML、子进程、编解码与哈希 | `Process`、`System`、`Path`、`TextEncoder`/`TextDecoder`、`Base64`、`KeyFile`、`Xml`、`Subprocess`、`Checksum`/`Crypto` | `glib-2.0`、`gio-2.0` |
| `bindings/io/` | 文件句柄、文件系统、inotify 监控、异步流与 IPv4/IPv6 套接字（含 TLS / UDP） | `File`（含异步 `openRead`/`openWrite` 流）、`Fs`（含 `Fs.Dir`、`Fs.watch`）、`IOStream`/`InputStream`/`OutputStream`、`Socket` / `DatagramSocket` | `gio-2.0`（**零依赖 `bindings/glib/` 与 `gio-unix-2.0`**） |
| `bindings/os/` | 操作系统专属系统组件（参照 Rust `std::os`） | `Os.Unix`（`getUid`~`getEgid`、`isTty`、`mmap`、`onSignal` / `SignalWatcher`、`Socket.{listen,connect,bind}`、`InputStream`/`OutputStream`） | `gio-unix-2.0` + POSIX + `gumquickstream.h` / `gumquicksocket.h` |
| `bindings/dbus/` | D-Bus 客户端/服务端与类型化 GVariant 编组 | `DBus`、`DBusConnection` | `gio-2.0` + 共享 `gumquickvariant` |
| `bindings/storage/` | 嵌入式结构化存储（条件编译） | `SqliteDatabase`、`SqliteStatement`、`GumMemoryVfs` | 可选 `sqlite3` (`-DHAVE_SQLITE`) |

> **JS 命名空间规划原则**：
> - **彻底按功能域划分，不把 C 库名（如 `GLib`）泄漏到 JS 表面**；
> - **参照 Rust `std::fs` / `std::fs::File` 与 `std::os::unix` 分离职责**：`File` 专注文件句柄、一次性/原子内容读写及 GIO 异步分块流（`openRead`/`openWrite`）；`Fs` 专注目录、元数据 `stat`、GIO 符号链接、权限、复制与 `Fs.watch`；Unix/POSIX 专属能力系统化收口在 `Os.Unix`（不混入通用 `Process`/`File`/`Stream`），systemd 协议等上层能力收口在独立 `js/` ES 模块；
> - **所有系统/进程/路径查询统一方法调用风格**（`Process.getPid()` / `Process.getTid()` / `Process.getCwd()`、`System.getHostName()` / `System.getCpuCount()`、`Path.getTmpDir()`）；
> - **所有异步 C 接口统一直接返回 `Promise`**（内置 Binding 使用 `GUMJS_DEFINE_ASYNC_FUNCTION` + `GumQuickAsyncTask`，外部宿主 / `.so` 使用 `gum_quick_call_new_cancellable_promise()`），共享一套基于 `AbortSignal` 1:1 `GCancellable` 的取消广播链（无中间 `_xxx` 回调原语和 `core.js` 包装壳）。

---

### 1.2 Binding 四阶段生命周期与精确顺序

每个内置 Binding 结构体都直接内嵌在 `GumQuickVm`（`gumqjs/core/gumquickvm.c`）中，**外部宿主通过 `GumQuickBindingDef` 注册的原生类也严格复用完全相同的四阶段协议**：

| 阶段 | 调用时机 | 是否在 `GumQuickScope` 内 | 核心职责 |
| :--- | :--- | :---: | :--- |
| **1. `_init(self, ns, core)`** | `gum_quick_vm_do_init_context()` | 是 | 分配本 `JSRuntime` 专属 `JSClassID`、创建原型/构造函数、挂接命名空间、初始化容器 |
| **2. `_flush(self)`** | `gum_quick_vm_do_start_unload()`（VM 开始卸载） | 是 | 注销模块专属事件源（SignalWatcher/FileMonitor/DBus）并**释放全部持有的强引用 `JSValue`**；所有 `GumQuickResource` 与异步任务由 `_gum_quick_core_flush` 统一落闸 `CLOSING` 并广播取消 |
| **3. `_dispose(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeContext` 之前） | 是 | 兜底清理剩余对 `JSValue` / `JSContext` 的引用（防止跳过 `_flush` 直接销毁上下文时触发 QuickJS GC 断言） |
| **4. `_finalize(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeRuntime` 之后） | **否** | 释放纯 C 资源（`GHashTable`、`GPtrArray`、取消注册 `GumMemoryVfs` 等）；**严禁再访问 `JSContext`/`JSValue`** |

**当前精确初始化顺序**（`gumqjs/core/gumquickvm.c`，注意依赖关系）：
```text
Core -> Checksum(+Crypto) -> Stream -> File(依赖 Stream) -> Socket(依赖 Stream)
     -> Database(HAVE_SQLITE) -> Glib(Process/System/Path/Encoding+Base64/KeyFile/Xml)
     -> Fs(独立顶层 Fs + Fs.Dir) -> FileMonitor(挂 Fs.watch，依赖 Fs)
     -> Subprocess -> DBus -> Os(Os.Unix，依赖 Stream/Socket) -> [外部宿主 GumQuickBindingDef]
```
`_flush` / `_dispose` / `_finalize` 按相反顺序执行，确保依赖方先于被依赖方清理。

---

### 1.3 宏体系与统一参数解析器（`_gum_quick_args_parse` / `gum_quick_call_parse_args`）

#### 1.3.1 内部声明与定义宏（`gumqjs/core/gumquickmacros.h`）

内置 `bindings/` 统一使用 `GUMJS_DECLARE_*` / `GUMJS_DEFINE_*` 宏族：
- `GUMJS_DEFINE_CONSTRUCTOR(fn)` / `GUMJS_DEFINE_FUNCTION(fn)`：自动取出 `core = JS_GetContextOpaque(ctx)`，初始化并在返回前销毁 `GumQuickArgs args`；
- `GUMJS_DEFINE_ASYNC_FUNCTION(fn)`：在 `GUMJS_DEFINE_FUNCTION` 基础上自动将同步抛出的异常转换为 rejected `Promise`（同时保留 `Process.exit()` 等不可捕获异常），使所有异步 C 接口统一满足 JS 异步契约；
- `GUMJS_DEFINE_GETTER(fn)` / `GUMJS_DEFINE_SETTER(fn)`：自动传入 `core`；
- `GUMJS_DEFINE_FINALIZER(fn)` / `GUMJS_DEFINE_GC_MARKER(fn)`：从 `JS_GetRuntimeOpaque(rt)` 取出 `core`。

外部宿主通过 `GumQuickCall` 调用 `gum_quick_call_parse_args(call, fmt, ...)`，底层直接复用 `_gum_quick_args_parse_va()`，与内置 Binding **100% 共享同一份格式语法与自动内存回收逻辑**。

#### 1.3.2 全格式符速查（`gumqjs/core/gumquickvalue.c`）

| 格式符 | C 输出类型 | 接受的 JS 输入 | 自动内存管理 |
| :--- | :--- | :--- | :--- |
| `i` / `u` | `gint *` / `guint *` | 严格有限整数 `number` 或范围内 `BigInt`（拒绝 `NaN`/`Infinity`/小数/越界回绕） | 无 |
| `q` / `q~` | `gint64 *` | 严格有限整数 `number`、`BigInt`（`~` 额外支持严格十进制/`0x` 字符串） | 无 |
| `Q` / `Q~` | `guint64 *` | 非负有限整数 `number`、`BigInt`（`~` 额外支持严格非负字符串） | 无 |
| `z` / `Z` | `gssize *` / `gsize *` | 严格有限整数 `number`、`BigInt`（`Z` 要求非负） | 无 |
| `n` | `gdouble *` | `number` 或 `BigInt` | 无 |
| `t` | `gboolean *` | **严格 `boolean`** | 无 |
| `s` / `s?` | `const char **` | 严格 `string`（**拒绝嵌入式 `\0`**；`?` 允许 `null`） | 自动在 `args_destroy` 中 `JS_FreeCString` |
| `B` / `B?` | `GBytes **` | `ArrayBuffer`、`SharedArrayBuffer`、`TypedArray`（含长度追踪 RAB 视图）、`DataView`、`number[]`（`< 100 MiB`，经共享零拷贝 `_gum_quick_buffer_span_get` 解析） | 自动 `g_bytes_unref`（需跨调用保留请调 `_steal_bytes` 或 `g_bytes_ref`） |
| `B~` / `B~?` | `GBytes **` | 同 `B` + UTF-8 `string` | 同上 |
| `G` / `G?` | `GVariant **` | 任意可转换为 `GVariant` 的 JS 值（基于共享 `gumquickvariant`；`?` 允许 `null`/`undefined` 返回 `NULL`） | 自动 `g_variant_unref`（需保留请调 `_steal_variant` 或 `g_variant_ref`） |
| `O` / `O?` | `JSValue *` | 非 `null` 对象（`?` 允许 `null`） | 借用（未 dup） |
| `A` / `A?` | `JSValue *` | `Array` | 借用 |
| `V` / `V?` | `JSValue *` | 对象或字符串 | 借用 |
| `v` | `JSValue *` | 任意 `JSValue`（含显式 `undefined`） | 借用 |
| `F` / `F?` | `JSValue *` | 严格 `Function`（`?` 允许 `null`） | 借用（异步保存须 `JS_DupValue` 或 `gum_quick_call_dup_callback`） |
| `F{a,b?}` | 多个 `JSValue *` | 从回调配置对象提取命名函数属性（`?` 表示可选，缺省返回 `JS_NULL`） | 自动追踪释放临时属性值 |
| `\|` | *(分隔符)* | 之后参数全部可选；显式传入 `undefined` 时仅跳过当前可选参数并保留其默认值，继续解析后续可选参数 | — |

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
2. **`GumQuickResource` 托管模式**（`gumquickresource.{h,c}`，同步/异步通用的原生资源树抽象，如 `IOStream`、`InputStream`、`OutputStream`、`SocketListener`、`SocketConnection`、`DatagramSocket`、`Subprocess`、`DBusConnection`）：
   - 全 VM 共用挂在 `GumQuickCore.resources` 的唯一句柄索引表与停机总闸门 `flushing`；`_gum_quick_resource_new(core, wrapper, handle, destroy)` 登记资源，单例先 `_gum_quick_resource_lookup()` 查重，通过原生 `JSClassDef.finalizer = _gum_quick_resource_finalize` 自动随 GC 释放 `cancellable` 与 `handle`；可挂 `_gum_quick_resource_set_flush_hook()` 在 VM 停机前执行清理（如 `Subprocess` 强杀子进程）；
   - 复合资源（如 `IOStream` ↔ `InputStream`/`OutputStream`）通过 `_gum_quick_resource_set_parent(child, parent)` 绑定父子关系：子操作计数沿 `parent` 冒泡，父资源 `close()` 立刻将整棵子树切为 `CLOSING` 闸门（拒收新 I/O）、广播取消、合并并发重复 `close()`，等 `active_ops` 自底向上归零后统一执行一次同步或异步 `close_perform`（收口调 `_gum_quick_resource_finish_close`）。

#### 1.4.3 统一异步任务与取消链规范（`gumquickasync.{h,c}`）

```c
GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_my_op)
{
  const gchar * path;
  JSValue opts = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickAsyncTask * task;
  JSValue promise;

  if (!_gum_quick_args_parse (args, "s|v", &path, &opts))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, opts, core, &cancel))
    return JS_EXCEPTION;

  task = _gum_quick_async_task_new (core, &cancel, &promise); /* 或 _new_for_resource */
  if (task == NULL)
    return JS_EXCEPTION;

  /* 直接在 core->js_context 原地发起 GIO 异步调用，回调里调 _resolve / _reject_error */
  g_file_load_contents_async (file, task->cancel.cancellable, on_finish, task);
  return promise;
}
```

- `GUMJS_DEFINE_ASYNC_FUNCTION` 自动将同步抛出的参数错误或已中止 `AbortSignal.reason` 转为 rejected `Promise`（同时保留 `Process.exit()` 等不可捕获异常）；
- `AbortSignal` 懒持有 1:1 `GCancellable`，`[kAbort]` 先广播取消再触发 JS 监听；`{ timeout }` 仅作为语法糖合成可释放的内部 `AbortSignal`，任务结束自动 `[kDispose]()` 清掉定时器，不与取消链耦合；
- `GumQuickCancelLink` 在无用户信号的热路径直接借用 `resource->cancellable`/`core->cancellable`（零分配）；有用户信号时作 2 合 1 或门级联，并在失败时自动归因为 `signal.reason`（含 `_reject_error_with_prop` 附带 `partialData`/`partialSize`）。

#### 1.4.4 新增一个内置 Binding 的端到端 Checklist

1. 在 `bindings/<domain>/` 创建 `gumquick<name>.h/.c`，定义结构体与四阶段钩子（或若为应用专属扩展，直接通过公开 `GumQuickBindingDef` / `GumQuickModuleDef` 注册，无需改动引擎源码）；
2. 将源文件加入 `meson.build` 对应分组；
3. 在 `gumqjs/core/gumquickvm.c` 的 `GumQuickVm` 结构体、`do_init_context`、`do_start_unload`、`do_destroy_context` 与 `has_pending_activity` 接入四阶段钩子；
4. 所有异步方法直接在 C 中以 `GUMJS_DEFINE_ASYNC_FUNCTION` + `GumQuickAsyncTask` 返回 `Promise`（仅纯 JS 迭代器等轻量语法糖放入 `gumqjs/runtime/core.js`）；
5. 在 `tests/engine/` 添加端到端测试并加入 `meson.build`。

---

## 第二部分：现有全部 Binding 模块逐项实现详解

### 2.1 `Core` 核心原语、ESM 加载器与共享 `GumQuickVariant`（`gumqjs/core/` + `runtime/*.js`）

- **挂接点**：根原语（`_setTimeout`/`_setInterval`/`clearTimeout`/`clearInterval`/`_setTimerKeepAlive`/`sleep`/`gc`/`_emitLog`/`_emitError`/`_setUnhandledExceptionCallback`，启动注册完 `abort.js` 即移除 `_createCancellable` 与 `_registerAbortRuntime`）、`Script`（`runtime`/`version`/`evaluate`/`load`/`nextTick`/`pin`/`unpin`），以及 `GumQuickResource`（`gumquickresource.{h,c}`）与 `GumQuickAsyncTask`/`GumQuickCancelLink`（`gumquickasync.{h,c}`）。
- **关键实现**：
  - **定时器、保活解耦与拒绝去重**：`GumQuickScheduledCallback` 封装 `g_idle_source_new`/`g_timeout_source_new`（支持 `keep_alive` 控制，供 `AbortSignal.timeout` 按需保活），统一在 `_gum_quick_scope_perform_pending_io()` attach 到 `js_context`；`Script.pin()` 维护独立 `user_pin_count`（与底层 `usage_count` 解耦，避免未 `unpin` 时阻塞 `gum_quick_vm_close()`）；`gum_quick_core_on_promise_rejection()` 在保留 `JSValue` 强引用防 ABA 复用的同时，识别并去重上游 `quickjs-ng` `js_execute_sync_module()` 遗弃的内部同步模块拒绝 Promise，确保 `try { await import()/Script.load() } catch` 无幽灵误报且顶层 ESM 异常仅打印一次。
  - **统一缓冲区视图与类型化日志/错误**：`gumquickcore.c` 启动期缓存防篡改 `data_view_class`/`shared_array_buffer_class` 的 `JSClassID`；`gumquickvalue.c` 收口零拷贝 `_gum_quick_buffer_span_get()` 与 64 位 SWAR `_gum_quick_utf8_validate()`；`console.*` 与 `error-handler.js`（含 `safeToString` 支持 `Symbol`/无原型对象与品牌校验防恶意对象）直调 `_emitLog` / `_emitError`，零 JSON 序列化。
  - **共享 `GVariant <-> JS` 引擎与全局 `Variant` 类（`gumquickvariant.{h,c}`）**：向 `globalThis` 暴露直接托管不可变 `GVariant *` 的全局基础类 `Variant`（构造即校验、支持 `from`/`fromBytes`/`parse`/`unpack`/`getChild`/`children`/`lookup`/`equals`/`toString`/`toBytes` 与 `Symbol.iterator`），对外提供 `gum_quick_variant[_take]_to_js`、`gum_quick_js_to_variant` 以及 `gum_quick_variant_new_object` / `gum_quick_variant_from_object`（C 宿主与 D-Bus 均零拷贝复用 `Variant` 实例）；同时 `gumquickvalue.c` 统一将 `GError` 与 POSIX `errno` 映射为类 Node.js 结构化错误（`err.code`、`err.domain`、`err.dbusName`）。
  - **独立 ESM / 顶层 `await` / 字节码加载器（`gumquickesm.{h,c}`）**：首行 `#!` 与 UTF-8 BOM 均直接复用上游 `quickjs-ng` 原生解析器；`_gum_quick_compile_source()` 直接用 QuickJS 自身编译器判别脚本与模块（`.mjs` 直接按 `MODULE` 编译；其余先按 `GLOBAL | STRICT | COMPILE_ONLY` 单遍编译保留全局可见性，仅在编译失败时回退 `MODULE | STRICT | COMPILE_ONLY` 自动支持 `import`/`export`/`import.meta` 与任意位置的顶层 `await`，双方均失败时按错误类型与源码位置择优回报）；`gum_es_compile_bytecode()` 复用同一入口将单文件脚本或 ES Module 编译为字节码，运行时由 `do_load_bytes()` 自动注入 `import.meta` 并相对 `.qjs` 路径解析依赖；`gum_normalize_module_name()` 支持 `gumqjs/<subpath>` 裸导入（按 `GQJS_JS_DIR` -> `GQJS_DATADIR "/gumqjs"` 解析并防 `..` 穿越）及相对/绝对磁盘路径规范化；`Script.load` 直接通过 `JS_GetModuleNamespace()` 返回命名空间并自动填充 `import.meta`。
  - **符号导出边界（`libgumqjs.map`）**：Linux 链接期启用 `--version-script=libgumqjs.map`，严格仅导出 `gum_error_quark`、`gum_quick_*`、`JS_*` 及 `quickjs.h` 公开 `js_*` 符号，屏蔽上游 `cutils.c` 约 60 个内部无前缀符号。
  - **内建运行时扩展（`gumqjs/runtime/`）**：包含极简 `core.js`（Node.js 定时器延迟规范化、迭代器、`mmap` `transfer` 护栏与延迟缓存的 `Process.getStdin`/`getStdout`/`getStderr`；全局 `sleep(ms, opts?)` 已迁至纯 C GLib `g_timeout_source_new` + `g_cancellable_source_new`）、`abort.js`（私有 Symbol 内部钩子、1:1 `GCancellable` 广播、`{ timeout }` 语法糖信号 `[kDispose]`、`Set` 监听器隔离与 `AbortSignal.any()` GC 强保活）、`console.js`、`error-handler.js` 与 `entrypoint.js`；应用层工具 `js/cli.js`、`js/dbus.js` 与 `js/systemd.js` 为独立 ES 模块，支持 `import ... from 'gumqjs/cli.js'` / `'gumqjs/dbus.js'` / `'gumqjs/systemd.js'` 按需导入。

### 2.2 `Process` / `System` / `Path` / 编解码（`bindings/glib/` 按功能域分文件）

- **挂接点**：`gumquickglib.{h,c}` 仅作为薄协调层（提供 `_init`/`_flush`/`_dispose`/`_finalize` 与公共 `_gum_quick_define_namespace` / `_gum_quick_strv_to_js_array`），各功能命名空间独立成文件：
  - `Process`（`bindings/glib/gumquickprocess.c`，仅依赖 `gumquickglib.h`/`gumquickcore.h`，零引用 `gumquickvm-priv.h`）：`getPid`/`getTid`/`getCwd`/`chdir`/`getName`/`setName`/`getenv`/`setenv`/`unsetenv`/`listenv`、`getArgs`/`getScriptPath`、宿主安全退出 `exit`/`setExitCode`/`getExitCode`（使用 `JS_SetUncatchableError` + 退出通知，绝不调用 libc `exit()`）以及由 `core.js` 挂接的 `getStdin`/`getStdout`/`getStderr`；
  - `System`（`bindings/glib/gumquicksystem.c`）：`getHostName`/`getUserName`/`getRealName`/`getCpuCount`/`getOsInfo`/`which`/`getMonotonicTime`/`getRealTime`/`formatSize`；
  - `Path`（`bindings/glib/gumquickpath.c`）：`join`（严格字符串且拒绝嵌入式 `\0`、零临时 `g_strdup` 拷贝）/`basename`/`dirname`/`isAbsolute`/`canonicalize` 与 8 个标准/XDG `get*Dir(s)` 方法；
  - `TextEncoder` / `TextDecoder` / `Base64`（`bindings/glib/gumquickencoding.c`）：纯 C 原生类实现 WHATWG UTF-8 编解码（复用 `gumqjs/core/gumquickvalue.c` 统一的 64 位 SWAR `_gum_quick_utf8_validate` 与零拷贝 `_gum_quick_buffer_span_get`、WHATWG `encodeInto(undefined, dst)` 语义、6 字节栈缓冲零拷贝跨块流式解码与分片 BOM 处理）及严格 RFC 4648 校验的 `Base64.{encode,decode}`。

### 2.3 `Os.Unix` 系统组件与信号 `SignalWatcher`（`bindings/os/`）

- **挂接点**：`gumquickos.{h,c}` 负责四阶段生命周期协调并挂载 `globalThis.Os`，`gumquickunix.c` 与 `gumquickunixsignal.c` 挂载 `Os.Unix`：
  - 凭证与终端：`Os.Unix.getUid`/`getEuid`/`getGid`/`getEgid`、`Os.Unix.isTty(fd)`；
  - 零拷贝映射：`Os.Unix.mmap(path)`（POSIX `O_RDONLY | O_CLOEXEC | O_NONBLOCK` + `!S_ISREG` 拦截 + `MAP_PRIVATE` COW，避免 `O_RDWR` 触发 `ETXTBSY`/`IN_CLOSE_WRITE` 或无写端 FIFO 阻塞）；
  - Unix 域套接字与 fd 探测：`Os.Unix.Socket.{listen,connect,bind}` 与 `Os.Unix.Socket.{type,localAddress,peerAddress}(fd)`（`gumquickunixsocket.c`，支持路径、`abstract`、`abstract-padded`、`anonymous`，通过 `GumQuickUnixAddressOps` 回调表挂载到 `GumQuickSocket`，复用 `SocketListener`/`SocketConnection`/`DatagramSocket` 异步状态机而零 `gio-unix`/BSD 裸 fd 探测泄漏至 `bindings/io/`）；
  - Unix fd 异步流：`Os.Unix.InputStream(fd, opts?)` 与 `Os.Unix.OutputStream(fd, opts?)`（继承 `InputStream`/`OutputStream`，由全局 `GumQuickResource` 托管，校验 `fd >= 0`）；
  - Unix 信号监听：`Os.Unix.onSignal(sig, cb)`，返回不暴露构造器的 `SignalWatcher` 实例（`isCancelled` 只读属性 + 幂等 `cancel()`）。`parse_unix_signal()` 同时支持信号名（`'SIGHUP'`/`'SIGINT'`/`'SIGTERM'`/`'SIGUSR1'`/`'SIGUSR2'`/`'SIGWINCH'`）与数字编号，按 6 个支持信号维护固定 `GumQuickSignalSlot` 槽位，通过原子计数纳入 `has_pending_activity` 保活与 `gum_quick_vm_has_signal_handler()` 线程安全查询，并支持 `gum_quick_vm_set_external_signal()` / `gum_quick_vm_deliver_signal()` 宿主单源投递。

### 2.4 `KeyFile` 与 `Xml`（`bindings/glib/gumquickkeyfile.c`、`gumquickxml.c`）

- **`KeyFile` 挂接点**：`globalThis.KeyFile`（支持 `new KeyFile()`）。`opaque` 存 `GKeyFile *`（保留注释），全部 `set*` 入口前置校验组名与键名合法性、`setIntegerList` 严格校验 32 位整数，全部 `get*` 支持可选第 3 参默认值（仅对 `GROUP_NOT_FOUND`/`KEY_NOT_FOUND` 回落默认值，不吞 `INVALID_VALUE` 解析损坏错误）；异步 `save(path, opts?)` 直接经 `GumQuickAsyncTask` 调 `g_file_replace_contents_bytes_async` 原子写盘并返回 `Promise`。
- **`Xml` 挂接点**：`globalThis.Xml`（纯 C 命名空间，零外部依赖，直接基于 GLib `GMarkupParseContext`）。提供 `parse`/`parseFile`（树形 `{ name, attributes, children }` 解析，合并相邻文本片段、$O(1)$ 重复属性校验、防 `__proto__` 原型污染与最大深度护栏）、`parseStream`（SAX 风格事件流，校验单根/非空文档、$O(N)$ `GHashTable` 重复属性检测、支持 `passthrough` 与 JS 回调异常透传）、`stringify`（`GUM_XML_MAX_CHILDREN` 稀疏数组护栏、拒绝 XML 1.0 非法 C0 控制字符、批量 `g_string_append_len` 转义与容器缩进）、`escape` 及共享 `gum_xml_find_children` 的 `find`/`findAll` 和支持 `{ maxDepth }` 的 `textOf` 查询辅助。

### 2.5 `Subprocess`（`bindings/glib/gumquicksubprocess.{h,c}`）

- **挂接点**：`globalThis.Subprocess`（禁止 `new`）。基于 `GSubprocessLauncher`（按职责拆分为 `apply_launcher_stdio` / `apply_launcher_env` / `build_subprocess_launcher`）提供 `spawn(argv, options?)`（支持 `{ cwd, env, clearEnv, stdin, stdout, stderr }`，严格校验 plain-object `env` 与无 `\0` 字符串，缓存 `GSubprocessFlags` 消除未开管道时的 `GLib-GIO-CRITICAL`，并通过私有 Symbol `owner_atom` 在活跃 stdio 流上保活父 `Subprocess` 防止 GC 误杀子进程）、`exec(argv, options?)`（Promise 收集 `status`/`stdout`/`stderr`，无 `stdin` 时省略 `STDIN_PIPE` 节省 FD）、`sendSignal`（`1 <= sig < NSIG` 范围校验）及 `shellQuote`/`parseArgv`。`spawn` 实例由 `GumQuickResource` 托管，在无活跃流引用被 GC 或 VM `_flush` 时通过 `on_flush` 与 `handle_destroy` 自动 `g_subprocess_force_exit()` 防孤儿进程。

### 2.6 `Checksum` 与 `Crypto`（`bindings/glib/gumquickchecksum.{h,c}`）

- **挂接点**：`globalThis.Checksum` 与 `globalThis.Crypto`（纯 C 直接挂接 `Crypto.randomUUID`、`Crypto.randomBytes`、`Crypto.getRandomValues`、`Crypto.hash` 与 `Crypto.hmac`）。支持 `sha256`/`sha384`/`sha512`/`sha1`/`md5` 一步与增量流式摘要；`Crypto.randomBytes` 直接原地填充 `Uint8Array`、`Crypto.getRandomValues` 复用 `_gum_quick_buffer_span_get` 原地填充整数 `TypedArray`（按平台调用 Windows `BCryptGenRandom`、Apple/BSD `arc4random_buf`、Linux `getrandom()` 并回退 `/dev/urandom`）。

### 2.7 `File`（`bindings/io/gumquickfile.{h,c}`）

- **挂接点**：`globalThis.File`（含 `SEEK_SET`/`SEEK_CUR`/`SEEK_END`）。专注文件句柄（`new File(path, mode)` 带 `FD_CLOEXEC` 封装 C `FILE*`，分块 `readBytes`/`readText` 兼容 `/proc`/`/sys`/管道，带 `ftello` 回退与防溢出护栏的 `readLine`）、一次性/原子内容 I/O（`readAllBytes`/`readAllText`/`writeAllBytes`/`writeAllText`/`readContents`/`replaceContents`）以及 GIO 异步分块流打开（`openRead`/`openWrite`，分别经 `g_file_read_async` 与 `g_file_replace_async`/`g_file_append_to_async` 返回标准 `InputStream`/`OutputStream`）。

### 2.8 `Fs` 与 `Fs.Dir`（`bindings/io/gumquickfs.{h,c}` + `core.js`）

- **挂接点**：独立顶层 `globalThis.Fs`（含 `Fs.Dir` 类与 `Fs.openDir` 快捷工厂，零依赖 `bindings/glib/`）。
- **实现**：19 项同步文件系统操作（`listDir`/`openDir`/`mkdir`/`mkdtemp`/`rmdir`/`exists`/`isFile`/`isDir`/`isSymlink`/`isExecutable`/`stat`/`statfs`/`unlink`/`remove`/`rename`/`copyFile`/`chmod`/`readLink`/`symlink`（经 GIO `g_file_make_symbolic_link`），其中 `mkdir`/`chmod` 严格校验 `[0, 07777]` 权限位）；`Fs.Dir` 封装 `GDir *`，`core.js` 挂接 `Symbol.iterator` 支持 `for..of`。

### 2.9 `FileMonitor`（`bindings/io/gumquickfilemonitor.{h,c}`）

- **挂接点**：挂接在 `Fs.watch(path, cb)`，返回带 `isCancelled` / `cancel()` 的 `FileMonitor` 实例（零依赖 `bindings/glib/`）。内部通过 `g_file_monitor(..., WATCH_MOVES)` 映射 12 种事件，采用原子 `cancelled` 与 ref/unref 括号防回调 UAF，登记在 `self->monitors` 纳入 `has_pending_activity` 保活。

### 2.10 `Stream` 异步流族（`bindings/io/gumquickstream.{h,c}`）

- **挂接点**：`IOStream`、`InputStream`、`OutputStream`（Unix fd 子类收口至 `Os.Unix.InputStream` / `Os.Unix.OutputStream`）。全部由 `GumQuickResource` 托管，子流通过 `_gum_quick_resource_set_parent(child, io_stream)` 与父流建立层级计数和三态关闭闸门，读写直接经 `GumQuickAsyncTask` 返回 `Promise`（支持单次 `{ signal, timeout }` 级联取消、`INT32_MAX` 读大小边界校验、半满以上读缓冲零拷贝直交 `ArrayBuffer`），`IOStream` 子流缓存改用模块私有 Symbol（不向 JS 暴露 `"$i"`/`"$o"` 属性）；`readAll`/`writeAll` 失败时直接经 `_gum_quick_async_task_reject_error_with_prop` 附带 `partialData`/`partialSize`；并提供统一包装辅助 `_gum_quick_stream_wrap_input` / `_gum_quick_stream_wrap_output` 供 `Subprocess` 管道与 `File.openRead`/`openWrite` 复用。

### 2.11 `Socket` 网络套接字族（`bindings/io/gumquicksocket.{h,c}`、`gumquicktls.c`、`gumquickdatagram.c`）

- **挂接点**：`Socket`、`SocketListener`、`SocketConnection`（继承 `IOStream`）、`DatagramSocket`。专注纯 IPv4/IPv6 TCP/UDP（零 `gio-unix` 依赖；Unix 域套接字收口于 `Os.Unix.Socket` 并通过 `GumQuickUnixAddressOps` 复用同一套异步连接与数据报状态机），支持统一 `_gum_quick_socket_wrap_resource`、`g_socket_listener_set_backlog()`、`family`/`host` 冲突与 `host: null` 前置校验；`SocketListener.close()` 与 `DatagramSocket.close()` 通过 `GumQuickResource` 三态排空闸门同步关闭（等所有在途 `accept()`/`send()`/`receive()` 退场后原地关闭一次）；GIO TLS 客户端/服务端内置自定义内存 `GumQuickMemoryTlsDatabase`（`GTlsDatabase` 子类），提供内联 `tls.ca` 时彻底替换操作系统 CA 信任库，保证客户端 pinning 与服务端 mTLS 安全不可绕过；`DatagramSocket` 支持 IPv6 自动地址族推断、零拷贝接收、多播/广播与单次取消。

### 2.12 `DBus` 与 `DBusConnection`（`bindings/dbus/gumquickdbus.{h,c}`）

- **挂接点**：`globalThis.DBus`、`globalThis.DBusConnection`（含 `uniqueName`/`isClosed`/`call`/`subscribeSignal`/`watchName`/`ownName`/`exportObject`/`emitSignal`）。纯基于 `GDBusConnection`：单例连接查重复用；导出/订阅/总线名持有/总线名监听均采用 $O(1)$ `GHashTable` 跟踪并校验连接归属，回调先原子判活再访问 `module->core` 防卸载 UAF；`ownName` 遵循 Node.js 独占默认（`NONE`）并支持 flags 与 `onLost`；`subscribeSignal` 透传 `(payload, meta)` 与 `arg0`/namespace/path 过滤；服务端方法与属性统一透传自定义 `err.dbusName`（属性侧按需经 `g_dbus_error_register_error` 登记自定义错误名）；所有 GVariant 编组直接复用全局 `Variant` 与共享 `gumquickvariant`；高层 `DBusProxy`/`DBusError`/`emitPropertiesChanged` 收口于独立 `js/dbus.js`。

### 2.13 `SqliteDatabase`、`SqliteStatement` 与 `GumMemoryVfs`（`bindings/storage/`）

- **挂接点**：`-Dsqlite=auto|enabled|disabled` 条件编译（`HAVE_SQLITE`），暴露 `SqliteDatabase` 与 `SqliteStatement`。`GumDatabase` 与追踪的 `GumStatement` 采用引用计数关联：显式 `db.close()` 会即时终结活动语句使后续 `stmt.step()` 干净抛 `'database is closed'`，而丢弃 `db` 触发 GC 时活跃 `stmt` 仍安全保活底层句柄；`bindText` 采用 `JS_ToCStringLen` + `sqlite3_bind_text64` 完整保留嵌入式 `\0`；每 VM 注册的 `GumMemoryVfs` 为每文件条目加独立 `GMutex`、采用 2 倍几何扩容、`dump()` 经 `gum_memory_vfs_dup_file_contents()` 导出安全快照 `GBytes` 并自动清理 `-journal`。

### 2.14 宿主统一绑定桥（`gumqjs/core/gumquickvm.h` + `gumquickvm.c` / `gumquickeval.c` / `gumquickhost.c`）

- **挂接点**：按 VM 实例动态注册函数表（`GumQuickFuncDef`）与四阶段原生类绑定（`GumQuickBindingDef`）。
- **实现**：
  - 所有宿主函数通过单一 `gum_quick_vm_trampoline` 构造 `GumQuickCall` 并复用 `_gum_quick_args_parse_va()`；
  - `gum_quick_vm_create_class`/`create_subclass`/`define_funcs`/`new_constructor`（借用参数统一标注 `JSValueConst`，独立 `host_ctor_class` 强制 `new` 调用）/`gum_quick_call_new_instance`（按 `new.target.prototype` 分配实例以支持 ES6 `class Sub extends HostClass`）/`unwrap`（在 `flush`/`dispose` 阶段同样可用）让外部类与内置 Binding 在行为和内存安全上完全一致；
  - `gum_quick_resolve_path` / `do_global` 为无 `.` 单段名提供免 `g_strsplit` 快路径；`gum_quick_invoke_callable()` 统一同步/异步 C→JS 调用；同线程 `gum_quick_promise_resolve/reject` 走栈上零分配快路径，另提供 `gum_quick_call_new_cancellable_promise()`（接入统一 `AbortSignal`/`{ signal, timeout }` 取消广播链）与 `gum_quick_promise_resolve_js()`（JS 线程直接 resolve 任意 `JSValue`）；`gum_quick_vm_call_async()` 离开 QuickJS Scope 后投递回调用线程的默认 `GMainContext`，并在 Promise 被遗弃或 VM 关闭时保证以错误回调通知调用方；
  - `gum_quick_vm_has_pending_activity()` 在锁内快照外部钩子后无锁调用（配合活动计数防与 `finalize` 竞态）；另提供 `gum_quick_vm_set_args`、`gum_quick_vm_set_script_path`、`gum_quick_vm_get_exit_code` 与线程安全 `gum_quick_vm_has_signal_handler`；
  - 所有跨线程操作依据 `owner_thread` 自动路由到 VM 绑定的 `GMainContext`，确保严格单线程亲和。

### 2.15 原生可加载 `.so` 模块（`GumQuickModuleDef`，`gumqjs/core/gumquickhost.c` + `gumquickesm.c`）

- **挂接点**：`.so` 扩展通过 `GUM_QUICK_MODULE(name, init_fn)` 或 `GUM_QUICK_MODULE_DEFINE(def)` 导出描述符符号 `gum_quick_module_descriptor`（ABI 版本 `GUM_QUICK_MODULE_ABI_VERSION = 1`），由 C 宿主调用 `gum_quick_vm_load_native_module()` 显式装配，或由 JS 通过 `import mod, { fn, Cls } from './addon'` / `'./addon.so'` / `'addon'` / `'pkg/sub'` 动态导入。
- **实现**：
  - **Python PEP 3149 风格 SOABI 多架构解析**：构建期在 `meson.build` 基于 `host_machine` 与目标编译器宏推导 `gqjs-abi<N>-<multiarch>`（支持 `-Dsoabi=` 覆盖并通过 `_Static_assert` 校验与 `GUM_QUICK_MODULE_ABI_VERSION` 一致），对外提供 `gum_quick_get_soabi()` / `gum_quick_get_ext_suffix()`、`Script.soabi` / `Script.extSuffix`、`gqjs --soabi` / `--ext-suffix` 及 `gumqjs.pc` 变量；`gum_quick_resolve_native_candidates()` 统一处理相对/绝对/裸名/子路径/目录包及 C 宿主加载，始终优先匹配 `.<SOABI>.so` 再回退 `.so`，并全部经 `realpath` 规范化保证 ESM 单例语义。
  - **三档安全策略与目录隔离**：嵌入式 VM 默认 `GUM_QUICK_NATIVE_MODULES_DISABLED`（禁止 JS 侧动态加载 `.so`，C 宿主显式加载不受限）；`ALLOWLIST` 仅放行规范化路径严格落在 `gum_quick_vm_add_native_module_dir()` 白名单目录内的 `.so`（对尚不存在的叶目录也会递归解析已存在的父级软链，裸子路径严格拒绝空段、`.` 与 `..`）；`ALLOW_ALL` 供独立 `gqjs` CLI 使用（结合 `GQJS_MODULE_PATH` 搜索）。目录扫描先锁内快照路径列表，文件系统探测全程无锁执行。
  - **基于 GLib `GModule` 的跨平台安全加载与按 VM 四阶段隔离**：使用 `gmodule-no-export-2.0` 的 `g_module_open(path, G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL)` 与 `g_module_symbol()` 加载并校验符号、ABI 版本与必填 `init` 字段，失败即 `g_module_close()` 不泄漏句柄；校验通过后登记全局缓存 `g_native_modules` 并在锁外调用 `g_module_make_resident()` 驻留（防 `.so` 构造函数与 GLib 内部锁形成 AB-BA 死锁，同时保护扩展注册的 `GType`）；每个 `GumQuickVm` 独立调用 `def->init(vm, ctx, exports, &user_data, &err)` 实例化模块并将 `flush`/`dispose`/`finalize`/`has_pending_activity` 接入该 VM 的 `bindings` 列表，若具名导出 `export_names` 绑定失败则自动回滚缓存与四阶段清理，确保多 VM 完全隔离且无半初始化残留。
