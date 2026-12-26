/* Comprehensive ES runtime, Script, Timer, Int64/UInt64, NativePointer, Memory, Module & hexdump tests */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  T.test('runtime metadata and removed Frida/reversing globals & stubs', () => {
    T.eq(Script.runtime, 'QJS');
    T.match(Script.version, /^\d+\.\d+\.\d+/);
    T.eq(typeof Frida, 'undefined');
    T.eq(typeof rpc, 'undefined');
    T.eq(typeof send, 'undefined');
    T.eq(typeof recv, 'undefined');
    T.eq(typeof GLib, 'undefined');
    T.eq(typeof Process.enumerateThreads, 'undefined');
    T.eq(typeof Worker, 'undefined');
    T.eq(typeof Interceptor, 'undefined');
    T.eq(typeof Stalker, 'undefined');
    T.eq(typeof CModule, 'undefined');
    T.eq(typeof Kernel, 'undefined');
    T.eq(typeof Memory.allocAnsiString, 'undefined');
    T.eq(typeof NativePointer.prototype.sign, 'undefined');
    T.eq(typeof NativePointer.prototype.strip, 'undefined');
    T.eq(typeof NativePointer.prototype.blend, 'undefined');
    T.eq(typeof NativePointer.prototype.readVolatile, 'undefined');
    T.eq(typeof NativePointer.prototype.writeVolatile, 'undefined');
    T.eq(typeof Script._derefWeak, 'undefined');
    T.eq(typeof Module.prototype.ensureInitialized, 'undefined');
    T.eq(typeof Module.prototype.findSymbolByName, 'undefined');
  });

  T.test('quickjs-ng ES2023+ built-ins, BigInt, Proxy, native WeakRef', () => {
    const orig = [3, 1, 4, 1, 5];
    T.deepEq(orig.toSorted((a, b) => a - b), [1, 1, 3, 4, 5]);
    T.deepEq(orig, [3, 1, 4, 1, 5], 'toSorted must not mutate');
    T.deepEq([1, 2, 3].toReversed(), [3, 2, 1]);
    T.deepEq([10, 20, 30].with(1, 99), [10, 99, 30]);
    T.eq([1, 2, 3, 4].findLast(x => x % 2 === 1), 3);
    T.eq(Object.hasOwn({ a: 1 }, 'a'), true);
    T.eq(Object.hasOwn({ a: 1 }, 'toString'), false);

    const big = (1n << 128n) - 1n;
    T.eq(big >> 120n, 255n);

    const log = [];
    const px = new Proxy({ x: 10 }, {
      get(target, prop) { log.push(prop); return target[prop] * 2; }
    });
    T.eq(px.x, 20);
    T.deepEq(log, ['x']);

    let obj = { k: 123 };
    const wr = new WeakRef(obj);
    T.eq(wr.deref().k, 123);
    obj = null;
    gc();
    T.eq(wr.deref(), undefined);
  });

  T.test('Script.evaluate, Script.pin/unpin, and error paths', () => {
    T.eq(Script.evaluate('eval_ok.js', 'const a = 20; a + 22;'), 42);
    T.throws(() => Script.evaluate('bad_syn.js', 'function ('), /parse|expect/i);
    T.throws(() => Script.evaluate('bad_run.js', 'throw new RangeError("BOOM_EVAL");'), /BOOM_EVAL/);
    T.throws(() => Script.evaluate(123, '1'));

    Script.pin();
    Script.unpin();
  });

  T.test('Script.load dynamic ESM with relative imports and top-level await', async () => {
    const modA = await Script.load('/es_rt/a.js',
      'export const base = 40; export default function mul(x) { return x * 3; }');
    T.eq(modA.base, 40);
    T.eq(modA.default(7), 21);

    const modB = await Script.load('/es_rt/b.js',
      'import mul, { base } from "./a.js";\n' +
      'const asyncVal = await Promise.resolve(2);\n' +
      'export const answer = base + asyncVal;\n' +
      'export const tripled = mul(answer);\n');
    T.eq(modB.answer, 42);
    T.eq(modB.tripled, 126);

    await T.rejects(() => Script.load('/es_rt/bad.js', 'export const = ;'));
  });

  T.test('Script.bindWeak, unbindWeak (single & multi callback), and GC notification', async () => {
    let firedA = 0, firedB = 0, firedC1 = 0, firedC2 = 0;
    const aliveB = { name: 'b' };
    const aliveC = { name: 'c' };
    (() => {
      const a = { name: 'a' };
      Script.bindWeak(a, () => { firedA++; });

      const idB = Script.bindWeak(aliveB, () => { firedB++; });
      T.eq(Script.unbindWeak(idB), true);
      T.eq(Script.unbindWeak(idB), false);

      const idC1 = Script.bindWeak(aliveC, () => { firedC1++; });
      const idC2 = Script.bindWeak(aliveC, () => { firedC2++; });
      T.eq(Script.unbindWeak(idC1), true);
      T.eq(firedC1, 1);
      T.eq(firedC2, 0);
      T.eq(Script.unbindWeak(idC2), true);
    })();
    gc();
    await new Promise(r => setTimeout(r, 20));
    T.eq(firedA, 1);
    T.eq(firedB, 1);
    T.eq(firedC1, 1);
    T.eq(firedC2, 1);
    T.eq(aliveB.name, 'b');
    T.eq(aliveC.name, 'c');

    T.throws(() => Script.bindWeak(123, () => {}));
    T.eq(Script.unbindWeak(999999), false);
  });

  T.test('Timers: setTimeout, clearTimeout, setImmediate, clearImmediate, setInterval', async () => {
    let cancelledFired = false;
    clearTimeout(setTimeout(() => { cancelledFired = true; }, 10));

    let immCancelled = false;
    clearImmediate(setImmediate(() => { immCancelled = true; }));

    /* Clearing unknown ID is a safe no-op */
    clearTimeout(999999);
    clearInterval(999999);

    const got = await new Promise(resolve => {
      setTimeout((x, y) => resolve(x + y), 10, 17, 25);
    });
    T.eq(got, 42);

    const ticks = [];
    await new Promise(resolve => {
      const iv = setInterval((tag) => {
        ticks.push(tag + ticks.length);
        if (ticks.length === 3) {
          clearInterval(iv);
          resolve();
        }
      }, 10, 't');
    });
    T.deepEq(ticks, ['t0', 't1', 't2']);
    T.eq(cancelledFired, false);
    T.eq(immCancelled, false);
  });

  T.test('Int64 & UInt64 complete operator matrix, boundaries, and error paths', () => {
    const a = int64('0x7ffffffffffffff0');
    T.eq(a.add(15).toString(16), '7fffffffffffffff');
    T.eq(int64(-100).add(42).toNumber(), -58);
    T.eq(int64(100).sub(150).toNumber(), -50);
    T.eq(int64(0xf0).and(0x3c).toNumber(), 0x30);
    T.eq(int64(0xf0).or(0x0f).toNumber(), 0xff);
    T.eq(int64(0xff).xor(0x0f).toNumber(), 0xf0);
    T.eq(int64(1).shl(40).shr(32).toNumber(), 256);
    T.eq(int64(0).not().toNumber(), -1);
    T.eq(int64(10).compare(20), -1);
    T.eq(int64(20).compare(20), 0);
    T.eq(int64(30).compare(20), 1);
    T.eq(int64(42).equals(int64('42')), true);
    T.eq(int64(42).valueOf(), 42);
    T.eq(JSON.stringify(int64('-123456789012345')), '"-123456789012345"');

    /* UInt64 full operator matrix */
    const u = uint64('0xfffffffffffffffe');
    T.eq(u.add(1).toString(16), 'ffffffffffffffff');
    T.eq(uint64(100).sub(30).toNumber(), 70);
    T.eq(uint64(0xf0).and(0x3c).toNumber(), 0x30);
    T.eq(uint64(0xf0).or(0x0f).toNumber(), 0xff);
    T.eq(uint64(0xff).xor(0x0f).toNumber(), 0xf0);
    T.eq(uint64(1).shl(40).shr(32).toNumber(), 256);
    T.eq(uint64(0).not().toString(16), 'ffffffffffffffff');
    T.eq(uint64('0xffffffffffffffff').compare(uint64(0)), 1);
    T.eq(uint64(0x1234).equals(uint64('0x1234')), true);
    T.eq(uint64(77).valueOf(), 77);
    T.eq(JSON.stringify(uint64('18446744073709551615')), '"18446744073709551615"');

    T.throws(() => int64('not-a-number'));
    T.throws(() => uint64('not-a-number'));
    T.throws(() => uint64(-1));
  });

  T.test('NativePointer arithmetic, all typed read/write (with offsets), and ArrayBuffer.wrap/unwrap', () => {
    T.eq(NULL.isNull(), true);
    T.eq(ptr('0x1000').isNull(), false);
    T.eq(ptr('0x1000').add(0x20).sub(0x10).toString(), '0x1010');
    T.eq(ptr('0x1234').and(0xff).toUInt32(), 0x34);
    T.eq(ptr('0x1200').or(0x56).toUInt32(), 0x1256);
    T.eq(ptr('0x00ff').xor(0x0f).toUInt32(), 0xf0);
    T.eq(ptr('0x10').shl(4).shr(2).toUInt32(), 0x40);
    T.eq(ptr(0).not().isNull(), false);
    T.eq(ptr('0x2000').compare(ptr('0x1000')), 1);
    T.eq(ptr('0x2000').equals(ptr('0x2000')), true);
    T.eq(JSON.stringify(ptr('0x1234')), '"0x1234"');
    T.throws(() => ptr('not-a-ptr'));

    const buf = Memory.alloc(256);
    T.eq(buf.isNull(), false);

    buf.writeS8(-123); T.eq(buf.readS8(), -123);
    buf.writeU8(250); T.eq(buf.readU8(), 250);
    buf.writeS16(-32000); T.eq(buf.readS16(), -32000);
    buf.writeU16(65000); T.eq(buf.readU16(), 65000);
    buf.writeS32(-123456789); T.eq(buf.readS32(), -123456789);
    buf.writeU32(0xdeadbeef); T.eq(buf.readU32(), 0xdeadbeef);
    buf.writeS64(int64('-9000000000000')); T.eq(buf.readS64().toString(), '-9000000000000');
    buf.writeU64(uint64('0x1122334455667788')); T.eq(buf.readU64().toString(16), '1122334455667788');
    buf.writeLong(int64('-123456789')); T.eq(buf.readLong().toNumber(), -123456789);
    buf.writeULong(uint64('987654321')); T.eq(buf.readULong().toNumber(), 987654321);
    buf.writeShort(-1234); T.eq(buf.readShort(), -1234);
    buf.writeUShort(54321); T.eq(buf.readUShort(), 54321);
    buf.writeInt(-77777); T.eq(buf.readInt(), -77777);
    buf.writeUInt(888888); T.eq(buf.readUInt(), 888888);
    buf.writeFloat(3.5); T.approx(buf.readFloat(), 3.5, 1e-5);
    buf.writeDouble(3.141592653589793); T.approx(buf.readDouble(), 3.141592653589793, 1e-12);
    buf.writePointer(ptr('0x12345678')); T.eq(buf.readPointer().toString(), '0x12345678');

    /* Explicit offset argument in read/write */
    buf.writeS32(111, 32);
    buf.writeS32(222, 36);
    T.eq(buf.readS32(32), 111);
    T.eq(buf.readS32(36), 222);

    /* Strings (UTF-8, UTF-16, CString with explicit length) */
    const u8p = Memory.allocUtf8String('你好, gqjs!');
    T.eq(u8p.readUtf8String(), '你好, gqjs!');
    T.eq(u8p.readCString(6), '你好');

    const u16p = Memory.allocUtf16String('Hello UTF16 世界');
    T.eq(u16p.readUtf16String(), 'Hello UTF16 世界');

    /* Zero-copy ArrayBuffer.wrap bidirectional mutation + unwrap on both wrapped and native ArrayBuffers */
    const ab = ArrayBuffer.wrap(buf, 16);
    T.eq(ab.unwrap().equals(buf), true);
    const view = new Uint8Array(ab);
    view[0] = 0x5a;
    view[15] = 0xa5;
    T.eq(buf.readU8(), 0x5a);
    T.eq(buf.add(15).readU8(), 0xa5);

    const regularAb = new ArrayBuffer(8);
    new Uint8Array(regularAb)[0] = 0x77;
    const rawPtr = regularAb.unwrap();
    T.eq(rawPtr.isNull(), false);
    T.eq(rawPtr.readU8(), 0x77);
  });

  T.test('Memory.alloc/copy (overlapping memmove)/dup & Module surface + error paths', () => {
    T.throws(() => Memory.alloc(0), /invalid size/i);
    T.throws(() => Memory.alloc(-5));

    const mem = Memory.alloc(16);
    mem.writeByteArray([0, 1, 2, 3, 4, 5, 6, 7]);
    /* Forward overlapping copy: mem[2..7] <- mem[0..5] */
    Memory.copy(mem.add(2), mem, 6);
    T.bufEq(mem.readByteArray(8), [0, 1, 0, 1, 2, 3, 4, 5]);
    /* Backward overlapping copy: mem[0..5] <- mem[2..7] */
    Memory.copy(mem, mem.add(2), 6);
    T.bufEq(mem.readByteArray(6), [0, 1, 2, 3, 4, 5]);
    /* Zero-length copy is a no-op */
    Memory.copy(mem, mem, 0);

    const duped = Memory.dup(mem, 6);
    T.bufEq(duped.readByteArray(6), [0, 1, 2, 3, 4, 5]);

    /* Module constructor guard, load, toJSON, global/module export lookup errors */
    T.throws(() => new Module(), /not user-instantiable/i);
    const libm = Module.load('libm.so.6');
    T.ok(libm.name.includes('libm'));
    T.ok(libm.path.includes('libm'));
    const mj = libm.toJSON();
    T.eq(mj.name, libm.name);
    T.eq(mj.path, libm.path);
    T.ok(libm.getExportByName('cos') instanceof NativePointer);
    T.eq(libm.findExportByName('__gqjs_missing_sym__'), null);
    T.throws(() => libm.getExportByName('__gqjs_missing_sym__'), /unable to find export/);
    T.eq(Module.findGlobalExportByName('__gqjs_missing_global__'), null);
    T.throws(() => Module.getGlobalExportByName('__gqjs_missing_global__'), /unable to find global export/);
    T.throws(() => Module.load('/__gqjs_missing_lib__.so'));
  });

  T.test('hexdump ArrayBuffer & NativePointer options and range errors', () => {
    const ab = new Uint8Array([0x41, 0x42, 0x43, 0x44, 0x0a, 0x01]).buffer;
    const dump = hexdump(ab, { header: true, ansi: false });
    T.match(dump, /41 42 43 44/);
    T.match(dump, /ABCD/);

    const noHdr = hexdump(ab, { header: false, offset: 2, length: 2, ansi: true });
    T.match(noHdr, /43/);
    T.match(noHdr, /44/);
    T.match(noHdr, /\x1b\[/);

    const p = Memory.alloc(4);
    p.writeByteArray([0xde, 0xad, 0xbe, 0xef]);
    T.match(hexdump(p, { length: 4, header: false }), /de ad be ef/);

    T.throws(() => hexdump(ab, { offset: 100 }), /beyond the end/i);
    T.throws(() => hexdump(null));
    T.throws(() => hexdump({}));
  });

  T.test('Core hardening regressions (FFI, NativeCallback, UInt64, UTF-16, timers, console)', () => {
    /* P0-01: valid abi + invalid scheduling must throw cleanly without double-free */
    const absAddr = Module.getGlobalExportByName('abs');
    T.throws(() => new NativeFunction(absAddr, 'int', ['int'], { abi: 'default', scheduling: 'bogus' }));
    T.throws(() => new SystemFunction(absAddr, 'int', ['int'], { abi: 'default', scheduling: 'bogus' }));

    /* P0-02: clearTimeout() 0-arg is a safe no-op; NativeFunction.apply() short-arg guards */
    T.eq(clearTimeout(), false);
    const cAbs = new NativeFunction(absAddr, 'int', ['int']);
    T.throws(() => cAbs.apply());
    T.throws(() => cAbs.apply(null));

    /* P0-06: NativeCallback negative small-integer sign-extension & invalid struct rejection */
    const cbS8 = new NativeCallback(x => x - 10, 'int8', ['int8']);
    const callS8 = new NativeFunction(cbS8, 'int8', ['int8']);
    T.eq(callS8(5), -5);
    const cbS16 = new NativeCallback(x => x - 1000, 'int16', ['int16']);
    const callS16 = new NativeFunction(cbS16, 'int16', ['int16']);
    T.eq(callS16(500), -500);
    T.throws(() => new NativeFunction(absAddr, 'int', [['void']]));
    T.throws(() => new NativeFunction(absAddr, 'int', [[]]));
    const cyclic = [];
    cyclic.push(cyclic);
    T.throws(() => new NativeFunction(absAddr, 'int', [cyclic]));

    /* P1-03: UTF-16 surrogate pair (non-BMP emoji) round-trip */
    const u16 = Memory.allocUtf16String('A😀B');
    T.eq(u16.readUtf16String(), 'A😀B');
    const u16Buf = Memory.alloc(32);
    u16Buf.writeUtf16String('X🚀Y');
    T.eq(u16Buf.readUtf16String(), 'X🚀Y');

    /* P1-04 & P1-05: 0-byte ArrayBuffer.unwrap() returns valid NativePointer; non-AB throws cleanly */
    T.ok(new ArrayBuffer(0).unwrap() instanceof NativePointer);
    T.throws(() => ArrayBuffer.prototype.unwrap.call({}));
    T.ok(new UInt64('0xffffffffffffffff').valueOf() > 0);
    T.eq(new Int64('-9223372036854775808').toString(16), '-8000000000000000');

    /* Memory.copy NULL guard & console.log(Symbol) safety */
    const m = Memory.alloc(8);
    T.throws(() => Memory.copy(NULL, m, 4));
    T.throws(() => Memory.copy(m, NULL, 4));
    console.debug(Symbol('sym-log-ok'));
  });

  T.test('SourceMap v3 parsing via built-in QuickJS JSON (without json-glib)', () => {
    const validWithNames = JSON.stringify({
      version: 3,
      sources: ['src/app.ts'],
      names: ['greet'],
      mappings: 'AAAA,IAAIA;AACAA',
    });
    const sm1 = new SourceMap(validWithNames);
    T.deepEq(sm1.resolve({ line: 1, column: 0 }), {
      source: 'src/app.ts', line: 1, column: 0, name: null,
    });
    T.deepEq(sm1.resolve({ line: 1, column: 4 }), {
      source: 'src/app.ts', line: 1, column: 4, name: 'greet',
    });
    T.deepEq(sm1.resolve({ line: 2, column: 0 }), {
      source: 'src/app.ts', line: 2, column: 4, name: 'greet',
    });
    T.eq(sm1.resolve({ line: 99, column: 0 }), null);

    /* Optional 'names' omitted or non-string degrades cleanly without poisoning ctx */
    const validNoNames = JSON.stringify({
      version: 3,
      sources: ['src/only.js'],
      mappings: 'AAAA',
    });
    const sm2 = new SourceMap(validNoNames);
    T.deepEq(sm2.resolve({ line: 1, column: 0 }), {
      source: 'src/only.js', line: 1, column: 0, name: null,
    });
    const smBadNames = new SourceMap(JSON.stringify({
      version: 3,
      sources: ['src/only.js'],
      names: [123],
      mappings: 'AAAA',
    }));
    T.deepEq(smBadNames.resolve({ line: 1, column: 0 }), {
      source: 'src/only.js', line: 1, column: 0, name: null,
    });

    /* Invalid JSON, malformed SourceMap objects, and bad VLQ must throw cleanly */
    T.throws(() => new SourceMap('{not valid json'), /invalid source map/i);
    T.throws(() => new SourceMap('null'), /invalid source map/i);
    T.throws(() => new SourceMap('[]'), /invalid source map/i);
    T.throws(() => new SourceMap('123'), /invalid source map/i);
    T.throws(() => new SourceMap('{"mappings":"AAAA"}'), /invalid source map/i);
    T.throws(() => new SourceMap('{"sources":[123],"mappings":"AAAA"}'), /invalid source map/i);
    T.throws(() => new SourceMap('{"sources":["a.js"]}'), /invalid source map/i);
    T.throws(() => new SourceMap('{"sources":["a.js"],"mappings":42}'), /invalid source map/i);
    T.throws(() => new SourceMap('{"sources":["a.js"],"mappings":"!!!"}'), /invalid source map/i);

    /* Inline base64 SourceMap extraction & stack trace resolution */
    const b64 = Base64.encode(validWithNames);
    const err = (() => {
      try {
        Script.evaluate('bundle.js', `throw new Error('boom');\n//# sourceMappingURL=data:application/json;base64,${b64}`);
      } catch (e) {
        return e;
      }
      return null;
    })();
    T.ok(err instanceof Error);
    T.match(String(err.stack), /src\/app\.ts:1/);
  });

  await T.run('test_es_runtime');
})();
