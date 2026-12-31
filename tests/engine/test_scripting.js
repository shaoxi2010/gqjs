/* Comprehensive Linux scripting ergonomics & P1/P2 regression test suite */

import { Cli } from '../../js/cli.js';

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  T.test('TextEncoder & TextDecoder: ASCII, CJK, emoji, embedded NUL, lone surrogates & encodeInto', () => {
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    T.eq(enc.encoding, 'utf-8');
    T.eq(dec.encoding, 'utf-8');
    T.eq(dec.fatal, false);
    T.eq(dec.ignoreBOM, false);

    const sample = 'Hello 世界 🚀 \x00 end';
    const bytes = enc.encode(sample);
    T.ok(bytes instanceof Uint8Array);
    T.eq(dec.decode(bytes), sample);
    T.eq(dec.decode(bytes.buffer), sample);
    T.eq(dec.decode(new DataView(bytes.buffer, 0, bytes.byteLength)), sample);

    /* Subarray & DataView with non-zero byteOffset */
    const padded = new Uint8Array([0xFF, 0x61, 0x62, 0x63, 0xFF]);
    T.eq(dec.decode(padded.subarray(1, 4)), 'abc');
    T.eq(dec.decode(new DataView(padded.buffer, 1, 3)), 'abc');

    /* Lone UTF-16 surrogates become U+FFFD (EF BF BD) per WHATWG spec */
    const lone = enc.encode('A\uD800B\uDC00C');
    T.bufEq(lone, [0x41, 0xEF, 0xBF, 0xBD, 0x42, 0xEF, 0xBF, 0xBD, 0x43]);
    T.eq(dec.decode(lone), 'A\uFFFDB\uFFFDC');

    /* encodeInto respects tight destination buffer without splitting multi-byte chars */
    const dst = new Uint8Array(5);
    const r1 = enc.encodeInto('a🚀b', dst);
    T.eq(r1.read, 3);     // 'a' (1) + '🚀' (2 UTF-16 units)
    T.eq(r1.written, 5);  // 1 + 4 bytes
    T.eq(dec.decode(dst), 'a🚀');

    const dstSmall = new Uint8Array(3);
    const r2 = enc.encodeInto('a🚀b', dstSmall);
    T.eq(r2.read, 1);     // '🚀' needs 4 bytes, doesn't fit in remaining 2 bytes
    T.eq(r2.written, 1);
    T.eq(dstSmall[0], 0x61);

    /* Bulk ASCII SWAR (>64 bytes) & noncharacter U+FFFF & ES6 subclassing & new guard */
    const bigAscii = 'abcdefgh01234567'.repeat(16); // 256 bytes
    const bigDst = new Uint8Array(bigAscii.length);
    const rBig = enc.encodeInto(bigAscii, bigDst);
    T.eq(rBig.read, 256);
    T.eq(rBig.written, 256);
    T.eq(dec.decode(bigDst), bigAscii);

    /* Unicode noncharacters (U+FFFF, U+FDD0) are valid UTF-8 per WHATWG (unlike GLib) */
    const noncharBytes = new Uint8Array([0xEF, 0xBF, 0xBF, 0xEF, 0xB7, 0x90]);
    T.eq(new TextDecoder('utf-8', { fatal: true }).decode(noncharBytes), '\uFFFF\uFDD0');

    T.throws(() => TextEncoder());
    T.throws(() => TextDecoder());
    class SubEnc extends TextEncoder {}
    class SubDec extends TextDecoder {}
    T.eq(new SubDec().decode(new SubEnc().encode('sub-ok')), 'sub-ok');

    T.throws(() => enc.encodeInto('hi', new ArrayBuffer(4)));
    T.throws(() => enc.encodeInto('hi', new Uint8ClampedArray(4)));
  });

  T.test('TextDecoder: BOM, fatal mode, maximal-subpart replacement & streaming chunks', () => {
    T.throws(() => new TextDecoder('latin1'));
    T.eq(new TextDecoder(' UTF8 ').encoding, 'utf-8');
    T.eq(new TextDecoder('unicode-1-1-utf-8').encoding, 'utf-8');
    T.throws(() => new TextDecoder().decode(123));

    /* BOM stripping vs ignoreBOM */
    const withBom = new Uint8Array([0xEF, 0xBB, 0xBF, 0x68, 0x69]);
    T.eq(new TextDecoder().decode(withBom), 'hi');
    T.eq(new TextDecoder('utf-8', { ignoreBOM: true }).decode(withBom), '\uFEFFhi');

    /* Fatal vs replacement on invalid UTF-8 (overlong, surrogate, stray continuation) */
    const invalid = new Uint8Array([0x41, 0xC0, 0xAF, 0xED, 0xA0, 0x80, 0x80, 0x42]);
    const fatalDec = new TextDecoder('utf-8', { fatal: true });
    T.throws(() => fatalDec.decode(invalid));
    const loose = new TextDecoder().decode(invalid);
    T.eq(loose[0], 'A');
    T.eq(loose[loose.length - 1], 'B');
    T.ok(loose.includes('\uFFFD'));

    /* Streaming across BOM + 3-byte Chinese + 4-byte emoji boundaries */
    const sdec = new TextDecoder();
    const full = new Uint8Array([0xEF, 0xBB, 0xBF, ...new TextEncoder().encode('你好🚀ok')]);
    let assembled = '';
    for (let i = 0; i < full.length; i += 2) {
      const chunk = full.subarray(i, Math.min(i + 2, full.length));
      assembled += sdec.decode(chunk, { stream: true });
    }
    assembled += sdec.decode();
    T.eq(assembled, '你好🚀ok');

    /* Exact 3-byte streaming BOM strips only the first BOM, preserving a second one */
    const bomDec = new TextDecoder();
    T.eq(bomDec.decode(new Uint8Array([0xEF, 0xBB, 0xBF]), { stream: true }), '');
    T.eq(bomDec.decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x41])), '\uFEFFA');

    /* fatal: true error in stream mode must not leave stale pending bytes behind */
    const fatalStream = new TextDecoder('utf-8', { fatal: true });
    T.throws(() => fatalStream.decode(new Uint8Array([0xFF, 0xC3]), { stream: true }));
    T.eq(fatalStream.decode(new Uint8Array([0x41])), 'A');

    /* Embedded NUL in encoding label must throw RangeError */
    T.throws(() => new TextDecoder('utf-8\0bad'));
  });

  T.test('sleep(ms) non-blocking async Promise & argument validation', async () => {
    /* Async functions reject invalid arguments as Promises rather than sync throws */
    T.ok((await T.rejects(() => sleep(-1))) instanceof RangeError);
    T.ok((await T.rejects(() => sleep(NaN))) instanceof RangeError);
    T.ok((await T.rejects(() => sleep(Infinity))) instanceof RangeError);

    const t0 = System.getMonotonicTime();
    await Promise.all([sleep(15), sleep(15)]);
    const elapsedMs = (System.getMonotonicTime() - t0) / 1000;
    T.ok(elapsedMs >= 10, `expected >= 10ms, got ${elapsedMs}ms`);
  });

  T.test('Cli.parse (standalone js/cli.js): flags, bundling, negation, types, choices, positionals & subcommands', () => {
    T.eq('Cli' in globalThis, false);

    const spec = {
      name: 'demo',
      version: '1.2.3',
      description: 'Demo CLI tool',
      exitOnHelp: false,
      exitOnError: false,
      options: {
        verbose: { short: 'v', type: 'count', description: 'Verbosity' },
        color: { type: 'boolean', default: true },
        port: { short: 'p', type: 'integer', default: 8080 },
        rate: { type: 'number' },
        tag: { short: 't', type: 'string', multiple: true },
        mode: { type: 'string', choices: ['fast', 'safe'], default: 'fast' },
      },
      positionals: [
        { name: 'input', required: true },
        { name: 'offset', type: 'integer', default: 0 },
        { name: 'extras', multiple: true },
      ],
    };

    const r1 = Cli.parse(spec, [
      '-vvp', '9000', '--no-color', '--rate=1.5', '-t=a', '-tb',
      '--mode', 'safe', 'file.bin', '-42', '--', '--not-a-flag', '-x',
    ]);
    T.eq(r1.values.verbose, 2);
    T.eq(r1.values.port, 9000);
    T.eq(r1.values.color, false);
    T.eq(r1.values.rate, 1.5);
    T.deepEq(r1.values.tag, ['a', 'b']);
    T.eq(r1.values.mode, 'safe');
    T.eq(r1.namedPositionals.input, 'file.bin');
    T.eq(r1.namedPositionals.offset, -42);
    T.deepEq(r1.namedPositionals.extras, ['--not-a-flag', '-x']);
    T.deepEq(r1.rest, ['--not-a-flag', '-x']);

    /* Auto help & version when exitOnHelp: false */
    const rh = Cli.parse(spec, ['--help']);
    T.eq(rh.help, true);
    T.ok(rh.helpText.includes('Usage: demo'));
    T.ok(rh.helpText.includes('--port'));
    const rv = Cli.parse(spec, ['-V']);
    T.eq(rv.version, true);

    /* Single '-' is a valid positional (stdin) */
    const rDash = Cli.parse(spec, ['-']);
    T.eq(rDash.namedPositionals.input, '-');
    T.eq(rDash.namedPositionals.offset, 0);

    /* Validation errors throw CliError with exitCode 2 */
    const expectErr = (args, pat) => {
      let caught = null;
      try { Cli.parse(spec, args); } catch (e) { caught = e; }
      T.ok(caught && caught.name === 'CliError' && caught.exitCode === 2, `expected CliError for ${args}`);
      if (pat) T.ok(pat.test(caught.message), `got '${caught.message}'`);
    };
    expectErr([], /missing required argument/);
    expectErr(['--bogus', 'f'], /unknown option/);
    expectErr(['-p', 'abc', 'f'], /invalid integer/);
    expectErr(['--mode', 'turbo', 'f'], /invalid value/);
    expectErr(['--port'], /requires a value/);

    /* Subcommands + aliases + merged options */
    const subSpec = {
      name: 'ctl',
      version: '2.0.0',
      exitOnHelp: false,
      exitOnError: false,
      requireCommand: true,
      options: {
        quiet: { short: 'q', type: 'boolean' },
      },
      commands: {
        deploy: {
          aliases: ['d'],
          description: 'Deploy package',
          options: {
            env: { short: 'e', type: 'string', required: true, choices: ['dev', 'prod'] },
          },
          positionals: [{ name: 'pkg', required: true }],
        },
      },
    };

    const rs = Cli.parse(subSpec, ['-q', 'd', '-e', 'prod', 'app.tgz']);
    T.eq(rs.command, 'deploy');
    T.eq(rs.values.quiet, true);
    T.eq(rs.values.env, 'prod');
    T.eq(rs.namedPositionals.pkg, 'app.tgz');

    const rsh = Cli.parse(subSpec, ['deploy', '--help']);
    T.eq(rsh.help, true);
    T.ok(rsh.helpText.includes('Usage: ctl deploy'));
    T.ok(rsh.helpText.includes('--env'));

    T.throws(() => Cli.parse(subSpec, []));
    T.throws(() => Cli.parse(subSpec, ['unknown']));
    T.throws(() => Cli.parse(subSpec, ['deploy', 'app.tgz']));

    /* Non-strict mode preserves unknown short & long flags as positionals */
    const loose = Cli.parse({
      name: 'loose',
      strict: false,
      exitOnHelp: false,
      exitOnError: false,
      options: { verbose: { short: 'v', type: 'boolean' } },
    }, ['-v', '-x', '-vy', '--extra', 'arg']);
    T.eq(loose.values.verbose, true);
    T.deepEq(loose.positionals, ['-x', '-y', '--extra', 'arg']);
  });

  T.test('Process scripting APIs & P1/P2 regressions (args, scriptPath, exitCode, stdio, isTty, Base64 NUL, DataView, onSignal)', () => {
    T.ok(Array.isArray(Process.getArgs()));
    const sp = Process.getScriptPath();
    T.ok(typeof sp === 'string' && Path.isAbsolute(sp) && sp.endsWith('test_scripting.js'));

    /* Exit code getter/setter without exiting */
    T.eq(Process.getExitCode(), 0);
    Process.setExitCode(17);
    T.eq(Process.getExitCode(), 17);
    Process.setExitCode(0);
    T.eq(Process.getExitCode(), 0);

    /* Stdio lazy cached streams & Os.Unix.isTty */
    T.eq('UnixInputStream' in globalThis, false);
    T.eq('UnixOutputStream' in globalThis, false);
    T.eq(Os.Unix.isTty(-1), false);
    T.eq(typeof Os.Unix.isTty(0), 'boolean');
    const sIn = Process.getStdin();
    const sOut = Process.getStdout();
    const sErr = Process.getStderr();
    T.ok(sIn instanceof InputStream && sIn instanceof Os.Unix.InputStream && sIn === Process.getStdin());
    T.ok(sOut instanceof OutputStream && sOut instanceof Os.Unix.OutputStream && sOut === Process.getStdout());
    T.ok(sErr instanceof OutputStream && sErr instanceof Os.Unix.OutputStream && sErr === Process.getStderr());

    /* P1-6: Os.Unix.onSignal strict signal validation */
    T.throws(() => Os.Unix.onSignal(null, () => {}));
    T.throws(() => Os.Unix.onSignal({}, () => {}));
    T.throws(() => Os.Unix.onSignal(true, () => {}));
    T.throws(() => Os.Unix.onSignal(1.5, () => {}));
    T.throws(() => Os.Unix.onSignal(NaN, () => {}));
    T.throws(() => Os.Unix.onSignal(-1, () => {}));

    /* Embedded NUL & DataView slices with Uint8Array Base64 and Crypto.hash */
    T.eq(new TextEncoder().encode('a\0b').toBase64(), 'YQBi');
    T.bufEq(Uint8Array.fromBase64('YQBi'), [0x61, 0x00, 0x62]);
    const dvBuf = new Uint8Array([0x99, 0x61, 0x00, 0x62, 0x88]);
    const dv = new DataView(dvBuf.buffer, 1, 3);
    T.eq(new Uint8Array(dv.buffer, dv.byteOffset, dv.byteLength).toBase64(), 'YQBi');
    T.eq(Crypto.hash('sha256', dv), Crypto.hash('sha256', 'a\0b'));

    /* clearImmediate returns undefined (Node.js standard) */
    const immId = setImmediate(() => {});
    T.eq(clearImmediate(immId), undefined);
    T.eq(clearImmediate(immId), undefined);

    /* P0-2: Adversarial byteLength getter detaching buffer via transfer() must not be invoked / UAF */
    const victimAb = new ArrayBuffer(16);
    const victimTa = new Uint8Array(victimAb, 0, 0);
    let getterCalled = false;
    Object.defineProperty(victimTa, 'byteLength', {
      get() {
        getterCalled = true;
        victimAb.transfer();
        return 16;
      },
    });
    T.eq(Crypto.getRandomValues(victimTa), victimTa);
    T.eq(getterCalled, false);
    T.eq(victimAb.byteLength, 16);

    /* P0-3: TextEncoder.encodeInto on shrunk ResizableArrayBuffer must not overflow */
    if (typeof ArrayBuffer.prototype.resize === 'function') {
      const rab = new ArrayBuffer(64, { maxByteLength: 128 });
      const u8 = new Uint8Array(rab);
      rab.resize(4);
      const r = new TextEncoder().encodeInto('ABCDEFGHIJ', u8);
      T.eq(r.read, 4);
      T.eq(r.written, 4);
      T.bufEq(new Uint8Array(rab), [0x41, 0x42, 0x43, 0x44]);
    }

    /* Process.env Proxy (Node.js ergonomics backed by thread-safe per-VM env_overrides) */
    T.eq(typeof Process.env, 'object');
    T.eq(Process.env.GQJS_ENV_PROXY_TEST, undefined);
    T.eq('GQJS_ENV_PROXY_TEST' in Process.env, false);
    Process.env.GQJS_ENV_PROXY_TEST = 12345;
    T.eq(Process.env.GQJS_ENV_PROXY_TEST, '12345');
    T.eq(Process.getenv('GQJS_ENV_PROXY_TEST'), '12345');
    T.eq('GQJS_ENV_PROXY_TEST' in Process.env, true);
    T.ok(Object.keys(Process.env).includes('GQJS_ENV_PROXY_TEST'));
    T.eq(({ ...Process.env }).GQJS_ENV_PROXY_TEST, '12345');
    delete Process.env.GQJS_ENV_PROXY_TEST;
    T.eq(Process.env.GQJS_ENV_PROXY_TEST, undefined);
    T.eq('GQJS_ENV_PROXY_TEST' in Process.env, false);
    T.eq(Process.env['PATH\0ignored'], undefined);
    T.eq('PATH\0ignored' in Process.env, false);
    Object.defineProperty(Process.env, 'GQJS_ENV_DEF_TEST', {
      value: 99, writable: true, enumerable: true, configurable: true,
    });
    T.eq(Process.env.GQJS_ENV_DEF_TEST, '99');
    delete Process.env.GQJS_ENV_DEF_TEST;
    T.ok(T.throws(() => Object.defineProperty(Process.env, 'GQJS_ENV_RO', {
      value: '1', configurable: false,
    })) instanceof TypeError);
    T.ok(T.throws(() => Object.preventExtensions(Process.env)) instanceof TypeError);

    /* TextDecoder fatal+stream resets bom_seen after error */
    const decBom = new TextDecoder('utf-8', { fatal: true });
    T.throws(() => decBom.decode(new Uint8Array([0xff]), { stream: true }));
    T.eq(decBom.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x41])), 'A');
  });

  T.test('Disk relative ES Module import, extension resolution, singleton cache & import.meta', async () => {
    const tmp = Fs.mkdtemp('gqjs-esm-XXXXXX');
    const libDir = Path.join(tmp, 'lib');
    const utilDir = Path.join(libDir, 'util');
    Fs.mkdir(libDir, 0o755);
    Fs.mkdir(utilDir, 0o755);

    const counterFile = Path.join(libDir, 'counter.js');
    const utilIndex = Path.join(utilDir, 'index.mjs');
    const entryFile = Path.join(tmp, 'entry.mjs');

    try {
      File.writeAllText(counterFile,
        '#!/usr/bin/env gqjs\n' +
        'globalThis.__esmCounterEvalCount = (globalThis.__esmCounterEvalCount || 0) + 1;\n' +
        'export const meta = { url: import.meta.url, dirname: import.meta.dirname, filename: import.meta.filename };\n' +
        'export function mul(a, b) { return a * b; }\n'
      );
      File.writeAllText(utilIndex,
        'import { mul } from "../counter";\n' +
        'export const square = x => mul(x, x);\n'
      );
      File.writeAllText(entryFile,
        'import { mul, meta as counterMeta } from "./lib/counter.js";\n' +
        'import { square } from "./lib/util";\n' +
        'export const entryMeta = { url: import.meta.url, dirname: import.meta.dirname };\n' +
        'export const counterInfo = counterMeta;\n' +
        'export const answer = mul(2, 3) + square(6);\n'
      );

      globalThis.__esmCounterEvalCount = 0;
      const mod = await import(entryFile);
      T.eq(mod.answer, 42);
      T.eq(mod.counterInfo.filename, counterFile);
      const viaFileUrl = await import('file://' + counterFile);
      T.eq(viaFileUrl.mul(3, 4), 12);
      T.eq(globalThis.__esmCounterEvalCount, 1, 'ESM module must evaluate only once across ./counter and ./counter.js');
      T.eq(mod.entryMeta.dirname, tmp);
      T.eq(mod.entryMeta.url, 'file://' + entryFile);
      T.eq(mod.counterInfo.dirname, libDir);
      T.eq(mod.counterInfo.url, 'file://' + counterFile);
    } finally {
      delete globalThis.__esmCounterEvalCount;
      for (const p of [entryFile, utilIndex, counterFile]) {
        if (Fs.exists(p)) Fs.unlink(p);
      }
      if (Fs.exists(utilDir)) Fs.rmdir(utilDir);
      if (Fs.exists(libDir)) Fs.rmdir(libDir);
      if (Fs.exists(tmp)) Fs.rmdir(tmp);
    }
  });

  T.test('Cli.parse hardening & bare gumqjs/cli.js specifier', async () => {
    const bareMod = await import('gumqjs/cli.js');
    T.eq(typeof bareMod.Cli.parse, 'function');

    /* Null spec defaults cleanly to empty spec; non-object spec throws TypeError */
    T.deepEq(Cli.parse(null, []).positionals, []);
    T.ok(T.throws(() => Cli.parse(42, [])) instanceof TypeError);

    /* Duplicate short flags rejected */
    T.throws(() => Cli.parse({
      exitOnError: false,
      options: {
        alpha: { short: 'a', type: 'boolean' },
        also: { short: 'a', type: 'boolean' },
      },
    }, []));

    /* `--` passthrough with non-variadic positionals under strict: true */
    const p1 = Cli.parse({
      exitOnError: false,
      strict: true,
      positionals: [{ name: 'target', required: true }],
    }, ['file.txt', '--', '--extra', 'arg']);
    T.eq(p1.namedPositionals.target, 'file.txt');
    T.deepEq(p1.rest, ['--extra', 'arg']);

    /* Short boolean explicit false (-v=false) */
    const p2 = Cli.parse({
      exitOnError: false,
      options: { verbose: { short: 'v', type: 'boolean', default: true } },
    }, ['-v=false']);
    T.eq(p2.values.verbose, false);

    /* Unknown option in strict: false must not block subcommand dispatch */
    const p3 = Cli.parse({
      exitOnError: false,
      strict: false,
      commands: { build: { description: 'build target' } },
    }, ['--unknown', 'build']);
    T.eq(p3.command, 'build');

    /* Variadic positional default array preserved when omitted */
    const p4 = Cli.parse({
      exitOnError: false,
      positionals: [{ name: 'files', multiple: true, default: ['a.txt', 'b.txt'] }],
    }, []);
    T.deepEq(p4.namedPositionals.files, ['a.txt', 'b.txt']);
  });

  T.test('Explicit Resource Management: using, await using, DisposableStack, SuppressedError', async () => {
    const tmpDir = Fs.mkdtemp('gqjs-using-XXXXXX');
    const tmpFile = Path.join(tmpDir, 'sample.txt');
    try {
      T.eq(typeof File.prototype[Symbol.dispose], 'function');
      T.eq(Fs.Dir.prototype[Symbol.dispose], Fs.Dir.prototype.close);
      T.eq(Subprocess.prototype[Symbol.dispose], Subprocess.prototype.close);
      T.eq(SocketListener.prototype[Symbol.asyncDispose], SocketListener.prototype.close);
      T.eq(DatagramSocket.prototype[Symbol.asyncDispose], DatagramSocket.prototype.close);
      T.eq(IOStream.prototype[Symbol.asyncDispose], IOStream.prototype.close);
      T.eq(InputStream.prototype[Symbol.asyncDispose], InputStream.prototype.close);
      T.eq(OutputStream.prototype[Symbol.asyncDispose], OutputStream.prototype.close);
      T.eq(SocketListener.prototype[Symbol.dispose], undefined);

      /* Sync using + manual close idempotency */
      let escapedFile;
      {
        using f = new File(tmpFile, 'w');
        escapedFile = f;
        f.write('hello');
        f.close();
      }
      T.throws(() => escapedFile.tell(), /closed/i);

      /* await using falls back to Symbol.dispose on sync resources */
      {
        await using f = new File(tmpFile, 'r');
        T.eq(f.readText(), 'hello');
      }

      /* Fs.Dir using + early break from for..of */
      {
        using dir = Fs.openDir(tmpDir);
        for (const entry of dir) {
          T.ok(typeof entry === 'string');
          break;
        }
      }

      /* FileMonitor & SignalWatcher cancel automatically on scope exit */
      let monRef, sigRef;
      {
        using mon = Fs.watch(tmpDir, () => {});
        using sig = Os.Unix.onSignal('SIGUSR2', () => {});
        monRef = mon;
        sigRef = sig;
        T.eq(monRef.isCancelled, false);
        T.eq(sigRef.isCancelled, false);
      }
      T.eq(monRef.isCancelled, true);
      T.eq(sigRef.isCancelled, true);

      /* Subprocess using closes cleanly */
      {
        using proc = Subprocess.spawn(['sleep', '10']);
        T.ok(proc.pid > 0);
      }

      /* Async resources work with await using and throw TypeError under sync using */
      const listener = await Socket.listen({ host: '127.0.0.1', port: 0 });
      T.ok(T.throws(() => { using _bad = listener; }) instanceof TypeError);
      await listener.close();

      {
        await using srv = await Socket.listen({ host: '127.0.0.1', port: 0 });
        await using dgram = await Socket.bind({ host: '127.0.0.1', port: 0 });
        T.ok(srv.port > 0);
        T.ok(dgram.port > 0);
        const acceptTask = srv.accept();
        await using cli = await Socket.connect({ host: '127.0.0.1', port: srv.port });
        await using peer = await acceptTask;
        T.ok(cli.fd >= 0 && peer.fd >= 0);
      }

      /* DisposableStack / AsyncDisposableStack / SuppressedError */
      const order = [];
      {
        using stack = new DisposableStack();
        stack.defer(() => order.push('first'));
        stack.use(new File(tmpFile, 'r'));
        stack.defer(() => order.push('last'));
      }
      T.deepEq(order, ['last', 'first']);

      let asyncDone = false;
      {
        await using astack = new AsyncDisposableStack();
        astack.use(await Socket.listen({ host: '127.0.0.1', port: 0 }));
        astack.defer(async () => { asyncDone = true; });
      }
      T.eq(asyncDone, true);

      let caught = null;
      try {
        using _r = { [Symbol.dispose]() { throw new Error('dispose_err'); } };
        throw new Error('body_err');
      } catch (e) {
        caught = e;
      }
      T.ok(caught instanceof SuppressedError);
      T.eq(caught.error.message, 'dispose_err');
      T.eq(caught.suppressed.message, 'body_err');
    } finally {
      try { Fs.unlink(tmpFile); } catch (_) {}
      try { Fs.rmdir(tmpDir); } catch (_) {}
    }
  });

  await T.run('test_scripting');
})();
