/* Comprehensive ES runtime, Script, Timer, BigInt, WeakRef/FinalizationRegistry & sandbox surface tests */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  T.test('runtime metadata and removed Frida/FFI/raw-memory globals', () => {
    T.eq(Script.runtime, 'QJS');
    T.match(Script.version, /^\d+\.\d+\.\d+/);

    const removedGlobals = [
      'Frida', 'rpc', 'send', 'recv', 'GLib', 'Worker',
      'Interceptor', 'Stalker', 'CModule', 'Kernel',
      'Memory', 'Module', 'NativePointer', 'NativeFunction',
      'SystemFunction', 'NativeCallback', 'Int64', 'UInt64',
      'int64', 'uint64', 'ptr', 'NULL', 'hexdump', 'SourceMap',
    ];
    for (const name of removedGlobals)
      T.eq(typeof globalThis[name], 'undefined', `${name} must not exist`);

    T.eq(typeof Process.enumerateThreads, 'undefined');
    T.eq(typeof Script.bindWeak, 'undefined');
    T.eq(typeof Script.unbindWeak, 'undefined');
    T.eq(typeof Script._derefWeak, 'undefined');
    T.eq(typeof Script.registerSourceMap, 'undefined');
    T.eq(typeof Script._findSourceMap, 'undefined');
    T.eq(typeof ArrayBuffer.wrap, 'undefined');
    T.eq(typeof ArrayBuffer.prototype.unwrap, 'undefined');
    T.eq(typeof OutputStream.prototype.writeMemoryRegion, 'undefined');
  });

  T.test('quickjs-ng ES2023+ built-ins, BigInt, Proxy, WeakRef & FinalizationRegistry', async () => {
    const orig = [3, 1, 4, 1, 5];
    T.deepEq(orig.toSorted((a, b) => a - b), [1, 1, 3, 4, 5]);
    T.deepEq(orig, [3, 1, 4, 1, 5], 'toSorted must not mutate');
    T.deepEq([1, 2, 3].toReversed(), [3, 2, 1]);
    T.deepEq([10, 20, 30].with(1, 99), [10, 99, 30]);
    T.eq([1, 2, 3, 4].findLast(x => x % 2 === 1), 3);
    T.eq(Object.hasOwn({ a: 1 }, 'a'), true);
    T.eq(Object.hasOwn({ a: 1 }, 'toString'), false);

    /* Native 64-bit / arbitrary-precision BigInt arithmetic & boundaries */
    const big = (1n << 128n) - 1n;
    T.eq(big >> 120n, 255n);
    T.eq((0x7ffffffffffffff0n + 15n).toString(16), '7fffffffffffffff');
    T.eq((-9223372036854775808n).toString(16), '-8000000000000000');
    T.eq((0xfffffffffffffffen + 1n).toString(16), 'ffffffffffffffff');

    const log = [];
    const px = new Proxy({ x: 10 }, {
      get(target, prop) { log.push(prop); return target[prop] * 2; }
    });
    T.eq(px.x, 20);
    T.deepEq(log, ['x']);

    /* Native WeakRef + FinalizationRegistry */
    const finalized = [];
    const reg = new FinalizationRegistry(held => finalized.push(held));
    const token = {};
    let objA = { k: 123 };
    let objB = { k: 456 };
    const wr = new WeakRef(objA);
    reg.register(objA, 'a');
    reg.register(objB, 'b', token);
    T.eq(reg.unregister(token), true);
    T.eq(reg.unregister(token), false);
    T.eq(wr.deref().k, 123);
    objA = null;
    objB = null;
    gc();
    await new Promise(r => setTimeout(r, 20));
    T.eq(wr.deref(), undefined);
    T.deepEq(finalized, ['a']);
  });

  T.test('Script.evaluate, Script.pin/unpin, and error paths', () => {
    T.eq(Script.evaluate('eval_ok.js', 'const a = 20; a + 22;'), 42);
    T.throws(() => Script.evaluate('bad_syn.js', 'function ('), /parse|expect/i);
    T.throws(() => Script.evaluate('bad_run.js', 'throw new RangeError("BOOM_EVAL");'), /BOOM_EVAL/);
    T.throws(() => Script.evaluate(123, '1'));

    Script.pin();
    Script.unpin();
    T.throws(() => Script.unpin(), /not pinned/i);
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

    /* Relative Script.load populates import.meta and returns namespace directly */
    const relMod = await Script.load('./rel_virtual_es.js',
      'export const url = import.meta.url; export const val = 73;');
    T.eq(relMod.val, 73);
    T.ok(relMod.url.endsWith('/rel_virtual_es.js'));

    /* Caught runtime throw in Script.load must not leak a phantom unhandled rejection */
    await T.rejects(() => Script.load('/es_rt/runtime_boom.js',
      'throw new Error("RT_MOD_BOOM");'), /RT_MOD_BOOM/);
  });

  T.test('Timers: setTimeout, clearTimeout, setImmediate, clearImmediate, setInterval', async () => {
    let cancelledFired = false;
    clearTimeout(setTimeout(() => { cancelledFired = true; }, 10));

    let immCancelled = false;
    clearImmediate(setImmediate(() => { immCancelled = true; }));

    /* Clearing unknown or omitted ID is a safe no-op returning undefined (Node.js/WHATWG) */
    T.eq(clearTimeout(), undefined);
    T.eq(clearTimeout(999999), undefined);
    T.eq(clearInterval(999999), undefined);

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

  T.test('Core hardening regressions (console formatting, runtime isolation, AbortSignal, timer ordering)', async () => {
    console.debug(Symbol('sym-log-ok'));
    console.debug(new ArrayBuffer(8));
    console.debug('fmt %s=%d %i %f %%', 'k', 42, Symbol('sym-i'), Symbol('sym-f'));
    console.debug('fmt sym-d=%d', Symbol('sym-d'));

    /* Internal runtime modules must not be importable or shadowable by user scripts
     * (including via file:// URI canonicalization bypass) */
    await T.rejects(() => import('/gumqjs/runtime/core.js'));
    await T.rejects(() => import('file:///gumqjs/runtime/abort.js'));
    await T.rejects(() => import('file:///tmp/../gumqjs/runtime/core.js'));
    await T.rejects(() => Script.load('/gumqjs/runtime/evil.js', 'export const x = 1;'));

    /* AbortSignal addEventListener { signal } auto-unbind and { handleEvent } */
    const ac = new AbortController();
    const unbind = new AbortController();
    let hits = 0;
    const listenerObj = { handleEvent() { hits += 10; } };
    ac.signal.addEventListener('abort', () => { hits += 1; }, { signal: unbind.signal });
    ac.signal.addEventListener('abort', listenerObj);
    unbind.abort();
    ac.abort('stop');
    T.eq(hits, 10);

    /* setTimeout(0) fires before delayed timer; setInterval(fn, 0) clamps >= 1ms */
    const order = [];
    await new Promise(resolve => {
      setTimeout(() => order.push('d15'), 15);
      setTimeout(() => order.push('d0'), 0);
      setTimeout(() => resolve(), 30);
    });
    T.deepEq(order, ['d0', 'd15']);

    let ivTicks = 0;
    await new Promise(resolve => {
      const iv = setInterval(() => {
        ivTicks++;
        if (ivTicks >= 3) {
          clearInterval(iv);
          resolve();
        }
      }, 0);
    });
    T.eq(ivTicks, 3);
  });

  await T.run('test_es_runtime');
})();
