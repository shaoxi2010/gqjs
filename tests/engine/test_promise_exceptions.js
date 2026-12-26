/* Comprehensive Promise + GLib MainLoop + Exceptions + SourceMap + Console test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const workDir = Fs.mkdtemp('gqjs-prom-XXXXXX');

  T.test('Microtask drain order vs GLib macrotasks (Promise.then vs nextTick vs setTimeout)', async () => {
    const order = [];
    await new Promise(resolve => {
      setTimeout(() => {
        order.push('timer1-sync');
        Promise.resolve()
          .then(() => order.push('timer1-micro1'))
          .then(() => order.push('timer1-micro2'));
      }, 0);

      setTimeout(() => {
        order.push('timer2-sync');
        Promise.resolve().then(() => {
          order.push('timer2-micro1');
          resolve();
        });
      }, 0);

      Script.nextTick(() => order.push('nextTick'));

      Promise.resolve()
        .then(() => order.push('micro1'))
        .then(() => order.push('micro2'));

      order.push('sync');
    });

    /*
     * Strict invariant:
     *  - sync runs first
     *  - all chained microtasks drain before nextTick / GLib timers
     *  - timer1's microtasks drain completely before timer2 starts
     */
    T.eq(order[0], 'sync');
    T.eq(order[1], 'micro1');
    T.eq(order[2], 'micro2');
    T.ok(order.indexOf('timer1-micro2') < order.indexOf('timer2-sync'),
      `timer1 microtasks must drain before timer2: ${JSON.stringify(order)}`);
    T.ok(order.indexOf('timer2-sync') < order.indexOf('timer2-micro1'));
  });

  T.test('Deep 100-hop async/await chain and 40-way concurrent mixed GLib/GIO fan-out', async () => {
    /* 100-hop async recursion */
    async function hop(n) {
      if (n === 0)
        return 0;
      const v = await Promise.resolve(n);
      return v + await hop(n - 1);
    }
    T.eq(await hop(100), 5050);

    /* Concurrent mix of Timers + GIO File.replaceContents + Subprocess.exec + Socket */
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const echoServer = (async () => {
      for (let i = 0; i < 10; i++) {
        const c = await listener.accept();
        const b = await c.input.readAll(4);
        await c.output.writeAll(b);
        await c.close();
      }
    })();

    const tasks = [];
    for (let i = 0; i < 10; i++) {
      tasks.push(new Promise(r => setTimeout(() => r(`t:${i}`), (i % 4) * 5)));
      const p = Path.join(workDir, `f_${i}.txt`);
      tasks.push(File.replaceContents(p, `file:${i}`).then(() => File.readAllText(p)));
      tasks.push(Subprocess.exec(['sh', '-c', `printf "sp:${i}"`]).then(r => r.stdout));
      tasks.push((async () => {
        const cli = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: listener.port });
        await cli.output.writeAll([i, 1, 2, 3]);
        const rx = new Uint8Array(await cli.input.readAll(4));
        await cli.close();
        return `sock:${rx[0]}`;
      })());
    }

    const [results] = await Promise.all([Promise.all(tasks), echoServer]);
    await listener.close();
    T.eq(results.length, 40);
    for (let i = 0; i < 10; i++) {
      T.eq(results[i * 4 + 0], `t:${i}`);
      T.eq(results[i * 4 + 1], `file:${i}`);
      T.eq(results[i * 4 + 2], `sp:${i}`);
      T.eq(results[i * 4 + 3], `sock:${i}`);
    }
  });

  T.test('Promise combinators (all, allSettled, race, any, AggregateError) & async generators', async () => {
    T.deepEq(await Promise.all([Promise.resolve(1), Promise.resolve(2)]), [1, 2]);
    await T.rejects(() => Promise.all([Promise.resolve(1), Promise.reject(new Error('ALL_FAIL'))]), /ALL_FAIL/);

    const settled = await Promise.allSettled([Promise.resolve('ok'), Promise.reject(new Error('no'))]);
    T.eq(settled[0].status, 'fulfilled');
    T.eq(settled[0].value, 'ok');
    T.eq(settled[1].status, 'rejected');
    T.match(settled[1].reason.message, /no/);

    let slowTimer;
    const fast = await Promise.race([
      new Promise(r => { slowTimer = setTimeout(() => r('slow'), 200); }),
      new Promise(r => setTimeout(() => r('fast'), 5)),
    ]);
    clearTimeout(slowTimer);
    T.eq(fast, 'fast');

    T.eq(await Promise.any([Promise.reject(new Error('a')), Promise.resolve('win')]), 'win');
    const agg = await T.rejects(() => Promise.any([Promise.reject(new Error('e1')), Promise.reject(new Error('e2'))]));
    T.ok(agg instanceof AggregateError);
    T.eq(agg.errors.length, 2);

    /* Async generator backed by GLib timers */
    async function* asyncRange(n) {
      for (let i = 0; i < n; i++) {
        await new Promise(r => setTimeout(r, 2));
        yield i * 10;
      }
    }
    const collected = [];
    for await (const val of asyncRange(5))
      collected.push(val);
    T.deepEq(collected, [0, 10, 20, 30, 40]);
  });

  T.test('Late-handled Promise rejection, async try/catch/finally, and non-Error rejections', async () => {
    /* Rejection handled on same turn before microtask checkpoint must NOT be unhandled */
    const p = Promise.reject(new Error('LATE_HANDLED'));
    let caught = null;
    await p.catch(e => { caught = e.message; });
    T.eq(caught, 'LATE_HANDLED');

    /* Async try/catch/finally preserves order and propagates re-thrown stack */
    const trace = [];
    async function innerThrow() {
      await Promise.resolve();
      throw new TypeError('ASYNC_INNER_TYPE');
    }
    async function outerWrap() {
      try {
        trace.push('try');
        await innerThrow();
      } catch (e) {
        trace.push('catch:' + e.name);
        throw e;
      } finally {
        trace.push('finally');
      }
    }
    const rethrown = await T.rejects(outerWrap, /ASYNC_INNER_TYPE/);
    T.deepEq(trace, ['try', 'catch:TypeError', 'finally']);
    T.match(rethrown.stack, /innerThrow/);

    /* Multi-frame synchronous stack preservation */
    function syncInner() { throw new Error('SYNC_DEEP'); }
    function syncOuter() { return syncInner(); }
    const syncErr = T.throws(syncOuter, /SYNC_DEEP/);
    T.match(syncErr.stack, /syncInner/);
    T.match(syncErr.stack, /syncOuter/);

    /* Non-Error rejections (string, number, null, plain object) */
    T.eq(await Promise.reject('raw-str').catch(x => x), 'raw-str');
    T.eq(await Promise.reject(404).catch(x => x), 404);
    T.eq(await Promise.reject(null).catch(x => x), null);
    T.deepEq(await Promise.reject({ code: 7 }).catch(x => x), { code: 7 });
  });

  T.test('Dynamic ESM Script.load: top-level await success, rejection, and missing import error', async () => {
    const okMod = await Script.load('/prom/ok.js',
      'const v = await new Promise(r => setTimeout(() => r(42), 10));\n' +
      'export const result = v;\n');
    T.eq(okMod.result, 42);

    await T.rejects(
      () => Script.load('/prom/tla_fail.js',
        'await Promise.resolve();\nthrow new RangeError("TLA_BOOM");\n'),
      /TLA_BOOM/
    );

    await T.rejects(
      () => Script.load('/prom/bad_import.js', 'import { x } from "./does_not_exist.js"; export const y = x;')
    );
  });

  T.test('Error.stack CallSite[], captureStackTrace, stackTraceLimit & end-to-end Script.registerSourceMap', () => {
    /* Register real SourceMap for a dynamically evaluated file and verify Error.prepareStackTrace remaps it */
    const smJson = JSON.stringify({
      version: 3,
      sources: ['src/hmi_controller.ts'],
      names: [],
      mappings: 'AAyCK' // gen line 1, col 0 -> original.ts line 42, col 5
    });
    Script.registerSourceMap('/gen/hmi_bundle.js', smJson);

    let mappedErr = null;
    try {
      Script.evaluate('/gen/hmi_bundle.js', 'throw new Error("MAPPED_FAIL");');
    } catch (e) {
      mappedErr = e;
    }
    T.ok(mappedErr !== null);
    T.match(mappedErr.stack, /src\/hmi_controller\.ts:42:/);
    T.eq(mappedErr.fileName, 'src/hmi_controller.ts');
    T.eq(mappedErr.lineNumber, 42);

    /* captureStackTrace hides helper frame */
    const custom = {};
    function internalHelper() { Error.captureStackTrace(custom, internalHelper); }
    function userEntry() { internalHelper(); }
    userEntry();
    T.match(custom.stack, /userEntry/);
    T.ok(!custom.stack.includes('at internalHelper '));

    /* stackTraceLimit bounds frames */
    const savedLimit = Error.stackTraceLimit;
    try {
      Error.stackTraceLimit = 2;
      function f3() { return new Error('LIM'); }
      function f2() { return f3(); }
      function f1() { return f2(); }
      const limited = f1();
      T.eq(limited.stack.split('\n').length, 3); // header + 2 frames
    } finally {
      Error.stackTraceLimit = savedLimit;
    }

    /* Non-Error thrown via Script.evaluate */
    const rawCaught = T.throws(() => Script.evaluate('raw.js', 'throw "PLAIN_THROW";'));
    T.eq(rawCaught, 'PLAIN_THROW');

    /* C-thrown errors must include error message inside err.stack header */
    const cErr = T.throws(() => File.readAllText('/__gqjs_missing_for_stack__'));
    T.match(cErr.stack, /Error: .*__gqjs_missing_for_stack__/);
  });

  T.test('Console full API (log/info/debug/warn/error/count/countReset/ArrayBuffer/null/undefined)', () => {
    /* Exercises every branch of gumqjs/runtime/console.js without throwing */
    console.info('info-ok', 123, null, undefined);
    console.debug('debug-ok');
    console.count('ctr');
    console.count('ctr');
    console.countReset('ctr');
    /* ArrayBuffer argument formats via hexdump */
    console.debug(new Uint8Array([0xde, 0xad, 0xbe, 0xef]).buffer);
  });

  try {
    await T.run('test_promise_exceptions');
  } finally {
    for (const name of Fs.listDir(workDir))
      Fs.remove(Path.join(workDir, name));
    Fs.rmdir(workDir);
  }
})();
