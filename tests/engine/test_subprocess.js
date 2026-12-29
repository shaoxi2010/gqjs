/* Comprehensive Subprocess test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  T.test('Subprocess constructor guard & invalid argv error paths', async () => {
    T.throws(() => new Subprocess());
    T.throws(() => Subprocess.spawn([]));
    T.throws(() => Subprocess.spawn(['/__gqjs_nonexistent_bin_xyz__']));
    await T.rejects(() => Subprocess.exec([]));
    await T.rejects(() => Subprocess.exec(['/__gqjs_nonexistent_bin_xyz__']));
  });

  T.test('Subprocess.exec stdout, stderr, exit codes, and UTF-8', async () => {
    const okRes = await Subprocess.exec(['sh', '-c', 'printf "OUT_DATA"; printf "ERR_DATA" >&2']);
    T.eq(okRes.status, 0);
    T.eq(okRes.stdout, 'OUT_DATA');
    T.eq(okRes.stderr, 'ERR_DATA');

    const failRes = await Subprocess.exec(['sh', '-c', 'printf "FAIL_MSG" >&2; exit 42']);
    T.eq(failRes.status, 42);
    T.eq(failRes.stdout, '');
    T.eq(failRes.stderr, 'FAIL_MSG');

    const emptyRes = await Subprocess.exec(['true']);
    T.eq(emptyRes.status, 0);
    T.eq(emptyRes.stdout, '');
    T.eq(emptyRes.stderr, '');

    const u8Res = await Subprocess.exec(['sh', '-c', 'printf "中文输出_✓"']);
    T.eq(u8Res.status, 0);
    T.eq(u8Res.stdout, '中文输出_✓');

    /* Binary encoding mode returns raw ArrayBuffer preserving NUL and non-UTF-8 bytes */
    const binRes = await Subprocess.exec(
      ['sh', '-c', 'printf "\\000\\377\\376\\001"; printf "\\200\\000\\002" >&2'],
      { encoding: 'binary' }
    );
    T.eq(binRes.status, 0);
    T.ok(binRes.stdout instanceof ArrayBuffer);
    T.ok(binRes.stderr instanceof ArrayBuffer);
    T.bufEq(binRes.stdout, [0x00, 0xff, 0xfe, 0x01]);
    T.bufEq(binRes.stderr, [0x80, 0x00, 0x02]);

    await T.rejects(() => Subprocess.exec(['true'], { encoding: 'ascii' }));
  });

  T.test('Subprocess.exec large output (>128KB) without pipe deadlock', async () => {
    const res = await Subprocess.exec(['sh', '-c', 'head -c 163840 /dev/zero | tr "\\0" "A"']);
    T.eq(res.status, 0);
    T.eq(res.stdout.length, 163840);
    T.eq(res.stdout[0], 'A');
    T.eq(res.stdout[163839], 'A');
  });

  T.test('Subprocess.spawn pid, wait() exit codes, and 8-way parallel fan-out', async () => {
    const p0 = Subprocess.spawn(['sh', '-c', 'exit 0']);
    const pid0 = p0.pid;
    T.eq(typeof pid0, 'number');
    T.ok(pid0 > 0);
    T.eq(await p0.wait(), 0);
    T.eq(p0.pid, pid0);

    const p7 = Subprocess.spawn(['sh', '-c', 'exit 7']);
    const pid7 = p7.pid;
    T.eq(typeof pid7, 'number');
    T.ok(pid7 > 0);
    T.eq(await p7.wait(), 7);
    T.eq(p7.pid, pid7);
    p7.close();

    const codes = await Promise.all([1, 2, 3, 4, 5, 6, 7, 8].map(n => {
      const proc = Subprocess.spawn(['sh', '-c', `exit ${n}`]);
      return proc.wait();
    }));
    T.deepEq(codes, [1, 2, 3, 4, 5, 6, 7, 8]);
  });

  T.test('Os.Unix.kill(SIGTERM) and Subprocess.forceExit(SIGKILL) return 128+sig', async () => {
    const sleeper1 = Subprocess.spawn(['sleep', '30']);
    T.eq(typeof sleeper1.pid, 'number');
    T.ok(sleeper1.pid > 0);
    T.eq(typeof sleeper1.sendSignal, 'undefined');
    const pid1 = sleeper1.pid;
    /* Signal 0 probes liveness without killing */
    Os.Unix.kill(pid1, 0);
    Os.Unix.kill(pid1, 'SIGTERM');
    T.eq(await sleeper1.wait(), 128 + 15);
    T.eq(sleeper1.pid, pid1);

    const sleeper2 = Subprocess.spawn(['sleep', '30']);
    T.eq(typeof sleeper2.pid, 'number');
    T.ok(sleeper2.pid > 0);
    const pid2 = sleeper2.pid;
    sleeper2.forceExit(); // SIGKILL
    T.eq(await sleeper2.wait(), 128 + 9);
    T.eq(sleeper2.pid, pid2);

    /* maxBuffer enforcement on Subprocess.exec (including strict maxBuffer: 0) */
    await T.rejects(() => Subprocess.exec(['sh', '-c', 'head -c 4096 /dev/zero'], {
      encoding: 'binary',
      maxBuffer: 1024,
    }), /maxBuffer/i);
    await T.rejects(() => Subprocess.exec(['sh', '-c', 'printf x'], {
      maxBuffer: 0,
    }), /maxBuffer/i);
    const zeroOk = await Subprocess.exec(['true'], { maxBuffer: 0 });
    T.eq(zeroOk.status, 0);
    T.eq(zeroOk.stdout, '');
  });

  T.test('Subprocess.exec options: cwd, env, clearEnv, and stdin (string & binary)', async () => {
    const tmp = Fs.mkdtemp('gqjs-sub-XXXXXX');
    try {
      const rCwd = await Subprocess.exec(['pwd'], { cwd: tmp });
      T.eq(rCwd.status, 0);
      T.eq(rCwd.stdout.trim(), tmp);

      Process.setenv('GQJS_SUB_DROP', 'should_unset');
      const rEnv = await Subprocess.exec(
        ['sh', '-c', 'printf "%s|%s" "${GQJS_SUB_KEEP:-}" "${GQJS_SUB_DROP:-UNSET}"'],
        { env: { GQJS_SUB_KEEP: 'ok42', GQJS_SUB_DROP: null } }
      );
      T.eq(rEnv.status, 0);
      T.eq(rEnv.stdout, 'ok42|UNSET');
      Process.unsetenv('GQJS_SUB_DROP');

      const rClean = await Subprocess.exec(
        ['/bin/sh', '-c', 'printf "%s|%s" "${ONLY_ONE:-}" "${HOME:-NOHOME}"'],
        { clearEnv: true, env: { ONLY_ONE: 'solo' } }
      );
      T.eq(rClean.status, 0);
      T.eq(rClean.stdout, 'solo|NOHOME');

      const rStdinStr = await Subprocess.exec(['tr', 'a-z', 'A-Z'], { stdin: 'hello pipe\n' });
      T.eq(rStdinStr.status, 0);
      T.eq(rStdinStr.stdout, 'HELLO PIPE\n');

      const raw = new Uint8Array([0x00, 0x61, 0x62, 0x63, 0xFF]);
      const dv = new DataView(raw.buffer, 1, 3);
      const rStdinBin = await Subprocess.exec(['cat'], { stdin: dv });
      T.eq(rStdinBin.status, 0);
      T.eq(rStdinBin.stdout, 'abc');
    } finally {
      if (Fs.exists(tmp)) Fs.rmdir(tmp);
    }
  });

  T.test('Subprocess.spawn options: cwd, env, stdio pipes, stderr merge & error paths', async () => {
    const enc = new TextEncoder();
    const dec = new TextDecoder();

    const p = Subprocess.spawn(
      ['sh', '-c', 'read line; printf "OUT:%s:%s" "$line" "$TAG"; printf "ERR:%s" "$line" >&2'],
      { env: { TAG: 'v1' }, stdin: 'pipe', stdout: 'pipe', stderr: 'pipe' }
    );
    T.ok(p.stdin instanceof OutputStream && p.stdin === p.stdin);
    T.ok(p.stdout instanceof InputStream && p.stdout === p.stdout);
    T.ok(p.stderr instanceof InputStream && p.stderr === p.stderr);

    await p.stdin.writeAll(enc.encode('ping\n'));
    await p.stdin.close();

    const readAllText = async stream => {
      let s = '';
      while (true) {
        const chunk = await stream.read(256);
        if (chunk.byteLength === 0) break;
        s += dec.decode(chunk, { stream: true });
      }
      return s + dec.decode();
    };

    const [outText, errText, status] = await Promise.all([
      readAllText(p.stdout),
      readAllText(p.stderr),
      p.wait(),
    ]);
    T.eq(status, 0);
    T.eq(outText, 'OUT:ping:v1');
    T.eq(errText, 'ERR:ping');

    /* Non-piped stdio getters return null */
    const silent = Subprocess.spawn(['true'], { stdin: 'null', stdout: 'null', stderr: 'null' });
    T.eq(silent.stdin, null);
    T.eq(silent.stdout, null);
    T.eq(silent.stderr, null);
    T.eq(await silent.wait(), 0);

    /* stderr: 'merge' merges stderr into stdout pipe */
    const merged = Subprocess.spawn(
      ['sh', '-c', 'printf "A"; printf "B" >&2'],
      { stdout: 'pipe', stderr: 'merge' }
    );
    T.eq(merged.stderr, null);
    const mergedOut = await readAllText(merged.stdout);
    T.eq(await merged.wait(), 0);
    T.ok(mergedOut.includes('A') && mergedOut.includes('B'));

    /* Invalid stdio option throws TypeError */
    T.throws(() => Subprocess.spawn(['true'], { stdout: 'invalid_mode' }));
  });

  T.test('Subprocess.exec & proc.wait AbortSignal and timeout cancellation', async () => {
    const t0 = performance.now();
    const execTimeout = await T.rejects(() => Subprocess.exec(['sleep', '10'], { timeout: 60 }));
    T.ok(execTimeout instanceof Error && execTimeout.name === 'TimeoutError');
    T.ok(performance.now() - t0 < 1000);

    const ac = new AbortController();
    setTimeout(() => ac.abort('kill-child'), 30);
    const execAbort = await T.rejects(() => Subprocess.exec(['sleep', '10'], { signal: ac.signal }));
    T.eq(execAbort, 'kill-child');

    /* proc.wait({ timeout }) rejects without hanging; process can still be killed and waited */
    const p = Subprocess.spawn(['sleep', '10']);
    const waitErr = await T.rejects(() => p.wait({ timeout: 40 }));
    T.ok(waitErr instanceof Error && waitErr.name === 'TimeoutError');
    p.forceExit();
    const code = await p.wait({ timeout: 2000 });
    T.ok(code !== 0);
  });

  T.test('Subprocess GC safety with live stdio stream & option validation', async () => {
    /* Dropping Subprocess wrapper while stdout stream is held must NOT kill the child */
    let outStream;
    {
      const child = Subprocess.spawn(['sh', '-c', 'sleep 0.05; printf "STILL_ALIVE"'], { stdout: 'pipe' });
      outStream = child.stdout;
    }
    gc();
    const dec = new TextDecoder();
    let out = '';
    while (true) {
      const chunk = await outStream.read(256);
      if (chunk.byteLength === 0) break;
      out += dec.decode(chunk, { stream: true });
    }
    out += dec.decode();
    T.eq(out, 'STILL_ALIVE');
    await outStream.close();

    /* Reject embedded NUL in cwd/env, non-plain-object env, and out-of-range signals */
    T.throws(() => Subprocess.spawn(['true'], { cwd: '/tmp\0bad' }));
    T.throws(() => Subprocess.spawn(['true'], { env: () => {} }));
    T.throws(() => Subprocess.spawn(['true'], { env: { 'BAD\0KEY': '1' } }));
    T.throws(() => Subprocess.spawn(['true'], { env: { OK_KEY: 'bad\0val' } }));

    const p2 = Subprocess.spawn(['sleep', '10']);
    try {
      T.throws(() => Os.Unix.kill(p2.pid, 999999));
      T.throws(() => Os.Unix.kill(p2.pid, -1));
      T.throws(() => Os.Unix.kill(p2.pid, 'SIGNOPE'));
    } finally {
      p2.forceExit();
      await p2.wait({ timeout: 2000 });
    }
  });

  await T.run('test_subprocess');
})();
