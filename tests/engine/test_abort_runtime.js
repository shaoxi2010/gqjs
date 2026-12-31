/* AbortController/AbortSignal, timeout, performance/queueMicrotask, Crypto CSPRNG & Console tests */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const workDir = Fs.mkdtemp('gqjs-abort-XXXXXX');

  T.test('No browser DOM globals leaked into globalThis', () => {
    T.eq('DOMException' in globalThis, false);
    T.eq('Event' in globalThis, false);
    T.eq('CustomEvent' in globalThis, false);
    T.eq('EventTarget' in globalThis, false);
    T.eq('URL' in globalThis, false);
    T.eq('URLSearchParams' in globalThis, false);
    T.eq('structuredClone' in globalThis, false);
    T.eq('atob' in globalThis, false);
    T.eq('btoa' in globalThis, false);
    T.eq('crypto' in globalThis, false);
  });

  T.test('AbortController, AbortSignal.abort/timeout/any & sleep cancellation', async () => {
    T.ok(T.throws(() => new AbortSignal()) instanceof TypeError);
    /* Hybrid C base: zero extra prototype hop & Reflect.construct gate */
    T.eq(Object.getPrototypeOf(AbortSignal.prototype), Object.prototype);
    const baseCtor = Object.getPrototypeOf(AbortSignal);
    T.ok(T.throws(() => Reflect.construct(baseCtor, [], AbortSignal)) instanceof TypeError);
    T.ok(T.throws(() => new baseCtor()) instanceof TypeError);
    /* IIFE bootstrap leaves zero internal primitives on globalThis / Script */
    for (const k of ['_setTimeout', '_setInterval', '_setTimerKeepAlive', '_emitLog',
        '_emitError', '_setUnhandledExceptionCallback', '_createCancellable', '_registerAbortRuntime']) {
      T.eq(k in globalThis, false);
    }
    T.eq('_load' in Script, false);
    T.eq('_untrackModule' in Script, false);

    const ac = new AbortController();
    const { signal } = ac;
    T.ok(signal instanceof AbortSignal);
    T.eq(signal.aborted, false);
    T.eq(signal.reason, undefined);
    signal.throwIfAborted();

    let onabortFired = 0;
    let listenerFired = 0;
    let removedFired = 0;
    const removedCb = () => { removedFired++; };
    signal.onabort = ev => {
      T.eq(ev.type, 'abort');
      T.eq(ev.target, signal);
      onabortFired++;
    };
    signal.addEventListener('abort', () => { listenerFired++; });
    signal.addEventListener('abort', removedCb);
    signal.removeEventListener('abort', removedCb);

    ac.abort();
    ac.abort('ignored-second-reason');
    T.eq(signal.aborted, true);
    T.ok(signal.reason instanceof Error);
    T.eq(signal.reason.name, 'AbortError');
    T.eq(signal.reason.code, 'ABORT_ERR');
    T.eq(onabortFired, 1);
    T.eq(listenerFired, 1);
    T.eq(removedFired, 0);
    const thrown = T.throws(() => signal.throwIfAborted());
    T.eq(thrown, signal.reason);

    /* Custom abort reason */
    const customSig = AbortSignal.abort('user-cancelled');
    T.eq(customSig.aborted, true);
    T.eq(customSig.reason, 'user-cancelled');

    /* AbortSignal.timeout fires TimeoutError */
    const t0 = performance.now();
    const tSig = AbortSignal.timeout(25);
    T.eq(tSig.aborted, false);
    await new Promise(resolve => tSig.addEventListener('abort', resolve, { once: true }));
    T.eq(tSig.aborted, true);
    T.ok(tSig.reason instanceof Error);
    T.eq(tSig.reason.name, 'TimeoutError');
    T.eq(tSig.reason.code, 'TIMEOUT_ERR');
    T.ok(performance.now() - t0 >= 15);

    T.ok(T.throws(() => AbortSignal.timeout(-1)) instanceof TypeError);
    T.ok(T.throws(() => AbortSignal.timeout(NaN)) instanceof TypeError);

    /* AbortSignal.any: pre-aborted & dynamic propagation */
    const preAny = AbortSignal.any([new AbortController().signal, AbortSignal.abort('first'), AbortSignal.abort('second')]);
    T.eq(preAny.aborted, true);
    T.eq(preAny.reason, 'first');

    const c1 = new AbortController();
    const c2 = new AbortController();
    const dynAny = AbortSignal.any([c1.signal, c2.signal]);
    T.eq(dynAny.aborted, false);
    let anyFired = false;
    dynAny.addEventListener('abort', () => { anyFired = true; });
    c2.abort('from-c2');
    T.eq(dynAny.aborted, true);
    T.eq(dynAny.reason, 'from-c2');
    T.eq(anyFired, true);

    /* Repeated AbortSignal.any on long-lived AbortController prunes dead/aborted dependents */
    const longLived = new AbortController();
    for (let i = 0; i < 64; i++) {
      const sub = new AbortController();
      const merged = AbortSignal.any([longLived.signal, sub.signal]);
      if (i % 2 === 0)
        sub.abort('done');
      else
        T.eq(merged.aborted, false);
    }
    gc();
    const finalMerged = AbortSignal.any([longLived.signal]);
    longLived.abort('final-stop');
    T.eq(finalMerged.aborted, true);
    T.eq(finalMerged.reason, 'final-stop');

    /* sleep(ms, signal) / { signal } / { timeout } cancellation */
    const sAc = new AbortController();
    setTimeout(() => sAc.abort('wake-up'), 20);
    const sleepStart = performance.now();
    const sErr = await T.rejects(() => sleep(5000, { signal: sAc.signal }));
    T.eq(sErr, 'wake-up');
    T.ok(performance.now() - sleepStart < 500);

    const preSleepErr = await T.rejects(() => sleep(5000, AbortSignal.abort('already')));
    T.eq(preSleepErr, 'already');

    const sleepTimeoutErr = await T.rejects(() => sleep(5000, { timeout: 20 }));
    T.ok(sleepTimeoutErr instanceof Error && sleepTimeoutErr.name === 'TimeoutError' && sleepTimeoutErr.code === 'TIMEOUT_ERR');
  });

  T.test('performance.now/timeOrigin & queueMicrotask ordering', async () => {
    T.ok(typeof performance.timeOrigin === 'number' && Number.isFinite(performance.timeOrigin) && performance.timeOrigin >= 0);
    const a = performance.now();
    await sleep(10);
    const b = performance.now();
    T.ok(b > a);

    const order = [];
    await new Promise(resolve => {
      queueMicrotask(() => order.push('q1'));
      Promise.resolve().then(() => order.push('p1'));
      queueMicrotask(() => {
        order.push('q2');
        resolve();
      });
      order.push('sync');
    });
    T.deepEq(order, ['sync', 'q1', 'p1', 'q2']);
    T.ok(T.throws(() => queueMicrotask('not-a-fn')) instanceof TypeError);
  });

  T.test('Bounded microtask drain yields to timers (no legacy Script.nextTick)', async () => {
    T.eq(typeof Script.nextTick, 'undefined');

    /* Runaway queueMicrotask loop (>10000 ticks) must still let setTimeout(0) fire. */
    const microTicks = await new Promise(resolve => {
      setTimeout(() => {
        let stopped = false;
        let ticks = 0;
        setTimeout(() => { stopped = true; }, 0);
        function spin() {
          ticks++;
          if (stopped)
            resolve(ticks);
          else
            queueMicrotask(spin);
        }
        spin();
      }, 0);
    });
    T.ok(microTicks >= 10000);

    /* Chained Promise.then spin (>10000 jobs) also yields cleanly to timers. */
    const promiseTicks = await new Promise(resolve => {
      setTimeout(() => {
        let stopped = false;
        let ticks = 0;
        setTimeout(() => { stopped = true; }, 0);
        function spin() {
          ticks++;
          if (stopped)
            resolve(ticks);
          else
            Promise.resolve().then(spin);
        }
        spin();
      }, 0);
    });
    T.ok(promiseTicks >= 10000);
  });

  T.test('Crypto CSPRNG: randomBytes & getRandomValues validation', () => {
    T.eq(Crypto.randomBytes(0).byteLength, 0);

    const b1 = Crypto.randomBytes(32);
    const b2 = Crypto.randomBytes(32);
    T.ok(b1 instanceof Uint8Array && b1.length === 32);
    T.ok(b1.some((v, i) => v !== b2[i]));

    /* Subarray view must not clobber surrounding bytes */
    const backing = new Uint8Array(16).fill(0xaa);
    const sub = backing.subarray(4, 12);
    const ret = Crypto.getRandomValues(sub);
    T.eq(ret, sub);
    for (let i = 0; i < 4; i++) T.eq(backing[i], 0xaa);
    for (let i = 12; i < 16; i++) T.eq(backing[i], 0xaa);

    /* Supports all integer TypedArrays */
    Crypto.getRandomValues(new Int32Array(4));
    Crypto.getRandomValues(new BigUint64Array(2));

    /* Rejects floats, DataView, ArrayBuffer & >65536 bytes */
    T.ok(T.throws(() => Crypto.getRandomValues(new Float32Array(4))) instanceof TypeError);
    T.ok(T.throws(() => Crypto.getRandomValues(new Float64Array(2))) instanceof TypeError);
    T.ok(T.throws(() => Crypto.getRandomValues(new ArrayBuffer(8))) instanceof TypeError);
    T.ok(T.throws(() => Crypto.getRandomValues(new DataView(new ArrayBuffer(8)))) instanceof TypeError);
    T.ok(T.throws(() => Crypto.getRandomValues(new Uint8Array(65537))) instanceof RangeError);
  });

  T.test('File.replaceContents & KeyFile.save AbortSignal cancellation', async () => {
    const filePath = Path.join(workDir, 'cancel_file.txt');
    const err1 = await T.rejects(() => File.replaceContents(filePath, 'never', { signal: AbortSignal.abort('stop-file') }));
    T.eq(err1, 'stop-file');
    T.eq(Fs.exists(filePath), false);

    const kf = new KeyFile();
    kf.setString('app', 'k', 'v');
    const kfPath = Path.join(workDir, 'cancel.ini');
    const err2 = await T.rejects(() => kf.save(kfPath, { signal: AbortSignal.abort('stop-ini') }));
    T.eq(err2, 'stop-ini');
    T.eq(Fs.exists(kfPath), false);
  });

  T.test('Console enhanced formatting & timer/assert/table APIs', () => {
    const cyclic = { a: 1, arr: [1, 2, new Uint8Array([3, 4])] };
    cyclic.self = cyclic;
    Object.defineProperty(cyclic, 'boom', { enumerable: true, get() { throw new Error('boom'); } });
    console.debug('obj:', cyclic, new Map([['x', 1]]), new Set([1, 2]), 42n);
    console.dir({ ok: true });
    console.table([{ k: 'a', v: 1 }, { k: 'b', v: 2 }]);
    console.time('bench');
    console.timeLog('bench', 'mid');
    console.timeEnd('bench');
    console.assert(true, 'should not log');

    /* Hostile objects / brand-spoofed prototypes / throwing Proxy traps must not throw */
    const nullProto = Object.create(null);
    nullProto.x = 1;
    const fakeDate = Object.create(Date.prototype);
    const fakeMap = Object.create(Map.prototype);
    const fakeSet = Object.create(Set.prototype);
    const fakeAb = Object.create(ArrayBuffer.prototype);
    const hostileProxy = new Proxy({}, {
      ownKeys() { throw new Error('no keys'); },
    });
    const hostileArr = [1];
    Object.defineProperty(hostileArr, 0, { get() { throw new Error('bad elem'); } });
    console.debug(nullProto, fakeDate, fakeMap, fakeSet, fakeAb, hostileProxy, hostileArr);
    console.table([nullProto, hostileProxy]);
  });

  T.test('AbortSignal.any GC retention, listener isolation & timer delay normalization', async () => {
    /* Dependent signal with active listener must survive GC until source aborts */
    const ac = new AbortController();
    let fired = null;
    {
      const anySig = AbortSignal.any([ac.signal]);
      anySig.addEventListener('abort', () => { fired = anySig.reason; });
    }
    gc();
    ac.abort('gc-survived');
    T.eq(fired, 'gc-survived');

    /* Live listener removal & throwing listener isolation */
    const ac2 = new AbortController();
    const order = [];
    const l2 = () => order.push('l2');
    ac2.signal.addEventListener('abort', () => {
      order.push('l1');
      ac2.signal.removeEventListener('abort', l2);
    });
    ac2.signal.addEventListener('abort', l2);
    ac2.signal.addEventListener('abort', () => order.push('l3'));
    ac2.abort('live');
    T.deepEq(order, ['l1', 'l3']);

    /* Timer callback validation & Node.js delay normalization (NaN / negative -> 0) */
    T.ok(T.throws(() => setTimeout('not-a-fn', 10)) instanceof TypeError);
    T.ok(T.throws(() => setInterval(123, 10)) instanceof TypeError);
    const ran = await new Promise(resolve => setTimeout(() => resolve('ok'), NaN));
    T.eq(ran, 'ok');
    const negRan = await new Promise(resolve => setTimeout(() => resolve('neg'), -50));
    T.eq(negRan, 'neg');
    let ivCount = 0;
    await new Promise(resolve => {
      const id = setInterval(() => {
        if (++ivCount >= 2) {
          clearInterval(id);
          resolve();
        }
      }, 0);
    });
    T.eq(ivCount, 2);
  });

  T.test('Direct C async API: no leaked internal wrappers, multi-GIO AbortSignal broadcast & timeout sugar cleanup', async () => {
    /* Internal bootstrap hooks and legacy _xxx wrapper methods must not exist */
    T.eq('_createCancellable' in globalThis, false);
    T.eq('_registerAbortRuntime' in globalThis, false);
    for (const [obj, banned] of [
      [File, ['_readContents', '_replaceContents', '_openRead', '_openWrite']],
      [KeyFile.prototype, ['_save']],
      [Subprocess, ['_exec']],
      [Subprocess.prototype, ['_wait']],
      [IOStream.prototype, ['_close']],
      [InputStream.prototype, ['_close', '_read', '_readAll']],
      [OutputStream.prototype, ['_close', '_write', '_writeAll']],
      [Socket, ['_listen', '_connect', '_bind', '_resolve', '_reverseResolve']],
      [SocketListener.prototype, ['_close', '_accept']],
      [SocketConnection.prototype, ['_setNoDelay']],
      [DatagramSocket.prototype, ['_close', '_send', '_receive']],
      [Os.Unix.Socket, ['_listen', '_connect', '_bind']],
      [DBus, ['_get']],
      [DBusConnection.prototype, ['_call', '_ownName']],
    ]) {
      for (const name of banned)
        T.eq(name in obj, false, `legacy wrapper ${name} should be removed`);
    }

    /* One AbortController broadcasts cancellation across multiple concurrent GIO operations */
    const ac = new AbortController();
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const dg = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const pAccept = listener.accept({ signal: ac.signal });
    const pRecv = dg.receive(64, { signal: ac.signal });
    const pSleep = sleep(5000, { signal: ac.signal });
    const pExec = Subprocess.exec(['sleep', '5'], { signal: ac.signal });
    setTimeout(() => ac.abort('broadcast-stop'), 25);

    const [e1, e2, e3, e4] = await Promise.all([
      T.rejects(() => pAccept),
      T.rejects(() => pRecv),
      T.rejects(() => pSleep),
      T.rejects(() => pExec),
    ]);
    T.eq(e1, 'broadcast-stop');
    T.eq(e2, 'broadcast-stop');
    T.eq(e3, 'broadcast-stop');
    T.eq(e4, 'broadcast-stop');
    await listener.close();
    await dg.close();

    /* Combined { signal, timeout }: whichever triggers first wins */
    const acSlow = new AbortController();
    const errTimeout = await T.rejects(() => sleep(5000, { signal: acSlow.signal, timeout: 25 }));
    T.eq(errTimeout.name, 'TimeoutError');
    T.eq(errTimeout.code, 'TIMEOUT_ERR');

    const acFast = new AbortController();
    setTimeout(() => acFast.abort('fast-abort'), 15);
    const errAbort = await T.rejects(() => sleep(5000, { signal: acFast.signal, timeout: 5000 }));
    T.eq(errAbort, 'fast-abort');

    /* Fast completion with long { timeout: 60000 } disposes internal timer so VM exits immediately */
    await sleep(5, { timeout: 60000 });
    const tmpFile = Path.join(workDir, 'timeout_dispose.txt');
    await File.replaceContents(tmpFile, 'ok', { timeout: 60000 });
    T.eq(await File.readContents(tmpFile, { encoding: 'utf8', timeout: 60000 }), 'ok');

    /* 2-phase AbortSignal.any: dependent is already marked aborted inside parent's abort listener */
    const pAc = new AbortController();
    const depSig = AbortSignal.any([pAc.signal]);
    let seenDepAborted = false;
    let seenDepReason = null;
    pAc.signal.addEventListener('abort', () => {
      seenDepAborted = depSig.aborted;
      seenDepReason = depSig.reason;
    });
    pAc.abort('two-phase');
    T.eq(seenDepAborted, true);
    T.eq(seenDepReason, 'two-phase');

    /* Same-iteration sleep(0) vs immediate AbortController.abort() must reject, never resolve */
    const raceAc = new AbortController();
    const raceP = sleep(0, raceAc.signal);
    raceAc.abort('race-cancel');
    T.eq(await T.rejects(() => raceP), 'race-cancel');

    /* null options accepted & function options rejected with TypeError across async APIs */
    await sleep(0, null);
    await File.replaceContents(tmpFile, 'null-opt', null);
    T.eq(new TextDecoder().decode(await File.readContents(tmpFile, null)), 'null-opt');
    const kf = new KeyFile();
    kf.setString('g', 'k', 'v');
    const kfPath = Path.join(workDir, 'null_opt.ini');
    await kf.save(kfPath, null);
    const execNull = await Subprocess.exec(['true'], null);
    T.eq(execNull.status, 0);
    const spawned = Subprocess.spawn(['true']);
    T.eq(await spawned.wait(null), 0);

    const fn = () => {};
    for (const run of [
      () => sleep(10, fn),
      () => File.readContents(tmpFile, fn),
      () => File.replaceContents(tmpFile, 'x', fn),
      () => kf.save(kfPath, fn),
      () => Subprocess.exec(['true'], fn),
      () => spawned.wait(fn),
    ]) {
      const err = await T.rejects(run);
      T.ok(err instanceof TypeError, `expected TypeError, got ${err}`);
    }
  });

  try {
    await T.run('test_abort_runtime');
  } finally {
    for (const name of Fs.listDir(workDir))
      Fs.remove(Path.join(workDir, name));
    Fs.rmdir(workDir);
  }
})();
