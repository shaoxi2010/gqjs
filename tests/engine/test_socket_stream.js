/* Comprehensive Socket & IOStream/InputStream/OutputStream test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const workDir = Fs.mkdtemp('gqjs-sock-XXXXXX');

  T.test('Socket & Stream non-instantiable constructor guards', () => {
    T.throws(() => new SocketListener(), /not user-instantiable/i);
    T.throws(() => new SocketConnection(), /not user-instantiable/i);
    T.throws(() => new IOStream(), /not user-instantiable/i);
    T.throws(() => new InputStream(), /not user-instantiable/i);
    T.throws(() => new OutputStream(), /not user-instantiable/i);
  });

  T.test('TCP IPv4: listen/connect/accept, stream caching, setNoDelay, read/write & readAll/writeAll (256KB)', async () => {
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0, backlog: 16 });
    T.ok(typeof listener.port === 'number' && listener.port > 0);

    const acceptP = listener.accept();
    const client = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: listener.port });
    const server = await acceptP;

    /* Stream getters cache the same wrapper object */
    T.eq(client.input, client.input);
    T.eq(client.output, client.output);
    T.eq(server.input, server.input);
    T.eq(server.output, server.output);

    T.eq(await client.setNoDelay(true), true);
    T.eq(await client.setNoDelay(false), true);

    /* Partial read() & write() (GUM_QUICK_READ_SOME / WRITE_SOME) */
    const greeting = new Uint8Array([0x48, 0x45, 0x4c, 0x4c, 0x4f]);
    const wSome = await client.output.write(greeting.buffer);
    T.ok(wSome > 0 && wSome <= greeting.length);
    const rSome = new Uint8Array(await server.input.read(64));
    T.ok(rSome.length > 0 && rSome.length <= greeting.length);
    for (let i = 0; i < rSome.length; i++)
      T.eq(rSome[i], greeting[i]);
    if (rSome.length < greeting.length) {
      const rest = new Uint8Array(await server.input.readAll(greeting.length - rSome.length));
      T.eq(rSome.length + rest.length, greeting.length);
    }

    /* Full-duplex 256KB simultaneous bidirectional transfer */
    const bigSize = 256 * 1024;
    const txA = new Uint8Array(bigSize);
    const txB = new Uint8Array(bigSize);
    for (let i = 0; i < bigSize; i++) {
      txA[i] = (i * 31 + 7) & 0xff;
      txB[i] = (i * 17 + 131) & 0xff;
    }

    const [wA, rA, wB, rB] = await Promise.all([
      client.output.writeAll(txA.buffer),
      server.input.readAll(bigSize),
      server.output.writeAll(txB.buffer),
      client.input.readAll(bigSize),
    ]);
    T.eq(wA, bigSize);
    T.eq(wB, bigSize);
    T.bufEq(rA, txA);
    T.bufEq(rB, txB);

    /* Zero-copy writeMemoryRegion + JS Array & Uint8Array payloads */
    const mem = Memory.alloc(16);
    mem.writeByteArray([11, 22, 33, 44, 55, 66, 77, 88]);
    const [mw, mr] = await Promise.all([
      server.output.writeMemoryRegion(mem, 8),
      client.input.readAll(8),
    ]);
    T.eq(mw, 8);
    T.bufEq(mr, [11, 22, 33, 44, 55, 66, 77, 88]);

    /* Zero-length read/readAll/write/writeAll edge cases (regression: must not hang or CRITICAL) */
    T.eq((await client.input.read(0)).byteLength, 0);
    T.eq((await client.input.readAll(0)).byteLength, 0);
    T.eq(await client.output.write([]), 0);
    T.eq(await client.output.writeAll([]), 0);

    await client.close();
    await server.close();
    await listener.close();
  });

  T.test('TCP IPv6 (::1) and default-options Socket.listen()', async () => {
    const defListener = await Socket.listen();
    T.ok(defListener.port > 0);
    await defListener.close();

    /* IPv6 loopback may be disabled in some minimal containers; test if bind succeeds */
    let v6 = null;
    try {
      v6 = await Socket.listen({ family: 'ipv6', host: '::1', port: 0 });
    } catch (_) {
      v6 = null;
    }
    if (v6 !== null) {
      T.ok(v6.port > 0);
      const acc = v6.accept();
      const cli = await Socket.connect({ family: 'ipv6', host: '::1', port: v6.port });
      const srv = await acc;
      const [w, r] = await Promise.all([
        cli.output.writeAll([0x06, 0x60, 0xaa, 0x55]),
        srv.input.readAll(4),
      ]);
      T.eq(w, 4);
      T.bufEq(r, [0x06, 0x60, 0xaa, 0x55]);
      await cli.close();
      await srv.close();
      await v6.close();
    }
  });

  T.test('Unix domain sockets: filesystem path & Linux abstract namespace + 8 concurrent clients', async () => {
    const sockPath = Path.join(workDir, 'test.sock');
    const listener = await Socket.listen({ family: 'unix', path: sockPath });
    T.eq(listener.path, sockPath);

    const serverTask = (async () => {
      for (let i = 0; i < 8; i++) {
        const conn = await listener.accept();
        const data = new Uint8Array(await conn.input.readAll(4));
        const reply = new Uint8Array(data.map(b => (b ^ 0x5a) & 0xff));
        await conn.output.writeAll(reply.buffer);
        await conn.close();
      }
    })();

    const results = await Promise.all([0, 1, 2, 3, 4, 5, 6, 7].map(async idx => {
      const c = await Socket.connect({ family: 'unix', path: sockPath });
      await c.output.writeAll([idx, idx + 1, idx + 2, idx + 3]);
      const got = new Uint8Array(await c.input.readAll(4));
      await c.close();
      return Array.from(got);
    }));

    await serverTask;
    await listener.close();
    for (let idx = 0; idx < 8; idx++)
      T.deepEq(results[idx], [idx ^ 0x5a, (idx + 1) ^ 0x5a, (idx + 2) ^ 0x5a, (idx + 3) ^ 0x5a]);

    /* Linux abstract UNIX socket namespace */
    const absName = `gqjs_abs_${Process.getPid()}_${System.getMonotonicTime()}`;
    const absListener = await Socket.listen({ family: 'unix', type: 'abstract', path: absName });
    const absAcc = absListener.accept();
    const absCli = await Socket.connect({ family: 'unix', type: 'abstract', path: absName });
    const absSrv = await absAcc;
    const [aw, ar] = await Promise.all([
      absCli.output.writeAll([0xca, 0xfe, 0xba, 0xbe]),
      absSrv.input.readAll(4),
    ]);
    T.eq(aw, 4);
    T.bufEq(ar, [0xca, 0xfe, 0xba, 0xbe]);
    await absCli.close();
    await absSrv.close();
    await absListener.close();
  });

  T.test('Stream EOF partialData, individual input/output close, and closed-stream rejection', async () => {
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const acc = listener.accept();
    const cli = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: listener.port });
    const srv = await acc;

    /* Partial EOF triggers rejection with error.partialData */
    await srv.output.writeAll([0xaa, 0xbb, 0xcc]);
    await srv.output.close();
    await srv.close();

    const eofErr = await T.rejects(() => cli.input.readAll(10));
    T.bufEq(eofErr.partialData, [0xaa, 0xbb, 0xcc]);

    /* Further read on clean EOF returns 0 bytes (empty ArrayBuffer) */
    const zeroBuf = await cli.input.read(16);
    T.eq(zeroBuf.byteLength, 0);

    /* Close input & output explicitly; operations after close must reject */
    T.eq(await cli.input.close(), true);
    T.eq(await cli.output.close(), true);
    await T.rejects(() => cli.input.read(8));
    await T.rejects(() => cli.output.write([1, 2, 3]));
    await cli.close();
    await listener.close();
  });

  T.test('Socket error & exception paths: bad options, refused port, closed listener accept', async () => {
    await T.rejects(() => Socket.listen({ family: 'bogus-family' }), /invalid/i);
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '999.999.999.999', port: 0 }), /invalid host/i);
    await T.rejects(() => Socket.listen({ family: 'unix', type: 'bogus-unix-type', path: '/tmp/x' }), /invalid/i);
    await T.rejects(() => Socket.connect({ family: 'bogus-family', host: '127.0.0.1', port: 80 }), /invalid/i);
    await T.rejects(() => Socket.connect({ family: 'unix', path: Path.join(workDir, 'does_not_exist.sock') }));

    /* Connect to a port we just bound and closed -> ECONNREFUSED */
    const temp = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const closedPort = temp.port;
    await temp.close();
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: closedPort }));

    /* Pending accept() cancelled when listener closes */
    const l2 = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const pendingAccept = l2.accept();
    const acceptRejected = T.rejects(() => pendingAccept, /cancelled/i);
    await l2.close();
    await acceptRejected;
  });

  T.test('Socket.type(), localAddress(), peerAddress() on real FDs & invalid FDs', () => {
    /* Invalid FD returns null without throwing */
    T.eq(Socket.type(-1), null);
    T.eq(Socket.type(99999), null);
    T.eq(Socket.localAddress(-1), null);
    T.eq(Socket.peerAddress(-1), null);

    /* Create real Unix socketpair + TCP/UDP sockets via libc to verify introspection */
    const c_socket = new NativeFunction(Module.getGlobalExportByName('socket'), 'int', ['int', 'int', 'int']);
    const c_socketpair = new NativeFunction(Module.getGlobalExportByName('socketpair'), 'int', ['int', 'int', 'int', 'pointer']);
    const c_close = new NativeFunction(Module.getGlobalExportByName('close'), 'int', ['int']);

    const AF_UNIX = 1, AF_INET = 2, SOCK_STREAM = 1, SOCK_DGRAM = 2;

    const tcpFd = c_socket(AF_INET, SOCK_STREAM, 0);
    const udpFd = c_socket(AF_INET, SOCK_DGRAM, 0);
    const sv = Memory.alloc(8);
    T.eq(c_socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    const u0 = sv.readS32();
    const u1 = sv.add(4).readS32();

    try {
      T.eq(Socket.type(tcpFd), 'tcp');
      T.eq(Socket.type(udpFd), 'udp');
      T.eq(Socket.type(u0), 'unix:stream');
      const uAddr = Socket.localAddress(u0);
      T.ok(uAddr !== null && typeof uAddr.path === 'string');
    } finally {
      c_close(tcpFd);
      c_close(udpFd);
      c_close(u0);
      c_close(u1);
    }
  });

  T.test('Socket & Stream hardening regressions (empty options, unix family, port bounds)', async () => {
    /* P1-23: UnixInputStream/UnixOutputStream accept empty options {} */
    const c_pipe = new NativeFunction(Module.getGlobalExportByName('pipe'), 'int', ['pointer']);
    const fds = Memory.alloc(8);
    T.eq(c_pipe(fds), 0);
    const inp = new UnixInputStream(fds.readS32(), {});
    const out = new UnixOutputStream(fds.add(4).readS32(), {});
    await out.writeAll(new Uint8Array([0x2a]).buffer);
    const got = await inp.read(1);
    T.bufEq(got, [0x2a]);
    await inp.close();
    await out.close();

    /* P1-24: family:'unix' without path must reject (never bind IPv6 ::) */
    await T.rejects(() => Socket.listen({ family: 'unix' }));
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 70000 }));
    await T.rejects(() => Socket.connect({ family: 'unix' }));
  });

  try {
    await T.run('test_socket_stream');
  } finally {
    for (const name of Fs.listDir(workDir))
      Fs.remove(Path.join(workDir, name));
    Fs.rmdir(workDir);
  }
})();
