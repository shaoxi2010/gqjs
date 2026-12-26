/*
 * Example 01: Zero-glue FFI against system C libraries & Linux syscalls
 *
 * Highlights why gqjs excels at native Linux scripting:
 *  - Dynamically load any .so via Module.load() with zero C compiler or bindings
 *  - Call C functions via NativeFunction (libm math, libc clock_gettime, uname)
 *  - Capture POSIX errno atomically via SystemFunction
 *  - Pass JS functions as real C function pointers (NativeCallback -> libc qsort)
 *  - Share memory zero-copy between C and JS TypedArrays (ArrayBuffer.wrap)
 *
 * Run:
 *   gqjs run examples/01_ffi_system_clib.js
 */

/* 1. Load libm.so.6 and bind math functions directly via libffi */
const libm = Module.load('libm.so.6');
const c_hypot = new NativeFunction(libm.getExportByName('hypot'), 'double', ['double', 'double']);
const c_sin = new NativeFunction(libm.getExportByName('sin'), 'double', ['double']);

const h = c_hypot(3.0, 4.0);
const s = c_sin(Math.PI / 2);
if (Math.abs(h - 5.0) > 1e-12 || Math.abs(s - 1.0) > 1e-12)
  throw new Error(`libm check failed: hypot=${h}, sin=${s}`);

/* 2. Call libc clock_gettime(CLOCK_MONOTONIC, struct timespec *) */
const CLOCK_MONOTONIC = 1;
const clock_gettime = new NativeFunction(
  Module.getGlobalExportByName('clock_gettime'),
  'int', ['int', 'pointer']
);
const ts = Memory.alloc(16); // LP64 struct timespec { int64_t tv_sec; int64_t tv_nsec; }
if (clock_gettime(CLOCK_MONOTONIC, ts) !== 0)
  throw new Error('clock_gettime failed');
const sec = ts.readS64().toNumber();
const nsec = ts.add(8).readS64().toNumber();
if (sec < 0 || nsec < 0 || nsec >= 1e9)
  throw new Error(`invalid timespec: ${sec}.${nsec}`);

/* 3. Call libc uname(struct utsname *) and decode fixed C string fields */
const uname = new NativeFunction(
  Module.getGlobalExportByName('uname'),
  'int', ['pointer']
);
const uts = Memory.alloc(65 * 6); // Linux _UTSNAME_LENGTH = 65, 6 fields
if (uname(uts) !== 0)
  throw new Error('uname failed');
const sysname = uts.readUtf8String();
const machine = uts.add(65 * 4).readUtf8String();

/* 4. SystemFunction captures errno cleanly right after the syscall */
const O_RDONLY = 0;
const c_open = new SystemFunction(
  Module.getGlobalExportByName('open'),
  'int', ['pointer', 'int']
);
const c_strerror = new NativeFunction(
  Module.getGlobalExportByName('strerror'),
  'pointer', ['int']
);
const missingPath = Memory.allocUtf8String('/__gqjs_example_does_not_exist__');
const openRes = c_open(missingPath, O_RDONLY);
const errText = c_strerror(openRes.errno).readUtf8String();
if (openRes.value !== -1 || openRes.errno === 0)
  throw new Error(`expected ENOENT from open(), got ${JSON.stringify(openRes)}`);

/* 5. Pass a JS NativeCallback directly into libc qsort() over zero-copy memory */
const qsort = new NativeFunction(
  Module.getGlobalExportByName('qsort'),
  'void', ['pointer', 'size_t', 'size_t', 'pointer']
);
const compareI32 = new NativeCallback(
  (aPtr, bPtr) => aPtr.readS32() - bPtr.readS32(),
  'int', ['pointer', 'pointer']
);

const count = 8;
const buf = Memory.alloc(count * 4);
const view = new Int32Array(ArrayBuffer.wrap(buf, count * 4));
view.set([42, -7, 100, 0, 15, -99, 8, 42]);

qsort(buf, count, 4, compareI32);

const sorted = Array.from(view);
const expected = [-99, -7, 0, 8, 15, 42, 42, 100];
if (JSON.stringify(sorted) !== JSON.stringify(expected))
  throw new Error(`qsort mismatch: ${JSON.stringify(sorted)}`);

/* 6. Built-in hexdump() inspects raw C memory cleanly for diagnostics */
const dump = hexdump(buf, { length: 16, header: false });
if (!dump.includes('9d ff ff ff'))
  throw new Error(`unexpected hexdump output:\n${dump}`);

console.log(
  `[01_ffi_system_clib] OK | ${sysname}/${machine} | hypot(3,4)=${h} | ` +
  `open errno=${openRes.errno} (${errText}) | qsort=${sorted.join(',')}`
);
