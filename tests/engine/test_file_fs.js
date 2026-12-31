/* Comprehensive File, Fs, Fs.Dir, Process.chdir, and Fs.watch (GFileMonitor) test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const workDir = Fs.mkdtemp('gqjs-filefs-XXXXXX');

  T.test('File static API: readAllText/writeAllText (incl. truncation & UTF-8), readAllBytes/writeAllBytes', () => {
    const fText = Path.join(workDir, 'sample.txt');
    const fBin = Path.join(workDir, 'sample.bin');

    const sample = 'Hello 世界 🚀\nLine 2\n';
    File.writeAllText(fText, sample);
    T.eq(File.readAllText(fText), sample);

    /* Regression: overwriting longer file with shorter content must truncate cleanly (GLib 2.66 #2325) */
    File.writeAllText(fText, 'short');
    T.eq(File.readAllText(fText), 'short');

    const bytes = new Uint8Array(256);
    for (let i = 0; i < 256; i++) bytes[i] = i;
    File.writeAllBytes(fBin, bytes.buffer);
    T.bufEq(File.readAllBytes(fBin), bytes);
    File.writeAllBytes(fBin, new Uint8Array([1, 2, 3]).buffer);
    T.bufEq(File.readAllBytes(fBin), [1, 2, 3]);

    File.writeAllBytes(fBin, new Uint8Array([0xff, 0xfe, 0x80]).buffer);
    T.throws(() => File.readAllText(fBin), /decode byte/i);
    T.throws(() => File.readAllText('/nonexistent_gqjs_file_xyz'));
    T.throws(() => File.readAllBytes('/nonexistent_gqjs_file_xyz'));
    T.throws(() => File.writeAllText('/nonexistent_dir_gqjs_xyz/a', 'x'));
    T.throws(() => File.writeAllBytes('/nonexistent_dir_gqjs_xyz/a', [1]));
  });

  T.test('File.replaceContents, async File.openRead/openWrite chunked streams, and Os.Unix.mmap', async () => {
    const fAtomic = Path.join(workDir, 'atomic.dat');
    const fStreamed = Path.join(workDir, 'chunked.bin');

    T.eq('writeSysfs' in File, false, 'File.writeSysfs must not be exposed on core File');
    T.eq('mmap' in File, false, 'File.mmap must not be exposed on core File');

    await File.replaceContents(fAtomic, 'FIRST_VERSION_LONG');
    T.eq(File.readAllText(fAtomic), 'FIRST_VERSION_LONG');
    await File.replaceContents(fAtomic, 'SHORT');
    T.eq(File.readAllText(fAtomic), 'SHORT');

    const payload = new Uint8Array([0xde, 0xad, 0xbe, 0xef, 0x01, 0x02, 0x03, 0x04]);
    await File.replaceContents(fAtomic, payload.buffer);
    T.bufEq(Os.Unix.mmap(fAtomic), payload);

    /* Async chunked stream write + append + chunked read via standard InputStream/OutputStream */
    const out = await File.openWrite(fStreamed, { private: true });
    T.ok(out instanceof OutputStream);
    try {
      await out.writeAll(new Uint8Array([1, 2, 3, 4]));
      await out.writeAll(new Uint8Array([5, 6, 7, 8]));
    } finally {
      await out.close();
    }
    T.eq(Fs.stat(fStreamed).mode & 0o777, 0o600);

    const app = await File.openWrite(fStreamed, { append: true });
    try {
      await app.writeAll(new Uint8Array([9, 10]));
    } finally {
      await app.close();
    }

    const inp = await File.openRead(fStreamed);
    T.ok(inp instanceof InputStream);
    const collected = [];
    try {
      while (true) {
        const chunk = await inp.read(3);
        if (chunk.byteLength === 0)
          break;
        collected.push(...new Uint8Array(chunk));
      }
    } finally {
      await inp.close();
    }
    T.deepEq(collected, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);

    /* openRead/openWrite backup, cancellation & structured error codes */
    const bakOut = await File.openWrite(fStreamed, { makeBackup: true });
    try {
      await bakOut.writeAll(new Uint8Array([0xaa]));
    } finally {
      await bakOut.close();
    }
    T.eq(Fs.exists(fStreamed + '~'), true);
    T.bufEq(File.readAllBytes(fStreamed), [0xaa]);

    const openNoent = await T.rejects(() => File.openRead('/nonexistent_gqjs_open_xyz'));
    T.eq(openNoent.code, 'ENOENT');
    const openDir = await T.rejects(() => File.openRead(workDir));
    T.eq(openDir.code, 'EISDIR');
    const openAborted = await T.rejects(() => File.openRead(fStreamed, { signal: AbortSignal.abort('stop-open') }));
    T.eq(openAborted, 'stop-open');

    await T.rejects(() => File.replaceContents('/nonexistent_dir_gqjs_xyz/f', 'x'));
    T.throws(() => Os.Unix.mmap('/nonexistent_gqjs_mmap_xyz'));
  });

  T.test('Streaming new File(): write/flush/seek/tell, >256B readLine, readBytes/Text remainder, UTF-8 rewind, closed errors', () => {
    const fStream = Path.join(workDir, 'stream.txt');
    const longLine = 'L'.repeat(600);

    const wf = new File(fStream, 'wb');
    wf.write(`line1\n\nline2\r\n${longLine}\nlastline`);
    wf.flush();
    const expectedTotal = 6 + 1 + 7 + 601 + 8;
    T.eq(wf.tell(), expectedTotal);
    wf.close();

    T.throws(() => wf.tell(), /closed/i);
    T.throws(() => wf.seek(0), /closed/i);
    T.throws(() => wf.readBytes(1), /closed/i);
    T.throws(() => wf.readText(1), /closed/i);
    T.throws(() => wf.readLine(), /closed/i);
    T.throws(() => wf.write('x'), /closed/i);
    T.throws(() => wf.flush(), /closed/i);
    T.throws(() => wf.close(), /closed/i);

    const rf = new File(fStream, 'rb');
    T.eq(rf.readLine(), 'line1\n');
    T.eq(rf.readLine(), '\n');
    T.eq(rf.readLine(), 'line2\r\n');
    T.eq(rf.readLine(), longLine + '\n');
    T.eq(rf.readLine(), 'lastline');
    T.eq(rf.readLine(), null);

    T.eq(rf.seek(0, File.SEEK_SET), 0);
    T.eq(rf.readText(5), 'line1');
    T.eq(rf.tell(), 5);
    T.eq(rf.seek(2, File.SEEK_CUR), 7);
    T.eq(rf.tell(), 7);
    T.bufEq(rf.readBytes(5), [0x6c, 0x69, 0x6e, 0x65, 0x32]);
    T.eq(rf.seek(-8, File.SEEK_END), expectedTotal - 8);
    T.eq(rf.readText(), 'lastline');
    T.eq(rf.readBytes().byteLength, 0);
    rf.close();

    const fBad = Path.join(workDir, 'bad_utf8.bin');
    File.writeAllBytes(fBad, new Uint8Array([0xff, 0xfe, 0x0a]).buffer);
    const bf = new File(fBad, 'rb');
    T.throws(() => bf.readText(3), /decode byte/i);
    T.eq(bf.tell(), 0, 'readText UTF-8 error must rewind cursor');
    T.throws(() => bf.readLine(), /decode byte/i);
    T.eq(bf.tell(), 0, 'readLine UTF-8 error must rewind cursor');
    T.bufEq(bf.readBytes(), [0xff, 0xfe, 0x0a]);
    bf.close();

    T.throws(() => new File('/nonexistent_gqjs_stream_xyz', 'rb'));
  });

  T.test('Fs.Dir, Fs.openDir, listDir, mkdir, mkdtemp, rmdir, Process.chdir, and error paths', () => {
    const dirRoot = Fs.mkdtemp('gqjs-dir-XXXXXX');
    T.eq(Fs.exists(dirRoot), true);
    T.eq(Fs.isDir(dirRoot), true);

    const nested = Path.join(dirRoot, 'sub', 'deep');
    Fs.mkdir(nested, 0o755);
    T.eq(Fs.isDir(nested), true);

    File.writeAllText(Path.join(dirRoot, 'alpha.txt'), 'A');
    File.writeAllText(Path.join(dirRoot, 'beta.txt'), 'B');

    T.deepEq(Fs.listDir(dirRoot).sort(), ['alpha.txt', 'beta.txt', 'sub']);

    const dir = new Fs.Dir(dirRoot);
    const firstPass = [];
    for (let name = dir.readName(); name !== null; name = dir.readName())
      firstPass.push(name);
    T.deepEq(firstPass.sort(), ['alpha.txt', 'beta.txt', 'sub']);

    dir.rewind();
    T.deepEq(Array.from(dir).sort(), ['alpha.txt', 'beta.txt', 'sub']);

    dir.close();
    dir.close();
    T.throws(() => dir.readName(), /closed/);
    T.throws(() => dir.rewind(), /closed/);

    const dir2 = Fs.Dir.open(dirRoot);
    T.eq(Array.from(dir2).length, 3);
    dir2.close();

    const dir3 = Fs.openDir(dirRoot);
    T.eq(Array.from(dir3).length, 3);
    dir3.close();

    T.throws(() => new Fs.Dir('/nonexistent_gqjs_dir_xyz'));
    T.throws(() => Fs.Dir.open('/nonexistent_gqjs_dir_xyz'));
    T.throws(() => Fs.listDir('/nonexistent_gqjs_dir_xyz'));
    T.throws(() => Fs.rmdir(dirRoot));
    T.throws(() => Process.chdir('/nonexistent_gqjs_dir_xyz'));

    const origCwd = Process.getCwd();
    try {
      Process.chdir(nested);
      T.eq(Process.getCwd(), nested);
    } finally {
      Process.chdir(origCwd);
    }
    T.eq(Process.getCwd(), origCwd);

    Fs.unlink(Path.join(dirRoot, 'alpha.txt'));
    Fs.unlink(Path.join(dirRoot, 'beta.txt'));
    Fs.rmdir(nested);
    Fs.rmdir(Path.join(dirRoot, 'sub'));
    Fs.rmdir(dirRoot);
    T.eq(Fs.exists(dirRoot), false);
    T.throws(() => Fs.rmdir(dirRoot));
  });

  T.test('Fs: stat/lstat, symlink/readLink, chmod, copyFile, rename, remove & error paths', () => {
    const fsDir = Fs.mkdtemp('gqjs-fs-XXXXXX');
    const f1 = Path.join(fsDir, 'orig.txt');
    const f2 = Path.join(fsDir, 'copy.txt');
    const f3 = Path.join(fsDir, 'moved.txt');
    const link = Path.join(fsDir, 'sym.txt');

    File.writeAllText(f1, 'HELLO_GQJS');
    T.eq(Fs.exists(f1), true);
    T.eq(Fs.isFile(f1), true);
    T.eq(Fs.isDir(f1), false);
    T.eq(Fs.isSymlink(f1), false);

    Fs.chmod(f1, 0o755);
    T.eq(Fs.isExecutable(f1), true);

    const st = Fs.stat(f1);
    T.eq(st.size, 10);
    T.eq(st.isFile, true);
    T.eq(st.isDir, false);
    T.eq(st.isSymlink, false);
    T.eq(st.mode & 0o777, 0o755);
    T.ok(st.mtime > 1577836800);

    Fs.symlink(f1, link);
    T.eq(Fs.isSymlink(link), true);
    T.eq(Fs.readLink(link), f1);
    T.eq(Fs.stat(link, false).isSymlink, true);
    T.eq(Fs.stat(link, true).isFile, true);
    T.eq(Fs.stat(link, true).size, 10);

    Fs.copyFile(f1, f2, false);
    T.eq(File.readAllText(f2), 'HELLO_GQJS');
    T.throws(() => Fs.copyFile(f1, f2, false));
    File.writeAllText(f1, 'UPDATED');
    Fs.copyFile(f1, f2, true);
    T.eq(File.readAllText(f2), 'UPDATED');

    Fs.rename(f2, f3);
    T.eq(Fs.exists(f2), false);
    T.eq(File.readAllText(f3), 'UPDATED');

    T.throws(() => Fs.readLink(f1));
    T.throws(() => Fs.symlink(f1, link));
    T.throws(() => Fs.unlink('/nonexistent_gqjs_unlink_xyz'));
    T.throws(() => Fs.remove('/nonexistent_gqjs_remove_xyz'));
    T.throws(() => Fs.rename('/nonexistent_gqjs_src_xyz', f2));
    T.throws(() => Fs.chmod('/nonexistent_gqjs_chmod_xyz', 0o644));
    T.throws(() => Fs.copyFile('/nonexistent_gqjs_src_xyz', f2, true));

    Fs.remove(link);
    Fs.remove(f1);
    Fs.remove(f3);
    Fs.remove(fsDir);
    T.eq(Fs.exists(fsDir), false);
    T.throws(() => Fs.stat(f1));
  });

  T.test('Fs.watch (GFileMonitor) detects async create/change/delete and cancels cleanly', async () => {
    const wdir = Fs.mkdtemp('gqjs-watch-XXXXXX');
    const target = Path.join(wdir, 'watched.cfg');
    const events = [];

    let resolveDone;
    const seen = new Promise(resolve => { resolveDone = resolve; });

    const mon = Fs.watch(wdir, (ev, path) => {
      events.push({ ev, path });
      if (events.some(e => e.ev === 'created' || e.ev === 'changed') &&
          events.some(e => e.ev === 'deleted')) {
        resolveDone();
      }
    });
    T.eq(mon.isCancelled, false);

    setTimeout(() => {
      File.writeAllText(target, 'v1');
      setTimeout(() => Fs.unlink(target), 30);
    }, 30);

    let watchTimer;
    try {
      await Promise.race([
        seen,
        new Promise((_, rej) => {
          watchTimer = setTimeout(
            () => rej(new Error('Fs.watch timed out: ' + JSON.stringify(events))), 2000
          );
        }),
      ]);
    } finally {
      clearTimeout(watchTimer);
    }

    mon.cancel();
    mon.cancel();
    T.eq(mon.isCancelled, true);
    Fs.rmdir(wdir);
    T.ok(events.some(e => e.path === target));
  });

  T.test('File hardening regressions (NUL readLine, past-EOF readBytes, mmap.transfer, symlink writeAll, mkdtemp)', () => {
    const nulPath = Path.join(workDir, 'leading_nul.bin');
    File.writeAllBytes(nulPath, new Uint8Array([0x00, 0x41, 0x0a]).buffer);
    const nf = new File(nulPath, 'rb');
    T.eq(nf.readLine(), '\x00A\n');
    T.eq(nf.readLine(), null);
    nf.close();

    /* Opening a directory with new File() is rejected */
    T.throws(() => new File(workDir, 'rb'));

    /* Default File.writeAllText writes in-place preserving symlinks; { atomic: true } replaces atomically */
    const symTarget = Path.join(workDir, 'sym_target.txt');
    const symLink = Path.join(workDir, 'sym_link.txt');
    File.writeAllText(symTarget, 'orig');
    Fs.symlink(symTarget, symLink);
    File.writeAllText(symLink, 'updated-in-place');
    T.eq(Fs.isSymlink(symLink), true);
    T.eq(File.readAllText(symTarget), 'updated-in-place');
    File.writeAllText(symLink, 'atomic-replaced', { atomic: true });
    T.eq(Fs.isSymlink(symLink), false);
    T.eq(File.readAllText(symLink), 'atomic-replaced');

    /* Fs.mkdtemp supports path with '/' and prefix without XXXXXX */
    const subTmp = Fs.mkdtemp(Path.join(workDir, 'subtmp-'));
    T.eq(Fs.isDir(subTmp), true);
    T.ok(subTmp.startsWith(Path.join(workDir, 'subtmp-')));
    Fs.rmdir(subTmp);

    /* Fs.stat exposes millisecond timestamps */
    const stInfo = Fs.stat(symTarget);
    T.ok(typeof stInfo.mtimeMs === 'number' && stInfo.mtimeMs > 0);
    T.ok(typeof stInfo.atimeMs === 'number' && stInfo.atimeMs > 0);
    T.ok(typeof stInfo.ctimeMs === 'number' && stInfo.ctimeMs > 0);

    const sf = new File(nulPath, 'rb');
    sf.seek(1024, File.SEEK_SET);
    T.eq(sf.readBytes().byteLength, 0);
    sf.close();

    const emptyPath = Path.join(workDir, 'empty_mmap.bin');
    File.writeAllBytes(emptyPath, new ArrayBuffer(0));
    T.eq(Os.Unix.mmap(emptyPath).byteLength, 0);

    const roPath = Path.join(workDir, 'readonly_mmap.bin');
    File.writeAllText(roPath, 'ABCD');
    Fs.chmod(roPath, 0o444);
    try {
      const roBuf = Os.Unix.mmap(roPath);
      const view = new Uint8Array(roBuf);
      T.eq(view.length, 4);
      view[0] = 0x5a;
      T.eq(view[0], 0x5a);
      T.eq(File.readAllText(roPath), 'ABCD');

      /* P0-4: ArrayBuffer.prototype.transfer rejects mmap AB safely and copies g_malloc external ABs */
      if (typeof roBuf.transfer === 'function') {
        T.ok(T.throws(() => roBuf.transfer(8), /mmap|transfer/i) instanceof TypeError);
        T.ok(T.throws(() => roBuf.transferToFixedLength(2), /mmap|transfer/i) instanceof TypeError);
        T.eq(roBuf.byteLength, 4);

        const extBuf = File.readAllBytes(roPath);
        T.eq(Reflect.ownKeys(extBuf).length, 0);
        T.eq(Object.getOwnPropertySymbols(roBuf).length, 0);
        const grown = extBuf.transfer(8);
        T.eq(extBuf.byteLength, 0);
        T.eq(grown.byteLength, 8);
        T.bufEq(new Uint8Array(grown), [0x41, 0x42, 0x43, 0x44, 0, 0, 0, 0]);
        const shrunk = grown.transferToFixedLength(2);
        T.bufEq(new Uint8Array(shrunk), [0x41, 0x42]);
      }
    } finally {
      Fs.chmod(roPath, 0o644);
    }

    /* Os.Unix.mmap rejects non-regular files (/dev/null & unconnected FIFO) with EINVAL without blocking */
    T.eq(T.throws(() => Os.Unix.mmap('/dev/null')).code, 'EINVAL');
  });

  T.test('RFC 3629 UTF-8 SWAR validation: procfs NUL files, writeAllText symmetry, and invalid offsets', () => {
    /* Linux procfs NUL-delimited virtual files work directly with File.readAllText */
    if (Fs.exists('/proc/self/cmdline')) {
      const cmdline = File.readAllText('/proc/self/cmdline');
      T.ok(cmdline.includes('\0'));
      const argv = cmdline.split('\0').filter(Boolean);
      T.ok(argv.length >= 1 && argv[0].includes('gqjs'));
    }
    if (Fs.exists('/proc/self/environ')) {
      const environ = File.readAllText('/proc/self/environ');
      T.ok(environ.length > 0 && environ.includes('='));
    }

    /* writeAllText / readAllText / readText preserve embedded NUL & mixed CJK across SWAR boundaries */
    const symPath = Path.join(workDir, 'nul_roundtrip.txt');
    const payload = '0123456789abcdef\0你好🚀\0abcdefg中文尾';
    File.writeAllText(symPath, payload);
    T.eq(File.readAllText(symPath), payload);
    const rf = new File(symPath, 'rb');
    try {
      T.eq(rf.readText(), payload);
    } finally {
      rf.close();
    }
    T.throws(() => File.writeAllText(symPath, 123));
    T.throws(() => File.writeAllText(symPath, 'bad\uD800surrogate'), /invalid UTF-8/i);

    /* Invalid UTF-8 at every byte lane (0..7) and after 8-byte SWAR ASCII prefix reports exact byte/offset */
    const badPath = Path.join(workDir, 'bad_utf8_swar.bin');
    for (let lane = 0; lane < 8; lane++) {
      const buf = new Uint8Array(16).fill(0x61);
      buf[8 + lane] = 0xff;
      File.writeAllBytes(badPath, buf.buffer);
      T.throws(() => File.readAllText(badPath), new RegExp(`0xff.*position ${8 + lane}`));
    }
    const badCases = [
      { bytes: [0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0xc0, 0x80], re: /0xc0.*position 9/ },
      { bytes: [0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0xed, 0xa0, 0x80], re: /0xed.*position 8/ },
      { bytes: [0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0xf4, 0x90, 0x80, 0x80], re: /0xf4.*position 8/ },
      { bytes: [0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0xe4, 0xb8], re: /0xe4.*position 8/ },
    ];
    for (const c of badCases) {
      File.writeAllBytes(badPath, new Uint8Array(c.bytes).buffer);
      T.throws(() => File.readAllText(badPath), c.re);
    }

    /* Procfs 0-st_size file works with chunked File.readBytes / readText */
    const procFile = new File('/proc/self/cmdline', 'rb');
    try {
      const raw = procFile.readBytes();
      T.ok(raw instanceof ArrayBuffer && raw.byteLength > 0);
    } finally {
      procFile.close();
    }

    /* Os.Unix.mmap (O_RDONLY COW) keeps disk immutable and never blocks on FIFO */
    const roPath = Path.join(workDir, 'ro_mmap.bin');
    File.writeAllText(roPath, 'ABCD');
    Fs.chmod(roPath, 0o444);
    try {
      const mapped = Os.Unix.mmap(roPath);
      const u8 = new Uint8Array(mapped);
      T.eq(u8.length, 4);
      u8[0] = 0x5A; /* 'Z' in private COW mapping */
      T.eq(File.readAllText(roPath), 'ABCD');
    } finally {
      Fs.chmod(roPath, 0o644);
    }

    /* Mode bounds validation & embedded NUL rejection */
    T.throws(() => Fs.chmod(roPath, -1));
    T.throws(() => Fs.chmod(roPath, 0o10000));
    T.throws(() => Fs.chmod(roPath, NaN));
    T.throws(() => Fs.mkdir(Path.join(workDir, 'badmode'), 0o20000));
    T.throws(() => new File(roPath + '\0x', 'rb'));
  });

  T.test('File.readContents async, replaceContents options, Fs.statfs, Fs.watch options & structured err.code', async () => {
    const fAsync = Path.join(workDir, 'async_read.txt');
    const fPriv = Path.join(workDir, 'private_write.txt');
    const sample = 'Async 内容 🚀\n';

    await File.replaceContents(fAsync, 'OLD_CONTENT');
    await File.replaceContents(fAsync, sample, { makeBackup: true });
    T.eq(Fs.exists(fAsync + '~'), true, 'makeBackup should create ~ backup');
    T.eq(File.readAllText(fAsync + '~'), 'OLD_CONTENT');

    const rawBuf = await File.readContents(fAsync);
    T.ok(rawBuf instanceof ArrayBuffer);
    T.eq(new TextDecoder().decode(rawBuf), sample);
    T.eq(await File.readContents(fAsync, 'utf8'), sample);
    T.eq(await File.readContents(fAsync, { encoding: 'utf8' }), sample);
    const binBuf = await File.readContents(fAsync, { encoding: 'binary' });
    T.ok(binBuf instanceof ArrayBuffer && binBuf.byteLength === rawBuf.byteLength);

    await T.rejects(() => File.readContents(fAsync, 'latin1'));
    const noentAsync = await T.rejects(() => File.readContents(Path.join(workDir, 'missing_async.txt')));
    T.eq(noentAsync.code, 'ENOENT');
    T.eq(noentAsync.domain, 'g-io-error-quark');

    const aborted = await T.rejects(() => File.readContents(fAsync, { signal: AbortSignal.abort('stop-read') }));
    T.eq(aborted, 'stop-read');

    await File.replaceContents(fPriv, 'secret', { private: true });
    T.eq(Fs.stat(fPriv).mode & 0o777, 0o600);

    /* Fs.statfs (GIO filesystem info) */
    const sfs = Fs.statfs(workDir);
    T.ok(typeof sfs.total === 'number' && sfs.total > 0);
    T.ok(typeof sfs.free === 'number' && sfs.free >= 0);
    T.ok(typeof sfs.used === 'number' && sfs.used >= 0);
    T.ok(sfs.type === null || typeof sfs.type === 'string');
    T.eq(typeof sfs.readonly, 'boolean');
    const sfsErr = T.throws(() => Fs.statfs(Path.join(workDir, 'no_such_fs_path')));
    T.eq(sfsErr.code, 'ENOENT');

    /* Unified Node.js-style err.code across File / Fs / Process.chdir */
    T.eq(T.throws(() => Fs.stat(Path.join(workDir, 'nope'))).code, 'ENOENT');
    T.eq(T.throws(() => File.readAllText(Path.join(workDir, 'nope'))).code, 'ENOENT');
    T.eq(T.throws(() => new File(Path.join(workDir, 'nope'), 'rb')).code, 'ENOENT');
    T.eq(T.throws(() => Os.Unix.mmap(workDir)).code, 'EISDIR');
    const fifoPath = Path.join(workDir, 'test_mmap.fifo');
    const mkfifoRes = await Subprocess.exec(['mkfifo', fifoPath]);
    T.eq(mkfifoRes.status, 0);
    try {
      T.eq(T.throws(() => Os.Unix.mmap(fifoPath)).code, 'EINVAL');
    } finally {
      Fs.unlink(fifoPath);
    }
    T.eq(T.throws(() => Fs.rmdir(workDir)).code, 'ENOTEMPTY');
    T.eq(T.throws(() => Process.chdir(Path.join(workDir, 'nope'))).code, 'ENOENT');

    /* Regression: File instance write on read-only handle carries err.code === 'EBADF' */
    const roHandle = new File(fAsync, 'rb');
    try {
      const roErr = T.throws(() => roHandle.write('blocked'));
      T.eq(roErr.code, 'EBADF');
    } finally {
      roHandle.close();
    }

    /* Regression: Os.Unix.mmap ArrayBuffer blocks QuickJS transfer() UAF/leak,
     * while normal heap ArrayBuffer & 0-byte mmap transfer cleanly. */
    const mappedAb = Os.Unix.mmap(fAsync);
    T.ok(mappedAb.byteLength > 0);
    T.throws(() => mappedAb.transfer(), /cannot transfer a pinned ArrayBuffer/);
    T.throws(() => mappedAb.transfer(mappedAb.byteLength + 64), /cannot transfer a pinned ArrayBuffer/);
    T.throws(() => mappedAb.transferToFixedLength(), /cannot transfer a pinned ArrayBuffer/);
    T.throws(() => mappedAb.transferToImmutable(), /cannot transfer a pinned ArrayBuffer/);
    T.throws(() => ArrayBuffer.prototype.transfer.call(mappedAb, 64), /cannot transfer a pinned ArrayBuffer/);

    const copiedAb = File.readAllBytes(fAsync);
    const xferred = copiedAb.transfer();
    T.eq(xferred.byteLength, mappedAb.byteLength);

    /* Regression: JS_DetachArrayBuffer() invokes free_func again with ptr == NULL on GC. */
    for (let i = 0; i < 16; i++) {
      const a = File.readAllBytes(fAsync);
      T.eq(a.transfer(8).byteLength, 8);
      const b = File.readAllBytes(fAsync);
      T.eq(b.transferToFixedLength(4).byteLength, 4);
    }
    gc();

    /* Regression: File.openWrite rejects append + makeBackup and catches throwing getters */
    await T.rejects(() => File.openWrite(fAsync, { append: true, makeBackup: true }), /makeBackup/);
    const getterErr = await T.rejects(() => File.openWrite(fAsync, {
      get append() { throw new Error('getter_boom'); },
    }));
    T.match(getterErr.message, /getter_boom/);

    /* Regression: File.readContents handles empty file & rejects invalid UTF-8 cleanly */
    const fEmpty = Path.join(workDir, 'empty_async.bin');
    File.writeAllBytes(fEmpty, new ArrayBuffer(0));
    const emptyBin = await File.readContents(fEmpty);
    T.ok(emptyBin instanceof ArrayBuffer && emptyBin.byteLength === 0);
    T.eq(await File.readContents(fEmpty, 'utf8'), '');
    T.eq(Os.Unix.mmap(fEmpty).transfer(8).byteLength, 8);

    /* Os.Unix.mmap({ readonly: true }) returns PROT_READ immutable ArrayBuffer */
    const roMap = Os.Unix.mmap(fAsync, { readonly: true });
    T.eq(roMap.immutable, true);
    T.eq(new TextDecoder().decode(roMap), new TextDecoder().decode(mappedAb));
    const roView = new Uint8Array(roMap);
    const origByte0 = roView[0];
    roView[0] = origByte0 ^ 0xff;
    T.eq(roView[0], origByte0);
    (() => { 'use strict'; roView[0] = origByte0 ^ 0xff; })();
    T.eq(roView[0], origByte0);
    T.ok(T.throws(() => roView.set([0x58])) instanceof TypeError);
    T.ok(T.throws(() => new DataView(roMap).setUint8(0, 0x58)) instanceof TypeError);
    T.ok(T.throws(() => roMap.transfer()) instanceof TypeError);
    T.ok(T.throws(() => roMap.slice(0, 1)) instanceof TypeError);
    T.ok(T.throws(() => Crypto.getRandomValues(roView)) instanceof TypeError);
    T.ok(T.throws(() => new TextEncoder().encodeInto('x', roView)) instanceof TypeError);
    const roEmpty = Os.Unix.mmap(fEmpty, { readonly: true });
    T.eq(roEmpty.byteLength, 0);
    T.eq(roEmpty.immutable, true);
    T.ok(T.throws(() => roEmpty.transfer(8)) instanceof TypeError);

    const fBadUtf8 = Path.join(workDir, 'bad_utf8_async.bin');
    File.writeAllBytes(fBadUtf8, new Uint8Array([0xff, 0xfe]));
    await T.rejects(() => File.readContents(fBadUtf8, 'utf8'), /can't decode byte/);

    /* Fs.watch options & setRateLimit */
    const monOpts = Fs.watch(workDir, () => {}, {
      watchMoves: true,
      watchHardLinks: false,
      watchMounts: false,
      rateLimit: 50,
    });
    monOpts.setRateLimit(100);
    T.throws(() => monOpts.setRateLimit(-1));
    monOpts.cancel();
    T.throws(() => Fs.watch(workDir, () => {}, { rateLimit: -5 }));
  });

  try {
    await T.run('test_file_fs');
  } finally {
    for (const name of Fs.listDir(workDir))
      Fs.remove(Path.join(workDir, name));
    Fs.rmdir(workDir);
  }
})();
