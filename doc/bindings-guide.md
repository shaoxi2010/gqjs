# Binding 编程规划与全部 API 实现详解

本文档分为两大部分：
1. **Binding 编程规划与工程规范**：面向新增或重构原生绑定的开发者，完整说明目录分层、生命周期、宏体系、共享参数解析与 GVariant 引擎、公开 `GumQuickResource` 生命周期管理器，以及统一 `GumQuickPromise`（回调 / `GSource` / GLib `GTask` 线程池）异步模型；
2. **现有全部 Binding 模块的逐项实现详解**：拆解项目中每一组公开 JS API 在 C 层与 `runtime/core.js` 层究竟是如何实现的。

---

## 第一部分：Binding 编程规划与工程规范

### 1.1 目录与职责分层规划

所有原生绑定位于 `bindings/` 目录，按能力域划分为 5 个子目录，并在 `meson.build` 中按组编入 `libgumqjs`：

| 目录 | 定位 | 暴露的顶层 JS 命名空间 / 类 | 依赖约束 |
| :--- | :--- | :--- | :--- |
| `bindings/glib/` | 通用进程、宿主机系统、路径、配置、XML、子进程、编解码与哈希 | `Process`、`System`、`Path`、`TextEncoder`/`TextDecoder`、`KeyFile`、`Xml`、`Subprocess`、`Checksum`/`Crypto` | `glib-2.0`、`gio-2.0` |
| `bindings/io/` | 文件句柄、文件系统、inotify 监控、异步流与 IPv4/IPv6 套接字（含 TLS / UDP） | `File`（含异步 `openRead`/`openWrite` 流）、`Fs`（含 `Fs.Dir`、`Fs.watch`）、`IOStream`/`InputStream`/`OutputStream`、`Socket` / `DatagramSocket` | `gio-2.0`（**零依赖 `bindings/glib/` 与 `gio-unix-2.0`**） |
| `bindings/os/` | 操作系统专属系统组件（参照 Rust `std::os`） | `Os.Unix`（`getUid`~`getEgid`、`isTty`、`mmap`、`onSignal` / `SignalWatcher`、`kill`、`Socket.{listen,connect,bind}`、`InputStream`/`OutputStream`） | `gio-unix-2.0` + POSIX + `gumquickstream.h` / `gumquicksocket.h` |
| `bindings/dbus/` | D-Bus 客户端/服务端与类型化 GVariant 编组 | `DBus`、`DBusConnection` | `gio-2.0` + 共享 `gumquickvariant` |
| `bindings/storage/` | 嵌入式结构化存储（条件编译） | `SqliteDatabase`、`SqliteStatement`、`GumMemoryVfs` | 可选 `sqlite3` (`-DHAVE_SQLITE`) |

> **JS 命名空间与内外对等规划原则**：
> - **彻底按功能域划分，不把 C 库名（如 `GLib`）泄漏到 JS 表面**；
> - **参照 Rust `std::fs` / `std::fs::File` 与 `std::os::unix` 分离职责**：`File` 专注文件句柄、一次性/原子内容读写及 GIO 异步分块流（`openRead`/`openWrite`）；`Fs` 专注目录、元数据 `stat`、GIO 符号链接、权限、复制与 `Fs.watch`；Unix/POSIX 专属能力系统化收口在 `Os.Unix`（不混入通用 `Process`/`File`/`Stream`），systemd 协议等上层能力收口在独立 `js/` ES 模块；
> - **所有系统/进程/路径查询统一方法调用风格**（`Process.getPid()` / `Process.getTid()` / `Process.getCwd()`、`System.getHostName()` / `System.getCpuCount()`、`Path.getTmpDir()`）；
> - **内外完全共享一套生命周期与异步底座**：内置 `bindings/` 与外部 C 宿主 / `.so` 模块共同使用公开的 **`GumQuickResource`** 与统一 **`GumQuickPromise`**（涵盖 GIO 回调、`GSource` 托管与 GLib `GTask` 线程池），共享同一套 `AbortSignal` 1:1 `GCancellable` 取消广播链（无中间 `_xxx` 回调原语、无内部私有 `GumQuickAsyncTask` 与外部重复实现）。

---

### 1.2 Binding 四阶段生命周期与精确顺序

每个内置 Binding 结构体都直接内嵌在 `GumQuickVm`（`gumqjs/core/gumquickvm.c`）中，**外部宿主通过 `GumQuickBindingDef` / `GumQuickModuleDef` 注册的原生扩展也严格复用完全相同的四阶段协议**：

| 阶段 | 调用时机 | 是否在 `GumQuickScope` 内 | 核心职责 |
| :--- | :--- | :---: | :--- |
| **1. `_init(self, ns, core)`** | `gum_quick_vm_do_init_context()` | 是 | 分配本 `JSRuntime` 专属 `JSClassID`、创建原型/构造函数、挂接命名空间、初始化容器 |
| **2. `_flush(self)`** | `gum_quick_vm_do_start_unload()`（VM 开始卸载） | 是 | 注销模块专属事件源（`SignalWatcher`/`FileMonitor`/`DBus`）并释放模块持有的强引用 `JSValue`；随后 `_gum_quick_core_flush` 依次执行 `_gum_quick_resources_flush`（置 `core->flushing = TRUE`、释放 `KEEP_ALIVE`、清空 `serial_queue`、单次触发 `on_cancel` 与广播 `GCancellable`，但**绝不篡改 `OPEN` 资源的 `state`**）和 `_gum_quick_promises_flush`（排空 `DRAIN_ON_FLUSH` Promise，立即销毁并脱钩非排空/`source_watch` Promise） |
| **3. `_dispose(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeContext` 之前） | 是 | 兜底清理剩余对 `JSValue` / `JSContext` 的引用；`_gum_quick_core_dispose` 先调 `_gum_quick_resources_dispose` 再调 `_gum_quick_promises_dispose` 解除核心链表挂接 |
| **4. `_finalize(self)`** | `gum_quick_vm_do_destroy_context()`（`JS_FreeRuntime` 之后） | **否** | 释放纯 C 资源（`GHashTable`、`GPtrArray`、取消注册 `GumMemoryVfs` 等）；**严禁再访问 `JSContext`/`JSValue`** |

**当前精确初始化顺序**（`gumqjs/core/gumquickvm.c`，注意依赖关系）：
```text
Core -> Checksum(+Crypto) -> Stream -> File(依赖 Stream) -> Socket(依赖 Stream)
     -> Database(HAVE_SQLITE) -> Glib(Process/System/Path/Encoding/KeyFile/Xml)
     -> Fs(独立顶层 Fs + Fs.Dir) -> FileMonitor(挂 Fs.watch，依赖 Fs)
     -> Subprocess -> DBus -> Os(Os.Unix，依赖 Stream/Socket) -> [外部宿主 GumQuickBindingDef / .so]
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

外部宿主通过 `GumQuickCall` 调用 `gum_quick_call_parse_args(call, fmt, ...)` 与 `gum_quick_call_reject_exception(call)`，底层直接复用 `_gum_quick_args_parse_va()`，与内置 Binding **100% 共享同一份格式语法与自动内存回收逻辑**。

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
| `v` | `JSValue *` | 任意 `JSValue`（含 `null` / 显式 `undefined`，推荐用于可选 cancel `options`） | 借用 |
| `F` / `F?` | `JSValue *` | 严格 `Function`（`?` 允许 `null`） | 借用（异步保存须 `JS_DupValue` 或 `gum_quick_call_dup_callback`） |
| `F{a,b?}` | 多个 `JSValue *` | 从回调配置对象提取命名函数属性（`?` 表示可选，缺省返回 `JS_NULL`） | 自动追踪释放临时属性值 |
| `\|` | *(分隔符)* | 之后参数全部可选；显式传入 `undefined` 时仅跳过当前可选参数并保留其默认值，继续解析后续可选参数 | — |

---

### 1.4 类注册、对象托管与异步操作模型

#### 1.4.1 动态 `JSClassID` 与单层子类注册
由于项目支持多 `JSRuntime` 隔离（含多线程每线程独立 VM），**严禁**将 `JSClassID` 定义为全局静态变量，必须存放在 Binding 结构体中：
- 内部 Binding：`_gum_quick_create_class(ctx, &def, core, &self->cls, &proto)` / `_gum_quick_create_subclass(...)`
- 外部宿主 `GumQuickBindingDef` / `GumQuickModuleDef`：`gum_quick_vm_create_class(vm, &def, &cls, &proto)` / `gum_quick_vm_create_subclass(...)` + `gum_quick_vm_define_funcs(vm, proto, ...)` + `gum_quick_vm_new_constructor(...)`
- **注意**：`JS_SetClassProto` 已接管 `proto` 所有权，因此 `out_proto` 是**借用引用**，切勿对其调用 `JS_FreeValue`。

#### 1.4.2 三种 C 对象所有权模式与 `GumQuickResource` 架构

1. **轻量句柄直管模式**（无父子关系、无异步排空的纯同步句柄，如 `KeyFile`、`Checksum`、`Crypto.Hmac`、`Variant`）：
   - `JS_SetOpaque(obj, native_ptr)`，在自定义 `JSClassDef.finalizer` 中直接释放 `native_ptr`。
2. **模块自有弱/强容器模式**（不属于通用父子关闭树语义的对象）：
   - 如 `DBusConnection`（进程级共享单例，由 `GumQuickDBus.connections` 弱引用表按指针去重缓存，JS wrapper 被 GC 时摘表并 `g_object_unref`）；
   - 如 `SignalWatcher`（`Os.Unix.onSignal()` 允许调用方丢弃返回值后继续保活触发回调，由模块固定槽位持有并在 `_flush` 统一清理）。
3. **公开 `GumQuickResource` 托管模式**（`gumquickresource.{h,c}`，同时面向内置 `bindings/` 与外部宿主/`.so`，涵盖 `IOStream`/`InputStream`/`OutputStream`/`UnixStream`/`SocketListener`/`SocketConnection`/`DatagramSocket`/`File`/`Fs.Dir`/`FileMonitor`/`Subprocess`/`SqliteDatabase`/`SqliteStatement` 以及原生插件类）：
   - **三轴正交设计**：
     - **`ref_count`（C 原子引用计数）**：与 JS wrapper 解耦；子资源在构造期直接持不可变 `parent` 的 1 份 C 引用（零 JS 循环引用、无需 `.gc_mark`），保证在任何 GC 顺序和 `JS_FreeRuntime` 析构期都严格先销毁子再销毁父；跨线程掉最后一个引用时若 VM 仍活自动投递回 JS 线程销毁。
     - **`pending`（排空计数）**：仅统计绑定到本资源的活跃 `GumQuickPromise` 以及通过内部票据位 `GUM_RES_PRIV_HOLDS_PARENT_PENDING` 计入父节点的关闭中子资源，避免祖先链遍历，在 $O(1)$ 内驱动关闭完成。
     - **`state`（`OPEN -> CLOSING -> CLOSED`）**：与 `core->flushing` 严格解耦；VM flush 绝不篡改 `OPEN` 资源状态，确保未显式 `close()` 的纯同步资源（如 `SqliteDatabase`）在最终 GC 时仍自动触发 `ops->close_sync` 兜底；在非 `OPEN` 的父资源下创建子资源立即获得 `CLOSED` 态子资源。
   - **静态 `GumQuickResourceOps` 虚表与三条侵入式 `GQueue`**：
     - 虚表字段均为可选：`on_cancel`、`close_sync`、`close_async`、`destroy`（**绝不默认 `g_object_unref`**）；统一复用公开 `JSClassDef.finalizer = gum_quick_resource_finalizer`；
     - `GumQuickCore` 不再维护 `GHashTable *resources`，改为零堆分配的三条侵入式 `GQueue`：`open_resources`、`closing_resources`（纳入 `has_pending_activity` 并 pin `core`）、`active_promises`，以及 `keepalive_resources` 计数；
     - 标志位：`FLAG_PARENT_CLOSES_CHILDREN`（如 `IOStream`）、`FLAG_KEEP_ALIVE`、`FLAG_SERIALIZED`（JS 线程懒分配 FIFO 串行队列）；
     - 双关闭入口：`gum_quick_resource_close_sync()`（纯同步树快路径，递归校验 `can_close_sync_tree` / `subtree_is_idle`）与 `_gum_quick_resource_close_async()` / `gum_quick_call_close_resource_async()`（支持每 waiter 独立 `resolve_val`、合并并发重复 `close()`、子资源自动归并至代理关闭的父节点；异步关闭通过原子 CAS 幂等的 `gum_quick_resource_finish_close()` 收口，且 `complete_close()` 统一进入 `GumQuickScope` 保证 `scope_mutex` 与 `flush_notify` 必触发）。

#### 1.4.3 统一异步任务、`GSource` 与 `GTask` 线程池规范（`gumquickasync.{h,c}`）

内部 `bindings/` 与外部宿主/`.so` 统一使用 `GumQuickPromise`（已删除旧 `GumQuickAsyncTask` 与 `gumquickhost.c` 的重复实现）：

```c
GUMJS_DEFINE_ASYNC_FUNCTION (gumjs_my_op)
{
  const gchar * path;
  JSValue opts = JS_UNDEFINED;
  GumQuickAsyncCancel cancel;
  GumQuickPromise * p;
  JSValue js_promise;

  if (!_gum_quick_args_parse (args, "s|v", &path, &opts))
    return JS_EXCEPTION;
  if (!_gum_quick_cancel_options_parse (ctx, opts, core, &cancel))
    return JS_EXCEPTION;

  p = _gum_quick_promise_new (core, res_or_null, &cancel,
      GUM_QUICK_PROMISE_FLAG_NONE, &js_promise);
  if (p == NULL)
    return JS_EXCEPTION;

  /* 1) GIO 回调路径：在回调中 resolve/reject 后调 gum_quick_promise_unref(p) */
  g_file_load_contents_async (file, gum_quick_promise_get_cancellable (p),
      on_finish, p);
  return js_promise;
}
```

- **双原子计数守恒（`user_refs` + `mem_refs`）**：`user_refs` 追踪外部持有者（归零且 `state == PENDING` 时自动投递 `ABANDONED` reject 并释放 `resource->pending`），`mem_refs` 追踪 `user_refs` 令牌、`core->active_promises`、`source_watch` 与跨线程投递包，彻底杜绝 flush 脱钩与后台线程 `unref` 的 UAF 竞态。
- **`DRAIN_ON_FLUSH` 与关机排空静默**：绑定 `GumQuickResource` 或使用 `gum_quick_call_run_in_thread()` 时自动强制 `GUM_QUICK_PROMISE_FLAG_DRAIN_ON_FLUSH`；当 `core->flushing || !_gum_quick_vm_is_live(vm)` 时，`do_settle()` / `gum_quick_thread_job_on_ready()` / `complete_close()` 仅释放 C/JS 数据并执行 `js_detach`（释放 `pending` 与 `core` pin），**不再触发 `finish_fn` 或用户 JS `.then`/`.catch` 回调**。
- **`GSource` 托管路径（`gum_quick_promise_attach_source`）**：通过独立的 `source_watch` 槽位与 `G_PRIORITY_HIGH` 的 `GCancellableSource` 监控取消（规避 GLib 在 `GCancellable::cancelled` 回调内调 `g_cancellable_disconnect` 的自死锁，并确保取消恒先于 0ms 定时器）；取消与 flush 均**先抢占状态（`SETTLING`/`DETACHED`）再 `g_source_destroy`**，使托管在 `source` destroy notify 上的 `gum_quick_promise_unref` 绝不误触发 `ABANDONED`。
- **GLib `GTask` 线程池与 `FLAG_SERIALIZED`（`gum_quick_call_run_in_thread`）**：`g_task_new()` 显式推入 `vm->js_context`、`g_task_set_check_cancellable(FALSE)`、不通过 `g_task_set_task_data` 销毁用户数据而统一在 `on_ready` 的单一 `GumQuickScope` 内按 `finish_fn -> destroy_data -> settle -> promise_unref` 完成，待最外层 `_gum_quick_scope_leave()` 跑完 `await` 续体后再推进 `serial_queue`；队中等待任务使用高优先级 `GCancellableSource` 实现免进线程池的即时取消。
- **同线程 TLS 快路径**：`_gum_quick_vm_run_on_js_context()` 在 `g_main_context_get_thread_default() == self->js_context` 时跳过 `ref`/`push`/`pop`/`unref`，内置 GIO 异步热路径零额外 TLS 锁开销。

#### 1.4.4 新增一个内置 Binding 的端到端 Checklist

1. 在 `bindings/<domain>/` 创建 `gumquick<name>.h/.c`，定义结构体与四阶段钩子（若为应用专属扩展，直接通过公开 `GumQuickBindingDef` / `GumQuickModuleDef` + `GumQuickResource` + `GumQuickPromise` 注册，无需改动引擎源码）；
2. 将源文件加入 `meson.build` 对应分组；
3. 在 `gumqjs/core/gumquickvm.c` 的 `GumQuickVmBuiltins` 结构体、`do_init_context`、`do_start_unload`、`do_destroy_context` 与 `has_pending_activity` 接入四阶段钩子；
4. 所有异步方法直接在 C 中以 `GUMJS_DEFINE_ASYNC_FUNCTION` + `GumQuickPromise`（回调 / `attach_source` / `run_in_thread`）返回 `Promise`（仅纯 JS 迭代器等轻量语法糖放入 `gumqjs/runtime/core.js`）；
5. 在 `tests/engine/` 或 `tests/library/` 添加端到端测试并加入 `meson.build`。

---

## 第二部分：现有全部 Binding 模块逐项实现详解

### 2.1 `Core` 核心原语、ESM 加载器与共享 `GumQuickVariant`（`gumqjs/core/` + `runtime/*.js`）

- **挂接点**：根原语（`_setTimeout`/`_setInterval`/`clearTimeout`/`clearInterval`/`_setTimerKeepAlive`/`sleep`/`gc`/`_emitLog`/`_emitError`/`_setUnhandledExceptionCallback`，启动注册完 `abort.js` 即移除 `_createCancellable` 与 `_registerAbortRuntime`）、`Script`（`runtime`/`version`/`evaluate`/`load`/`nextTick`/`pin`/`unpin`），以及公开底座 `GumQuickResource`（`gumquickresource.{h,c}`）与统一 `GumQuickPromise`/`GumQuickCancelLink`/`GTask`（`gumquickasync.{h,c}`）。
- **关键实现**：
  - **定时器、纯 C `sleep`、保活解耦与拒绝去重**：`GumQuickScheduledCallback` 封装 `g_idle_source_new`/`g_timeout_source_new`（支持 `keep_alive` 控制，供 `AbortSignal.timeout` 按需保活），统一在 `_gum_quick_scope_perform_pending_io()` attach 到 `js_context`；`gumjs_sleep` 直接基于 `GumQuickPromise` + `gum_quick_promise_attach_source()` 托管 `g_timeout_source_new`/`g_idle_source_new`；`resource == NULL` 的 Promise 不再冗余级联挂到 `core->cancellable`（VM 退出时由 `_gum_quick_promises_flush()` 直接遍历 `active_promises` 取消）；`Script.pin()` 维护独立 `user_pin_count`（与底层 `usage_count` 解耦，避免未 `unpin` 时阻塞 `gum_quick_vm_close()`）；`gum_quick_core_on_promise_rejection()` 在保留 `JSValue` 强引用防 ABA 复用的同时，识别并去重上游 `quickjs-ng` `js_execute_sync_module()` 遗弃的内部同步模块拒绝 Promise。
  - **统一缓冲区视图、外部 `ArrayBuffer` 记账与类型化日志/错误**：`gumquickcore.c` 启动期缓存防篡改 `data_view_class`/`shared_array_buffer_class` 的 `JSClassID`；`gumquickvalue.c` 收口零拷贝 `_gum_quick_buffer_span_get()` 与 64 位 SWAR `_gum_quick_utf8_validate()`，并在 `_gum_quick_array_buffer_new_external(..., gboolean accounted)` 中以 `GumExternalBufMeta` 追踪堆类外部缓冲（`Os.Unix.mmap` 传 `FALSE` 排除出堆上限），同步扣减/钳位 `JS_SetMemoryLimit()`（剩 0 钳位为 1 字节）并在 `gum_external_ab_free()` 入口拦截 `ptr == NULL`（规避上游 `JS_DetachArrayBuffer()` 未清空 `free_func/opaque` 导致的二次释放）；`console.*` 与 `error-handler.js` 直调 `_emitLog` / `_emitError`，零 JSON 序列化。
  - **共享 `GVariant <-> JS` 引擎与全局 `Variant` 类（`gumquickvariant.{h,c}`）**：向 `globalThis` 暴露直接托管不可变 `GVariant *` 的全局基础类 `Variant`，对外提供 `gum_quick_variant[_take]_to_js`、`gum_quick_js_to_variant` 以及 `gum_quick_variant_new_object` / `gum_quick_variant_from_object`；同时 `gumquickvalue.c` 统一将 `GError` 与 POSIX `errno` 映射为类 Node.js 结构化错误（`err.code`、`err.domain`、`err.dbusName`）。
  - **独立 ESM / 顶层 `await` / JSON 模块 / 字节码加载器（`gumquickesm.{h,c}`）**：首行 `#!` 与 UTF-8 BOM 均直接复用上游 `quickjs-ng` 原生解析器；进程首次建 VM 时通过 `GOnce` + `GArray` 将 GResource 内 `/gumqjs/runtime/*.js` 一次性编译为带源码字节码缓存（保留 `fn.toString()` 源码，`es_assets` 延迟到 `Script.load()` 创建）；`_gum_quick_compile_source()` 自动区分脚本与模块并支持任意位置顶层 `await`，对外导出无 VM 依赖的 `gum_quick_compile_bytecode()` 供 `gqjs compile` 与宿主使用（通过 `JS_SetModuleLoaderFunc2` + `gum_check_import_attributes` 校验仅允许 `{ type: 'json' }`，解析 JSON 先于 `JS_NewCModule` 并在 `init` 清空 `private_value` 防双引用泄漏；因上游 `JS_WriteObject` 丢弃 `req_module_entries.attributes`，`gum_compile_check_import_attributes` 在字节码编译期拒绝静态导入属性，仅保留动态 `import()`）；`gum_normalize_module_name()` 支持 `gumqjs/<subpath>` 裸导入及相对/绝对磁盘路径规范化；`Script.load` 通过 `JS_GetModuleNamespace()` 返回命名空间并自动填充 `import.meta`。
  - **符号导出边界（`libgumqjs.map`）**：Linux 链接期启用 `--version-script=libgumqjs.map`，严格仅导出 `gum_error_quark`、`gum_quick_*`、`JS_*` 及 `quickjs.h` 公开 `js_*` 符号，屏蔽上游内部符号。
  - **内建运行时扩展（`gumqjs/runtime/`）**：极简 `core.js`（定时器延迟规范化、迭代器、`mmap` `transfer` 护栏与延迟缓存的 `Process.getStdin`/`getStdout`/`getStderr`）、`abort.js`（私有 Symbol 内部钩子、1:1 `GCancellable` 广播、`{ timeout }` 语法糖信号 `[kDispose]`、`Set` 监听器隔离与 `AbortSignal.any()` GC 强保活）、`console.js`、`error-handler.js` 与 `entrypoint.js`；应用层工具 `js/{cli,dbus,systemd}.js` 为独立 ES 模块按需导入。

### 2.2 `Process` / `System` / `Path` / 编解码（`bindings/glib/` 按功能域分文件）

- **挂接点**：`gumquickglib.{h,c}` 仅作为薄协调层（提供 `_init`/`_flush`/`_dispose`/`_finalize` 与公共 `_gum_quick_define_namespace` / `_gum_quick_strv_to_js_array`），各功能命名空间独立成文件：
  - `Process`（`bindings/glib/gumquickprocess.c`）：`getPid`/`getTid`/`getCwd`/`chdir`、线程安全 per-VM `getName`/`setName`（存 `core->process_name`）、线程安全 per-VM 隔离环境覆盖表（`Process.env` Proxy + `getenv`/`setenv`/`unsetenv`/`listenv`，叠加到 `Subprocess` 子进程而不污染全局 `environ`）、`getArgs`/`getScriptPath`、宿主安全退出 `exit`/`setExitCode`/`getExitCode`（绝不调用 libc `exit()`）以及 `getStdin`/`getStdout`/`getStderr`；
  - `System`（`bindings/glib/gumquicksystem.c`）：`getHostName`/`getUserName`/`getRealName`/`getCpuCount`/`getOsInfo`/`which`/`getMonotonicTime`/`getRealTime`/`formatSize`；
  - `Path`（`bindings/glib/gumquickpath.c`）：纯 GLib 跨平台 `join`/`normalize`/`resolve`/`basename(path, ext?)`/`dirname`/`extname`/`isAbsolute`/`canonicalize` 与 8 个标准/XDG `get*Dir(s)` 方法；
  - `TextEncoder` / `TextDecoder`（`bindings/glib/gumquickencoding.c`）：纯 C 原生类实现 WHATWG UTF-8 编解码（64 位 SWAR 校验、零拷贝缓冲视图、6 字节栈缓冲跨块流式解码）；`encodeInto` 与 `Crypto.getRandomValues` 显式拒绝 `JS_IsImmutableArrayBuffer()` 目标缓冲防 SIGSEGV。Base64/Hex 直接复用 `quickjs-ng v0.19.0` 原生 `Uint8Array.{fromBase64,toBase64,fromHex,toHex}`。

### 2.3 `Os.Unix` 系统组件与信号 `SignalWatcher`（`bindings/os/`）

- **挂接点**：`gumquickos.{h,c}` 负责四阶段生命周期协调并挂载 `globalThis.Os`，`gumquickunix.c` 与 `gumquickunixsignal.c` 挂载 `Os.Unix`：
  - 凭证与终端：`Os.Unix.getUid`/`getEuid`/`getGid`/`getEgid`、`Os.Unix.isTty(fd)`；
  - 零拷贝映射：`Os.Unix.mmap(path[, { readonly }])`（POSIX `O_RDONLY | O_CLOEXEC | O_NONBLOCK` + `!S_ISREG` 拦截 + `MAP_PRIVATE`；默认 COW，`readonly: true` 用 `PROT_READ` + `JS_SetImmutableArrayBuffer(ab, true)`）；
  - Unix 域套接字与 fd 探测：`Os.Unix.Socket.{listen,connect,bind}` 与 `Os.Unix.Socket.{type,localAddress,peerAddress}(fd)`（`gumquickunixsocket.c`，通过 `GumQuickUnixAddressOps` 回调表挂载到 `GumQuickSocket`，零 `gio-unix` 泄漏至 `bindings/io/`）；
  - Unix fd 异步流：`Os.Unix.InputStream(fd, opts?)` 与 `Os.Unix.OutputStream(fd, opts?)`（继承 `InputStream`/`OutputStream`，使用 `gum_quick_resource_finalizer` 与 Stream ops 托管，校验 `fcntl(F_GETFD)` 并设非阻塞）；
  - Unix 信号监听与发送：`Os.Unix.onSignal(sig, cb, opts?)` 返回 `SignalWatcher` 实例（`isCancelled` + 幂等 `cancel()`，6 信号固定 `GumQuickSignalSlot` 槽位，回调接收信号名字符串，支持 `{ once: true }`）；`Os.Unix.kill(pid[, signal])` 向指定 PID 发送 POSIX 信号（支持信号名、数字及 `0` 探活）。

### 2.4 `KeyFile` 与 `Xml`（`bindings/glib/gumquickkeyfile.c`、`gumquickxml.c`）

- **`KeyFile` 挂接点**：`globalThis.KeyFile`（支持 `new KeyFile()`）。`opaque` 存 `GKeyFile *`（保留注释），全部 `set*` 前置校验组名/键名，6 套 Typed List 收口为统一的 `gum_key_file_{get,set}_typed_list`，`get*` 支持可选第 3 参默认值；异步 `save(path, opts?)` 直接经统一 `GumQuickPromise` 调 `g_file_replace_contents_bytes_async` 原子写盘并返回 `Promise`。
- **`Xml` 挂接点**：`globalThis.Xml`（纯 C 命名空间，零外部依赖，直接基于 GLib `GMarkupParseContext`）。提供 `parse`/`parseFile`（上限 32 MiB）、`parseStream`（SAX 事件流）、`stringify`、`escape`、`find`/`findAll` 与 `textOf`（深度上限 512、子节点上限 1M）。

### 2.5 `Subprocess`（`bindings/glib/gumquicksubprocess.{h,c}`）

- **挂接点**：`globalThis.Subprocess`（禁止 `new`），**100% 纯 GLib/GIO 跨平台实现（零 `#ifdef G_OS_UNIX`）**。基于 `GSubprocessLauncher` 提供 `spawn(argv, options?)`、`exec(argv, options?)`（经统一 `GumQuickPromise` 返回 `Promise`，默认 `maxBuffer = 16 MiB`、`0` 表示不限）以及 `shellQuote`/`parseArgv`。`spawn` 实例由 `GumQuickResource` + `GumSubprocessHandle` 托管（默认 `killOnDrop: false`，仅显式 `killOnDrop: true` 时在丢弃/flush 强杀子进程；`proc.pid` 持久化缓存为 `number`，Unix 信号发送由 `Os.Unix.kill(proc.pid, sig)` 承担）；`proc.stdin`/`stdout`/`stderr` 通过 `_gum_quick_stream_wrap_{input,output}(..., proc_res)` 作为子资源挂载并缓存于 `GumSubprocessHandle`。

### 2.6 `Checksum` 与 `Crypto`（`bindings/glib/gumquickchecksum.{h,c}`）

- **挂接点**：`globalThis.Checksum` 与 `globalThis.Crypto`（`randomUUID`/`randomBytes`/`getRandomValues`/`hash`/`hmac`/`Hmac`/`timingSafeEqual`）。支持 `sha256`/`sha384`/`sha512`/`sha1`/`md5` 一步与增量流式摘要（含孤立代理项 U+FFFD 规范化与 `new Crypto.Hmac(type, key)` 流式 HMAC），按平台调用 OS 安全随机源。

### 2.7 `File`（`bindings/io/gumquickfile.{h,c}`）

- **挂接点**：`globalThis.File`（含 `SEEK_SET`/`SEEK_CUR`/`SEEK_END`），100% 纯 GLib/GIO 实现。`new File(path, mode)` 由 `GumQuickResource` 托管，支持 64 位 `seek` 与保留 `\0`、EOF 返回 `null` 的 `readLine()`；一次性静态写（`writeAllBytes`/`writeAllText`）默认原地覆写以兼容 `/sys`/`/proc` 与软链（支持 `{ atomic: true }` 切换原子替换）；异步 `readContents`/`replaceContents` 与分块流 `openRead`/`openWrite` 经统一 `GumQuickPromise` 实现。

### 2.8 `Fs` 与 `Fs.Dir`（`bindings/io/gumquickfs.{h,c}` + `core.js`）

- **挂接点**：独立顶层 `globalThis.Fs`（含 `Fs.Dir` 类与 `Fs.openDir` 快捷工厂，零依赖 `bindings/glib/`）。19 项同步文件系统操作；`Fs.Dir` 封装 `GDir *` 并收敛入 `GumQuickResource`，在 `core.js` 挂接 `Symbol.iterator`。

### 2.9 `FileMonitor`（`bindings/io/gumquickfilemonitor.{h,c}`）

- **挂接点**：挂接在 `Fs.watch(path, cb)`，返回带 `isCancelled` / `cancel()` 的 `FileMonitor` 实例（零依赖 `bindings/glib/`）。内部通过 `g_file_monitor(..., WATCH_MOVES)` 映射 12 种事件，收敛入 `GumQuickResource`（`FLAG_KEEP_ALIVE` + `.on_cancel` 断开信号闭包）纳入 `has_pending_activity` 保活与卸载清理。

### 2.10 `Stream` 异步流族（`bindings/io/gumquickstream.{h,c}`）

- **挂接点**：`IOStream`、`InputStream`、`OutputStream`（Unix fd 子类收口至 `Os.Unix.InputStream` / `Os.Unix.OutputStream`）。全部使用静态 ops（`_gum_quick_{io,input,output}_stream_get_ops()`）与公开 `gum_quick_resource_finalizer` 托管：`IOStream` 带 `GUM_QUICK_RESOURCE_FLAG_PARENT_CLOSES_CHILDREN`，子流带 `GUM_QUICK_RESOURCE_FLAG_SERIALIZED` 并在首次访问 `.input`/`.output` 时以 `parent = io_res` 构造缓存（若 `io_res` 已非 `OPEN` 则新建子流直接处于 `CLOSED` 态；`SocketConnection` 的 `output.close()` 先发 `SHUT_WR` 支持 TCP 半关闭）。读写直接经统一 `GumQuickPromise` 与 `_gum_quick_promise_complete_in_scope` 返回 `Promise`（支持单次 `{ signal, timeout }` 与 `conn.setTimeout` 默认超时、`readAll`/`writeAll` 失败附带 `partialData`/`partialSize`）。

### 2.11 `Socket` 网络套接字族（`bindings/io/gumquicksocket.{h,c}`、`gumquicktls.c`、`gumquickdatagram.c`）

- **挂接点**：`Socket`、`SocketListener`、`SocketConnection`（继承 `IOStream`）、`DatagramSocket`。专注纯 IPv4/IPv6 TCP/UDP（零 `gio-unix` 依赖；Unix 域套接字收口于 `Os.Unix.Socket` 并通过 `GumQuickUnixAddressOps` 复用同一套异步连接与数据报状态机），全部异步方法经统一 `GumQuickPromise` 与 `gum_quick_promise_attach_source` / `_gum_quick_promise_complete_in_scope` 实现；`SocketConnection.setNoDelay`/`setKeepAlive`/`setTimeout` 统一同步返回 `this`（`setTimeout` 仅记录非破坏性默认流超时）；GIO TLS 内联 PEM CA 通过纯 GLib `g_file_open_tmp` + `GTlsFileDatabase` 加载并随 `GTlsDatabase` 析构自动 unlink，支持 `alpnProtocols` / `conn.alpnProtocol`。

### 2.12 `DBus` 与 `DBusConnection`（`bindings/dbus/gumquickdbus{-priv.h,.h,.c,-client.c,-export.c}`）

- **挂接点**：`globalThis.DBus`（`session`/`system`/`currentInvocation`）、`globalThis.DBusConnection`（含 `uniqueName`/`isClosed`/`call`/`subscribeSignal`/`watchName`/`ownName`/`exportObject`/`emitSignal`）。按职责拆分为连接/槽位基础与编组（`gumquickdbus.c`）、客户端（`gumquickdbus-client.c`）与服务端导出（`gumquickdbus-export.c`）3 个源文件；所有异步 GDBus 调用均以 `GUM_DBUS_WITH_JS_MAIN_CONTEXT` 显式推入 `core->js_context`，连接强制关闭 `exit-on-close` 防总线重启杀宿主；导出/订阅/持名/监听统一继承 `GumQuickDBusSlot` 槽位基类，其中 `ownName` 迁入 `GumQuickPromise` + `g_cancellable_source_new` 支持无锁取消，`exportObject` 隔离 `Object.prototype` 并追踪在途 `pending_invocations`；高层 `DBusProxy`/`DBusError`/`emitPropertiesChanged` 收口于独立 `js/dbus.js`。

### 2.13 `SqliteDatabase`、`SqliteStatement` 与 `GumMemoryVfs`（`bindings/storage/`）

- **挂接点**：`-Dsqlite=auto|enabled|disabled` 条件编译（`HAVE_SQLITE`），暴露 `SqliteDatabase` 与 `SqliteStatement`。全面托管于纯同步 `GumQuickResource` 父子树（`SqliteDatabase` 为父、`SqliteStatement` 传 `parent = db_res`），显式 `db.close()` 自底向上级联释放，`stmt.close()` 支持手动提前释放，`stmt.step()` 在 `SQLITE_DONE` 时自动 `sqlite3_reset()` 防锁残留，64 位整数超安全范围返回 `BigInt`；`_open` 严格白名单限制打开标志并附加 `SQLITE_OPEN_NOMUTEX`；`dump()` 改用 `sqlite3_backup` + `PRAGMA journal_mode=DELETE` + `sqlite3_serialize` 兼容 WAL 与 `:memory:`；`GumMemoryVfs` 按每句柄追踪锁级别并在 `SQLITE_BUSY` 时安全回滚、`openInline` 严格校验 RFC 4648 Base64 与 SQLite 魔数头。

### 2.14 宿主统一绑定桥（`gumqjs/core/gumquickvm.h` + `gumquickvm.c` / `gumquickeval.c` / `gumquickhost.c`）

- **挂接点**：按 VM 实例动态注册函数表（`GumQuickFuncDef`）与四阶段原生类绑定（`GumQuickBindingDef`），并直接向外部公开 `GumQuickResource`、`GumQuickPromise`、`gum_quick_promise_attach_source()` 与 `gum_quick_call_run_in_thread()`。
- **实现**：
  - 所有宿主函数通过单一 `gum_quick_vm_trampoline` 构造 `GumQuickCall` 并复用 `_gum_quick_args_parse_va()`；
  - `gum_quick_vm_create_class`/`create_subclass`/`define_funcs`/`new_constructor`/`gum_quick_call_new_instance`（支持 ES6 `class Sub extends HostClass`）/`unwrap` 让外部类与内置 Binding 在行为和内存安全上完全一致；
  - 删除 `gumquickhost.c` 历史重复 Promise 代码后，宿主 Promise 全部直连 `gumquickasync.c` 统一引擎；`gum_quick_vm_has_pending_activity()` 统一纳入 `core->keepalive_resources > 0`、`!g_queue_is_empty(&core->closing_resources)`、活跃 `GumQuickPromise` 与外部绑定钩子；
  - 所有跨线程操作依据 `owner_thread` 自动路由到 VM 绑定的 `GMainContext`，确保严格单线程亲和。

### 2.15 原生可加载 `.so` 模块（`GumQuickModuleDef`，`gumqjs/core/gumquickhost.c` + `gumquickesm.c`）

- **挂接点**：`.so` 扩展通过 `GUM_QUICK_MODULE(name, init_fn)` 或 `GUM_QUICK_MODULE_DEFINE(def)` 导出描述符符号 `gum_quick_module_descriptor`（ABI 版本 `GUM_QUICK_MODULE_ABI_VERSION = 1`），由 C 宿主调用 `gum_quick_vm_load_native_module()` 显式装配，或由 JS 通过 `import mod, { fn, Cls } from './addon'` / `'./addon.so'` / `'addon'` / `'pkg/sub'` 动态导入。
- **实现**：
  - **Python PEP 3149 风格 SOABI 多架构解析**：构建期在 `meson.build` 推导 `gqjs-abi<N>-<multiarch>`，`gum_quick_resolve_native_candidates()` 统一优先匹配 `.<SOABI>.so` 再回退 `.so`，全部经 `realpath` 规范化保证 ESM 单例语义；
  - **三档安全策略与目录隔离**：嵌入式 VM 默认 `GUM_QUICK_NATIVE_MODULES_DISABLED`；`ALLOWLIST` 严格校验 `realpath` 落在白名单目录内；`ALLOW_ALL` 供独立 `gqjs` CLI 使用；
  - **基于 GLib `GModule` 的加载与极简四阶段开发体验**：`g_module_open` 校验符号与 ABI 版本后锁外调用 `g_module_make_resident()` 驻留，每个 `GumQuickVm` 独立调用 `def->init()` 实例化隔离状态；配合公开 `GumQuickResource` + `attach_source()` + `run_in_thread()`，标准 `.so` 示例 [`examples/01_native_addon.c`](../examples/01_native_addon.c) 已无需手写 `pending_sources`/`active_ops`/`addon_flush`/`addon_has_pending_activity`。
