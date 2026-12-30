/* Comprehensive Process, System, Path, Crypto, Subprocess shell, KeyFile, and Checksum test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const tmpBase = Path.getTmpDir();
  const tag = `${Process.getPid()}_${System.getMonotonicTime()}`;
  const iniPath = `${tmpBase}/gqjs_kf_${tag}.ini`;
  const iniAtomicPath = `${tmpBase}/gqjs_kf_atomic_${tag}.ini`;

  T.test('Legacy GLib global is removed and functional namespaces exist', () => {
    T.eq(typeof globalThis.GLib, 'undefined');
    T.eq(typeof Fs, 'object');
    T.eq(typeof Path, 'object');
    T.eq(typeof Process, 'object');
    T.eq(typeof System, 'object');
    T.eq(typeof globalThis.Base64, 'undefined');
    T.eq(typeof Crypto, 'object');
  });

  T.test('Process env: getenv, setenv (overwrite true/false), unsetenv, listenv', () => {
    const k = `GQJS_ENV_TEST_${tag}`;
    T.eq(Process.getenv(k), null);
    T.eq(Process.setenv(k, 'v1', true), true);
    T.eq(Process.getenv(k), 'v1');
    T.ok(Process.listenv().includes(k));
    T.eq(Process.setenv(k, 'v2', false), true);
    T.eq(Process.getenv(k), 'v1', 'overwrite=false must keep existing value');
    T.eq(Process.setenv(k, 'v3', true), true);
    T.eq(Process.getenv(k), 'v3');
    Process.unsetenv(k);
    T.eq(Process.getenv(k), null);
    T.eq(Process.listenv().includes(k), false);
  });

  T.test('System clocks, Process PID/TID, OS & system metadata, System.which', async () => {
    const m1 = System.getMonotonicTime();
    const r1 = System.getRealTime();
    await new Promise(r => setTimeout(r, 15));
    const m2 = System.getMonotonicTime();
    T.ok(m2 > m1, `monotonic time must advance: ${m1} -> ${m2}`);
    T.ok(r1 > 1577836800000000, 'real time must be post-2020 in microseconds');

    T.ok(Process.getPid() > 0);
    T.ok(Process.getTid() > 0);
    for (const removed of ['getUid', 'getEuid', 'getGid', 'getEgid', 'isTty', 'onSignal', 'sdNotify'])
      T.eq(removed in Process, false, `Process.${removed} must be moved out of core Process`);
    T.ok(Number.isInteger(Os.Unix.getUid()) && Os.Unix.getUid() >= 0);
    T.ok(Number.isInteger(Os.Unix.getEuid()) && Os.Unix.getEuid() >= 0);
    T.ok(Number.isInteger(Os.Unix.getGid()) && Os.Unix.getGid() >= 0);
    T.ok(Number.isInteger(Os.Unix.getEgid()) && Os.Unix.getEgid() >= 0);
    T.ok(System.getHostName().length > 0);
    T.ok(System.getUserName().length > 0);
    T.eq(typeof System.getRealName(), 'string');
    T.ok(System.getCpuCount() >= 1);

    const osId = System.getOsInfo('ID');
    T.ok(osId === null || typeof osId === 'string');
    T.eq(System.getOsInfo('__NONEXISTENT_OS_KEY__'), null);

    Process.setName('gqjs-test-prg');
    T.eq(Process.getName(), 'gqjs-test-prg');
    T.match(System.formatSize(1024 * 1024), /MB|MiB|1\.0/);

    const sh = System.which('sh');
    T.ok(typeof sh === 'string' && sh.endsWith('/sh'));
    T.eq(System.which('__gqjs_no_such_binary_xyz__'), null);
  });

  T.test('Path utilities and standard/XDG directories', () => {
    T.ok(Process.getCwd().length > 0);
    T.ok(Path.getHomeDir().length > 0);
    T.ok(Path.getTmpDir().length > 0);
    T.ok(Path.getUserConfigDir().length > 0);
    T.ok(Path.getUserDataDir().length > 0);
    T.ok(Path.getUserCacheDir().length > 0);
    T.ok(Path.getUserRuntimeDir().length > 0);
    T.ok(Array.isArray(Path.getSystemConfigDirs()) && Path.getSystemConfigDirs().length > 0);
    T.ok(Array.isArray(Path.getSystemDataDirs()) && Path.getSystemDataDirs().length > 0);

    T.eq(Path.join('/etc', 'gqjs', 'config.ini'), '/etc/gqjs/config.ini');
    T.eq(Path.join('/', 'a'), '/a');
    T.eq(Path.join('/', '/a'), '/a');
    T.eq(Path.join(), '.');
    T.eq(Path.join('/a/b', '../c'), '/a/c');
    T.eq(Path.normalize('/a//b/../c/'), '/a/c/');
    T.eq(Path.normalize('///a/b'), '/a/b');
    T.eq(Path.resolve('/a/b', '../c'), '/a/c');
    T.eq(Path.resolve('/', 'a'), '/a');
    T.eq(Path.basename('/var/log/syslog'), 'syslog');
    T.eq(Path.basename('/var/log/syslog.gz', '.gz'), 'syslog');
    T.eq(Path.basename(''), '');
    T.eq(Path.dirname('/var/log/syslog'), '/var/log');
    T.eq(Path.dirname('/a/b/'), '/a');
    T.eq(Path.dirname('//a'), '/');
    T.eq(Path.dirname('///'), '/');
    T.eq(Path.extname('archive.tar.gz'), '.gz');
    T.eq(Path.extname('.bashrc'), '');
    T.eq(Path.isAbsolute('/var/log'), true);
    T.eq(Path.isAbsolute('relative/path'), false);
    T.eq(Path.canonicalize('../b/./c', '/a/x'), '/a/b/c');
  });

  T.test('Uint8Array Base64, Crypto.randomUUID/hash, Subprocess.shellQuote/parseArgv', () => {
    const enc = new TextEncoder();
    T.eq(enc.encode('hello world').toBase64(), 'aGVsbG8gd29ybGQ=');
    const bin = new Uint8Array([0x00, 0xff, 0x10, 0xab]);
    const b64 = bin.toBase64();
    T.bufEq(Uint8Array.fromBase64(b64), bin);
    T.bufEq(Uint8Array.fromBase64(bin.toBase64({ alphabet: 'base64url' }), { alphabet: 'base64url' }), bin);

    const u1 = Crypto.randomUUID();
    const u2 = Crypto.randomUUID();
    T.match(u1, /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/);
    T.neq(u1, u2);
    T.eq(Crypto.hash('sha256', 'abc'), Checksum.compute('sha256', 'abc'));
    /* RFC 4231 / RFC 2104 HMAC test vectors (string and binary key/data) */
    T.eq(
      Crypto.hmac('sha256', 'Jefe', 'what do ya want for nothing?'),
      '5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843'
    );
    T.eq(
      Crypto.hmac('md5', new Uint8Array(16).fill(0x0b), 'Hi There'),
      '9294727a3638bb1c13f48ef8158bfc9d'
    );
    T.throws(() => Crypto.hmac('invalid-algo', 'k', 'v'));

    const quoted = Subprocess.shellQuote("hello 'world' $PATH");
    const argv = Subprocess.parseArgv(`cmd --arg=${quoted} "two words"`);
    T.deepEq(argv, ['cmd', "--arg=hello 'world' $PATH", 'two words']);
    T.throws(() => Subprocess.parseArgv('unterminated "quote'));
  });

  T.test('Os.Unix.onSignal: string/number signal, { once: true }, signal name arg, re-entrant cancel & invalid args', async () => {
    let count = 0;
    let gotSigName = null;

    let onSig;
    const sigPromise = new Promise(resolve => { onSig = resolve; });

    const watcher = Os.Unix.onSignal('SIGUSR1', sig => {
      count++;
      gotSigName = sig;
      onSig();
    }, { once: true });
    T.eq(watcher.isCancelled, false);

    await Subprocess.exec(['kill', '-USR1', String(Process.getPid())]);
    let sigTimer;
    try {
      await Promise.race([
        sigPromise,
        new Promise((_, rej) => {
          sigTimer = setTimeout(() => rej(new Error('SIGUSR1 not delivered')), 1500);
        }),
      ]);
    } finally {
      clearTimeout(sigTimer);
    }
    T.eq(count, 1);
    T.eq(gotSigName, 'SIGUSR1');
    T.eq(watcher.isCancelled, true, '{ once: true } must auto-cancel watcher');
    watcher.cancel(); // idempotent cancel

    /* Re-entrant cancel() called inside signal handler itself (numeric signal 10 = SIGUSR1);
     * returning false without { once: true } does NOT auto-cancel (Node.js convention). */
    let onReentrant;
    const reentrantP = new Promise(resolve => { onReentrant = resolve; });
    let w2 = null;
    w2 = Os.Unix.onSignal(10, sig => {
      w2.cancel();
      onReentrant({ cancelled: w2.isCancelled, sig });
      return false;
    });
    await Subprocess.exec(['kill', '-USR1', String(Process.getPid())]);
    let rTimer;
    const reRes = await Promise.race([
      reentrantP,
      new Promise((_, rej) => { rTimer = setTimeout(() => rej(new Error('reentrant SIGUSR1 timeout')), 1500); }),
    ]).finally(() => clearTimeout(rTimer));
    T.eq(reRes.cancelled, true);
    T.eq(reRes.sig, 'SIGUSR1');
    T.eq(w2.isCancelled, true);

    /* Validation errors */
    T.throws(() => Os.Unix.onSignal(0, () => false));
    T.throws(() => Os.Unix.onSignal(-1, () => false));
    T.throws(() => Os.Unix.onSignal(999, () => false));
    T.throws(() => Os.Unix.onSignal('SIGKILL', () => false));
    T.throws(() => Os.Unix.onSignal('NO_SUCH_SIG', () => false));
  });

  T.test('gumqjs/systemd.js sdNotify: false without NOTIFY_SOCKET and real Unix DGRAM round-trip', async () => {
    const { sdNotify } = await import('gumqjs/systemd.js');
    const prev = Process.getenv('NOTIFY_SOCKET');
    const tmpDir = Fs.mkdtemp('gqjs-systemd-XXXXXX');
    const sockPath = Path.join(tmpDir, 'notify.sock');
    let receiver = null;
    try {
      Process.unsetenv('NOTIFY_SOCKET');
      T.eq(await sdNotify('READY=1'), false);
      await T.rejects(() => sdNotify(123));

      receiver = await Os.Unix.Socket.bind({ path: sockPath });
      Process.setenv('NOTIFY_SOCKET', sockPath, true);
      const recvP = receiver.receive(256, { timeout: 2000 });
      T.eq(await sdNotify('READY=1\nSTATUS=ok'), true);
      const pkt = await recvP;
      T.eq(new TextDecoder().decode(pkt.data), 'READY=1\nSTATUS=ok');
    } finally {
      if (receiver !== null)
        await receiver.close();
      if (Fs.exists(sockPath))
        Fs.unlink(sockPath);
      Fs.rmdir(tmpDir);
      if (prev !== null)
        Process.setenv('NOTIFY_SOCKET', prev, true);
      else
        Process.unsetenv('NOTIFY_SOCKET');
    }
  });

  T.test('KeyFile loadFromData, all types (String/Int/Double/Bool/StringList/IntList/Comment), defaults & errors', () => {
    const kf = new KeyFile().loadFromData(
      '[audio]\n' +
      'volume=75\n' +
      'gain=1.25\n' +
      'muted=false\n' +
      'profile=hdmi\n' +
      'channels=fl;fr;lfe;\n' +
      'rates=44100;48000;96000;\n' +
      '[display]\n' +
      'brightness=100\n' +
      'offset=-12\n'
    );

    T.deepEq(kf.getGroups(), ['audio', 'display']);
    T.deepEq(kf.getKeys('audio'), ['volume', 'gain', 'muted', 'profile', 'channels', 'rates']);
    T.eq(kf.hasGroup('audio'), true);
    T.eq(kf.hasGroup('missing'), false);
    T.eq(kf.hasKey('audio', 'volume'), true);
    T.eq(kf.hasKey('audio', 'nope'), false);

    T.eq(kf.getString('audio', 'profile'), 'hdmi');
    T.eq(kf.getInteger('audio', 'volume'), 75);
    T.approx(kf.getDouble('audio', 'gain'), 1.25, 1e-9);
    T.eq(kf.getInteger('display', 'offset'), -12);
    T.eq(kf.getBoolean('audio', 'muted'), false);
    T.deepEq(kf.getStringList('audio', 'channels'), ['fl', 'fr', 'lfe']);
    T.deepEq(kf.getIntegerList('audio', 'rates'), [44100, 48000, 96000]);

    T.eq(kf.getString('audio', 'missing', 'fallback'), 'fallback');
    T.eq(kf.getInteger('missing_grp', 'k', 99), 99);
    T.approx(kf.getDouble('missing_grp', 'd', 3.5), 3.5, 1e-9);
    T.eq(kf.getBoolean('missing_grp', 'b', true), true);
    T.deepEq(kf.getStringList('missing_grp', 's', ['x']), ['x']);
    T.deepEq(kf.getIntegerList('missing_grp', 'i', [7, 8]), [7, 8]);

    T.throws(() => kf.getString('audio', 'missing'));
    T.throws(() => kf.getInteger('audio', 'missing'));
    T.throws(() => kf.getDouble('audio', 'missing'));
    T.throws(() => kf.getBoolean('audio', 'missing'));
    T.throws(() => kf.getStringList('audio', 'missing'));
    T.throws(() => kf.getIntegerList('audio', 'missing'));
    T.throws(() => kf.getKeys('missing_grp'));

    kf.setString('audio', 'profile', 'speaker');
    kf.setInteger('audio', 'volume', 42);
    kf.setDouble('audio', 'gain', -3.75);
    kf.setBoolean('audio', 'muted', true);
    kf.setStringList('audio', 'channels', ['left', 'right']);
    kf.setIntegerList('audio', 'rates', [16000, 48000]);
    kf.setComment('audio', 'volume', 'Master volume percentage');
    kf.setComment('display', null, 'Display section header');
    kf.setComment(null, null, 'Top file comment');
    T.match(kf.getComment('audio', 'volume'), /Master volume percentage/);
    T.match(kf.getComment('display', null), /Display section header/);
    T.match(kf.getComment(null, null), /Top file comment/);
    kf.setString('newgrp', 'hello', '世界');

    kf.removeKey('audio', 'muted');
    T.eq(kf.hasKey('audio', 'muted'), false);
    T.throws(() => kf.removeKey('audio', 'muted'));
    kf.removeGroup('display');
    T.eq(kf.hasGroup('display'), false);
    T.throws(() => kf.removeGroup('display'));

    const reloaded = new KeyFile().loadFromData(kf.toData());
    T.eq(reloaded.getString('audio', 'profile'), 'speaker');
    T.eq(reloaded.getInteger('audio', 'volume'), 42);
    T.approx(reloaded.getDouble('audio', 'gain'), -3.75, 1e-9);
    T.deepEq(reloaded.getStringList('audio', 'channels'), ['left', 'right']);
    T.deepEq(reloaded.getIntegerList('audio', 'rates'), [16000, 48000]);
    T.eq(reloaded.getString('newgrp', 'hello'), '世界');
    T.eq(reloaded.hasGroup('display'), false);
  });

  T.test('KeyFile saveSync, async atomic save(), and error handling', async () => {
    const kf = new KeyFile();
    kf.setString('sys', 'mode', 'hmi');
    kf.setInteger('sys', 'fps', 60);
    kf.setBoolean('sys', 'vsync', true);

    kf.saveSync(iniPath);
    const loaded1 = new KeyFile().loadFromFile(iniPath);
    T.eq(loaded1.getString('sys', 'mode'), 'hmi');
    T.eq(loaded1.getInteger('sys', 'fps'), 60);
    T.eq(loaded1.getBoolean('sys', 'vsync'), true);

    kf.setInteger('sys', 'fps', 120);
    await kf.save(iniAtomicPath);
    const loaded2 = new KeyFile().loadFromFile(iniAtomicPath);
    T.eq(loaded2.getInteger('sys', 'fps'), 120);

    T.throws(() => new KeyFile().loadFromFile('/nonexistent/gqjs/file.ini'));
    T.throws(() => new KeyFile().loadFromData('not_in_any_group=1'));
    T.throws(() => kf.saveSync('/nonexistent_dir_gqjs_xyz/out.ini'));
    await T.rejects(() => kf.save('/nonexistent_dir_gqjs_xyz/out.ini'));

    Fs.unlink(iniPath);
    Fs.unlink(iniAtomicPath);
  });

  T.test('Checksum.compute RFC vectors for md5/sha1/sha256/sha384/sha512 + errors', () => {
    T.eq(Checksum.compute('md5', 'abc'), '900150983cd24fb0d6963f7d28e17f72');
    T.eq(Checksum.compute('sha1', 'abc'), 'a9993e364706816aba3e25717850c26c9cd0d89d');
    T.eq(Checksum.compute('sha256', 'abc'),
      'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad');
    T.eq(Checksum.compute('sha384', 'abc'),
      'cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7');
    T.eq(Checksum.compute('sha512', 'abc'),
      'ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f');

    T.eq(Checksum.compute('sha256', ''),
      'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855');
    T.eq(Checksum.compute('sha256', new Uint8Array([0x61, 0x62, 0x63]).buffer),
      'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad');

    T.throws(() => Checksum.compute('invalid-algo', 'abc'));
    T.throws(() => new Checksum('invalid-algo'));
  });

  T.test('Checksum incremental update, copy, peekString/peekDigest, getString/getDigest & closed state', () => {
    const h1 = new Checksum('sha256');
    h1.update('ab');
    const h2 = h1.copy();
    h1.update('c');
    h2.update('d');

    const peek1 = h1.peekString();
    const peekDig = new Uint8Array(h1.peekDigest());
    T.eq(peek1, 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad');
    T.eq(peekDig.length, 32);
    T.eq(peekDig[0], 0xba);
    T.eq(peekDig[31], 0xad);

    T.eq(h1.getString(), peek1);
    const dig2 = new Uint8Array(h2.getDigest());
    T.eq(dig2.length, 32);

    T.throws(() => h1.update('more'));
    T.throws(() => h2.update('more'));
  });

  T.test('Path/KeyFile/Checksum hardening regressions', () => {
    T.throws(() => Path.canonicalize('foo', 'relative/base'));

    const kf = new KeyFile().loadFromData('[g]\nempty=\n');
    T.deepEq(kf.getIntegerList('g', 'empty'), []);
    T.throws(() => kf.setComment(null, 'empty', 'bad'));
    T.throws(() => kf.getComment(null, 'empty'));

    const h = new Checksum('sha256');
    T.throws(() => h.update());

    /* P0-5: Checksum closed-state guards + Crypto.timingSafeEqual + streaming Crypto.Hmac */
    const csClosed = new Checksum('sha256');
    csClosed.update('abc');
    const hex = csClosed.getString();
    T.throws(() => csClosed.getDigest(), /closed/i);
    T.throws(() => csClosed.getString(), /closed/i);
    T.throws(() => csClosed.peekString(), /closed/i);
    T.eq(hex, Crypto.hash('sha256', 'abc'));

    T.eq(Crypto.timingSafeEqual(new Uint8Array([1, 2, 3]), new Uint8Array([1, 2, 3])), true);
    T.eq(Crypto.timingSafeEqual(new Uint8Array([1, 2, 3]), new Uint8Array([1, 2, 4])), false);
    T.ok(T.throws(() => Crypto.timingSafeEqual(new Uint8Array([1, 2]), new Uint8Array([1, 2, 3]))) instanceof RangeError);

    const hm = new Crypto.Hmac('sha256', 'Jefe');
    hm.update('what do ya want ');
    hm.update('for nothing?');
    T.eq(hm.getString(), Crypto.hmac('sha256', 'Jefe', 'what do ya want for nothing?'));
    T.throws(() => hm.getDigest(), /closed/i);

    /* Uint8Array.fromBase64 supports whitespace & unpadded tails; invalid input throws SyntaxError */
    const dec = new TextDecoder();
    T.eq(dec.decode(Uint8Array.fromBase64(' YW Jj \n')), 'abc');
    T.eq(dec.decode(Uint8Array.fromBase64('YQ')), 'a');
    T.eq(dec.decode(Uint8Array.fromBase64('YWJjZA')), 'abcd');
    T.ok(T.throws(() => Uint8Array.fromBase64('!!!!')) instanceof SyntaxError);
    T.ok(T.throws(() => Uint8Array.fromBase64('a')) instanceof SyntaxError);
    T.ok(T.throws(() => Uint8Array.fromBase64('YQ=')) instanceof SyntaxError);
    T.ok(T.throws(() => Uint8Array.fromBase64('A=AA')) instanceof SyntaxError);
    T.ok(T.throws(() => Uint8Array.fromBase64('YWJj===')) instanceof SyntaxError);
    const encBuf = new Uint8Array(16);
    const encRes = new TextEncoder().encodeInto(undefined, encBuf);
    T.eq(encRes.read, 9);
    T.eq(encRes.written, 9);
    T.eq(new TextDecoder().decode(encBuf.subarray(0, 9)), 'undefined');

    /* KeyFile hardening: setComment null guard, setValue CR/LF injection, locale space, 64-bit BigInt */
    T.throws(() => kf.setComment(null, null, null));
    T.throws(() => kf.setValue('g', 'k', 'ok\n[Evil]\nx=1'));
    T.throws(() => kf.setString('g', 'title [zh]', 'bad'));
    const kfBig = new KeyFile().loadFromData('[g]\nbig=9007199254740993\n');
    T.eq(kfBig.getInteger('g', 'big'), 9007199254740993n);

    /* KeyFile invalid group/key pre-validation, INVALID_VALUE not swallowed by default, strict int32 list */
    const kf2 = new KeyFile().loadFromData('[g]\nbadint=not-a-number\n');
    T.throws(() => kf2.getInteger('g', 'badint', 42));
    T.eq(kf2.getInteger('g', 'missing', 42), 42);
    T.throws(() => kf2.setString('', 'k', 'v'));
    T.throws(() => kf2.setString('a]b', 'k', 'v'));
    T.throws(() => kf2.setString('g', '', 'v'));
    T.throws(() => kf2.setString('g', 'bad=key', 'v'));
    T.throws(() => kf2.setIntegerList('g', 'nums', [NaN]));
    T.throws(() => kf2.setIntegerList('g', 'nums', [1.5]));
    T.throws(() => kf2.setIntegerList('g', 'nums', [2147483648]));

    /* Strict Path / Process argument validation */
    T.ok(T.throws(() => Path.join(null)) instanceof TypeError);
    T.throws(() => Path.join('a\0b', 'c'));
    T.throws(() => Os.Unix.isTty(NaN));
    T.throws(() => Os.Unix.isTty(1.5));
    T.throws(() => Process.setenv('K\0', 'v'));
  });

  T.test('KeyFile full symmetry: startGroup, raw value, localeString, double/bool lists, listSeparator, save options & err.code', async () => {
    const emptyKf = new KeyFile();
    T.eq(emptyKf.getStartGroup(), null);

    const desktopIni =
      '[Desktop Entry]\n' +
      'Name=Settings\n' +
      'Name[zh_CN]=系统设置\n' +
      'Weights=1.5;2.25;-0.5;\n' +
      'Flags=true;false;true;\n' +
      'RawVal=hello\\nworld\n' +
      '[Extra]\n' +
      'csv=a,b,c\n';
    const kf = new KeyFile().loadFromData(desktopIni);
    T.eq(kf.getStartGroup(), 'Desktop Entry');
    T.eq(kf.getLocaleString('Desktop Entry', 'Name', 'zh_CN'), '系统设置');
    T.eq(kf.getLocaleString('Desktop Entry', 'Name', 'fr_FR'), 'Settings');
    T.eq(kf.getLocaleString('Desktop Entry', 'Missing', 'zh_CN', 'def'), 'def');

    kf.setLocaleString('Desktop Entry', 'Name', 'ja_JP', '設定');
    T.eq(kf.getLocaleString('Desktop Entry', 'Name', 'ja_JP'), '設定');

    T.eq(kf.getValue('Desktop Entry', 'RawVal'), 'hello\\nworld');
    kf.setValue('Desktop Entry', 'RawVal', 'a\\tb');
    T.eq(kf.getValue('Desktop Entry', 'RawVal'), 'a\\tb');

    T.deepEq(kf.getDoubleList('Desktop Entry', 'Weights'), [1.5, 2.25, -0.5]);
    T.deepEq(kf.getBooleanList('Desktop Entry', 'Flags'), [true, false, true]);
    T.deepEq(kf.getDoubleList('Desktop Entry', 'Missing', [9.5]), [9.5]);
    T.deepEq(kf.getBooleanList('Desktop Entry', 'Missing', [false]), [false]);
    kf.setDoubleList('Desktop Entry', 'Weights', [0.5, 4.25]);
    kf.setBooleanList('Desktop Entry', 'Flags', [false, true]);
    T.deepEq(kf.getDoubleList('Desktop Entry', 'Weights'), [0.5, 4.25]);
    T.deepEq(kf.getBooleanList('Desktop Entry', 'Flags'), [false, true]);

    kf.setListSeparator(',');
    T.deepEq(kf.getStringList('Extra', 'csv'), ['a', 'b', 'c']);
    T.throws(() => kf.setListSeparator(';;'));
    T.throws(() => kf.setListSeparator('\n'));
    T.throws(() => kf.setListSeparator('='));

    /* Regression: invalid locale or key with existing [locale] must throw JS error (no g_critical) */
    T.throws(() => kf.setLocaleString('Desktop Entry', 'Name', '', 'x'));
    T.throws(() => kf.setLocaleString('Desktop Entry', 'Name', 'zh]CN\nBad=1', 'x'));
    T.throws(() => kf.setLocaleString('Desktop Entry', 'Name[en]', 'zh_CN', 'x'));

    kf.setComment('Extra', 'csv', 'temp comment');
    T.match(kf.getComment('Extra', 'csv'), /temp comment/);
    kf.removeComment('Extra', 'csv');
    T.eq(kf.getComment('Extra', 'csv'), null);

    /* loadFromData options: drop comments & non-current-locale translations */
    const kept = new KeyFile().loadFromData(
      '# file note\n[Desktop Entry]\nName=App\nName[xx_YY]=LocalizedApp\n'
    );
    T.eq(kept.getLocaleString('Desktop Entry', 'Name', 'xx_YY'), 'LocalizedApp');
    const stripped = new KeyFile().loadFromData(
      '# file note\n[Desktop Entry]\nName=App\nName[xx_YY]=LocalizedApp\n',
      { keepComments: false, keepTranslations: false }
    );
    T.eq(stripped.getComment(null, null), null);
    T.eq(stripped.getLocaleString('Desktop Entry', 'Name', 'xx_YY'), 'App');

    /* Structured GKeyFileError / GFileError codes */
    T.eq(T.throws(() => kf.getString('Desktop Entry', 'NoKey')).code, 'KEY_NOT_FOUND');
    T.eq(T.throws(() => kf.getString('NoGroup', 'k')).code, 'GROUP_NOT_FOUND');
    T.eq(T.throws(() => new KeyFile().loadFromData('broken_no_group=1')).code, 'GROUP_NOT_FOUND');
    T.eq(T.throws(() => new KeyFile().loadFromData('[unclosed\n')).code, 'PARSE');
    T.eq(T.throws(() => new KeyFile().loadFromFile('/nonexistent_gqjs_kf.ini')).code, 'ENOENT');

    /* save() options: makeBackup + private */
    const kfSavePath = `${tmpBase}/gqjs_kf_opts_${tag}.ini`;
    try {
      await kf.save(kfSavePath, { private: true });
      T.eq(Fs.stat(kfSavePath).mode & 0o777, 0o600);
      await kf.save(kfSavePath, { makeBackup: true });
      T.eq(Fs.exists(kfSavePath + '~'), true);
    } finally {
      if (Fs.exists(kfSavePath)) Fs.unlink(kfSavePath);
      if (Fs.exists(kfSavePath + '~')) Fs.unlink(kfSavePath + '~');
    }
  });

  await T.run('test_glib_keyfile_checksum');
})();
