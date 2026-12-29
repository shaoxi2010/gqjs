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

    /* setNoDelay is sync & chainable (like setKeepAlive/setTimeout) */
    T.eq(client.setNoDelay(true), client);
    T.eq(client.setNoDelay(false), client);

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

    /* JS Array & Uint8Array payloads */
    const [mw, mr] = await Promise.all([
      server.output.writeAll([11, 22, 33, 44, 55, 66, 77, 88]),
      client.input.readAll(8),
    ]);
    T.eq(mw, 8);
    T.bufEq(mr, [11, 22, 33, 44, 55, 66, 77, 88]);

    /* Zero-length read/readAll reject RangeError (distinguished from EOF); 0-byte write is a no-op */
    T.ok((await T.rejects(() => client.input.read(0))) instanceof RangeError);
    T.ok((await T.rejects(() => client.input.readAll(0))) instanceof RangeError);
    T.eq(await client.output.write([]), 0);
    T.eq(await client.output.writeAll([]), 0);

    /* Concurrent unawaited writeAll calls serialize via per-stream FIFO queue (no G_IO_ERROR_PENDING) */
    const [cw1, cw2, cr] = await Promise.all([
      client.output.writeAll([1, 2, 3]),
      client.output.writeAll([4, 5, 6]),
      server.input.readAll(6),
    ]);
    T.eq(cw1, 3);
    T.eq(cw2, 3);
    T.bufEq(cr, [1, 2, 3, 4, 5, 6]);

    /* TCP half-close: client.output.close() sends SHUT_WR FIN while client.input stays readable */
    await client.output.close();
    T.eq((await server.input.read(16)).byteLength, 0);
    await server.output.writeAll([0xca, 0xfe]);
    T.bufEq(await client.input.readAll(2), [0xca, 0xfe]);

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

  T.test('Os.Unix.Socket: filesystem path & Linux abstract namespace + 8 concurrent clients', async () => {
    const sockPath = Path.join(workDir, 'test.sock');
    const listener = await Os.Unix.Socket.listen({ path: sockPath });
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
      const c = await Os.Unix.Socket.connect({ path: sockPath });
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
    const absListener = await Os.Unix.Socket.listen({ type: 'abstract', path: absName });
    const absAcc = absListener.accept();
    const absCli = await Os.Unix.Socket.connect({ type: 'abstract', path: absName });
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
    await T.rejects(() => Socket.listen({ family: 'unix', path: '/tmp/x' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.connect({ family: 'unix', path: '/tmp/x' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.bind({ family: 'unix', path: '/tmp/x' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.listen({ path: '/tmp/x' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.listen({ type: 'anonymous' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.connect({ type: 'abstract' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.bind({ type: 'anonymous' }), /Os\.Unix\.Socket/);
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '999.999.999.999', port: 0 }), /invalid host/i);
    await T.rejects(() => Os.Unix.Socket.listen({ type: 'bogus-unix-type', path: '/tmp/x' }), /invalid/i);
    await T.rejects(() => Os.Unix.Socket.listen({ type: 'path\0junk', path: '/tmp/x' }), /invalid/i);
    await T.rejects(() => Os.Unix.Socket.listen({ path: '/tmp/' + 'a'.repeat(120) }), /too long/i);
    await T.rejects(() => Os.Unix.Socket.listen({ type: 'anonymous', path: 'foo' }), /anonymous/i);
    await T.rejects(() => Os.Unix.Socket.connect({ type: 'anonymous' }), /anonymous/i);
    await T.rejects(() => Os.Unix.Socket.listen({ path: '' }), /non-empty path/i);
    T.throws(() => Os.Unix.onSignal('SIGTERM\0junk', () => {}), /unsupported signal/i);
    const badProtoStream = Reflect.construct(
      Os.Unix.InputStream,
      [0, { autoClose: false }],
      Object.assign(function () {}, { prototype: 42 }),
    );
    T.eq(typeof badProtoStream.read, 'function');
    await T.rejects(() => Socket.connect({ family: 'bogus-family', host: '127.0.0.1', port: 80 }), /invalid/i);
    await T.rejects(() => Os.Unix.Socket.connect({ path: Path.join(workDir, 'does_not_exist.sock') }));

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

  T.test('Os.Unix.Socket.type(), localAddress(), peerAddress() on real FDs & invalid FDs', async () => {
    for (const removed of ['type', 'localAddress', 'peerAddress'])
      T.eq(removed in Socket, false, `Socket.${removed} must live on Os.Unix.Socket`);

    /* Invalid FD returns null without throwing */
    T.eq(Os.Unix.Socket.type(-1), null);
    T.eq(Os.Unix.Socket.type(99999), null);
    T.eq(Os.Unix.Socket.localAddress(-1), null);
    T.eq(Os.Unix.Socket.peerAddress(-1), null);

    /* Create real TCP, UDP, and Unix sockets to verify fd introspection */
    const tcpListener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const accP = tcpListener.accept();
    const tcpClient = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: tcpListener.port });
    const tcpServer = await accP;
    const udpSock = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const uSockPath = `/tmp/gqjs_introspect_${Process.getPid()}.sock`;
    if (Fs.exists(uSockPath)) Fs.remove(uSockPath);
    const unixListener = await Os.Unix.Socket.listen({ path: uSockPath });
    const uAccP = unixListener.accept();
    const unixClient = await Os.Unix.Socket.connect({ path: uSockPath });
    const unixServer = await uAccP;

    try {
      T.eq(Os.Unix.Socket.type(tcpClient.fd), 'tcp');
      T.eq(Os.Unix.Socket.type(udpSock.fd), 'udp');
      T.eq(Os.Unix.Socket.type(unixServer.fd), 'unix:stream');
      const uAddr = Os.Unix.Socket.localAddress(unixServer.fd);
      T.ok(uAddr !== null && uAddr.path === uSockPath);
    } finally {
      await unixClient.close();
      await unixServer.close();
      await unixListener.close();
      if (Fs.exists(uSockPath)) Fs.remove(uSockPath);
      await udpSock.close();
      await tcpClient.close();
      await tcpServer.close();
      await tcpListener.close();
    }
  });

  T.test('Socket & Stream hardening regressions (UnixStream options, unix family, port bounds)', async () => {
    /* Os.Unix.InputStream/OutputStream over connected socket fd with autoClose:false */
    const l = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const ap = l.accept();
    const c = await Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: l.port });
    const s = await ap;
    const inp = new Os.Unix.InputStream(s.fd, { autoClose: false });
    const out = new Os.Unix.OutputStream(c.fd, { autoClose: false });
    await out.writeAll(new Uint8Array([0x2a]).buffer);
    const got = await inp.read(1);
    T.bufEq(got, [0x2a]);
    await inp.close();
    await out.close();
    await c.close();
    await s.close();
    await l.close();

    /* P1-24: Os.Unix.Socket without path must reject (never bind IPv6 ::) */
    await T.rejects(() => Os.Unix.Socket.listen({}));
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 70000 }));
    await T.rejects(() => Os.Unix.Socket.connect({}));
    await T.rejects(() => Os.Unix.Socket.bind({}));
  });

  T.test('SocketConnection metadata/options & per-operation AbortSignal/timeout isolation', async () => {
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });

    /* Cancelling one accept() via timeout must NOT poison the listener for subsequent accept() */
    const accTimeoutErr = await T.rejects(() => listener.accept({ timeout: 25 }));
    T.ok(accTimeoutErr instanceof Error && accTimeoutErr.name === 'TimeoutError');

    /* Cancelling accept() via AbortController */
    const accAc = new AbortController();
    setTimeout(() => accAc.abort('cancel-accept'), 20);
    const accAbortErr = await T.rejects(() => listener.accept({ signal: accAc.signal }));
    T.eq(accAbortErr, 'cancel-accept');

    /* Listener is still healthy and accepts the next real connection */
    const accP = listener.accept();
    const client = await Socket.connect({
      family: 'ipv4',
      host: '127.0.0.1',
      port: listener.port,
      keepAlive: true,
    });
    const server = await accP;

    T.ok(client.fd >= 0);
    T.eq(client.peerAddress.port, listener.port);
    T.eq(client.peerAddress.ip, '127.0.0.1');
    T.ok(client.localAddress.port > 0);
    client.setKeepAlive(false);
    client.setKeepAlive(true);
    client.setTimeout(500);
    client.setTimeout(0);

    /* Single read() timeout must NOT poison the InputStream for subsequent reads */
    const readTimeoutErr = await T.rejects(() => server.input.read(64, { timeout: 25 }));
    T.ok(readTimeoutErr instanceof Error && readTimeoutErr.name === 'TimeoutError');

    /* Stream still delivers data cleanly after a timed-out read */
    await client.output.writeAll([1, 2, 3, 4]);
    const got = await server.input.readAll(4, { timeout: 1000 });
    T.bufEq(got, [1, 2, 3, 4]);

    /* readAll() aborted mid-stream preserves partialData on DOMException */
    await client.output.writeAll([0xde, 0xad]);
    const partialErr = await T.rejects(() => server.input.readAll(10, { timeout: 40 }));
    T.ok(partialErr instanceof Error && partialErr.name === 'TimeoutError');
    T.bufEq(partialErr.partialData, [0xde, 0xad]);

    /* Pre-aborted connect & write reject immediately with signal.reason */
    const preErr = await T.rejects(() => Socket.connect({
      family: 'ipv4', host: '127.0.0.1', port: listener.port, signal: AbortSignal.abort('no-conn'),
    }));
    T.eq(preErr, 'no-conn');

    await client.close();
    await server.close();
    await listener.close();
  });

  T.test('UDP & Unix DatagramSocket: send/receive, options, AbortSignal/timeout & close', async () => {
    T.throws(() => new DatagramSocket(), /Socket\.bind/i);

    const a = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0, broadcast: true, multicastTtl: 2 });
    const b = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    T.ok(a.port > 0 && b.port > 0 && a.fd >= 0);
    T.eq(a.localAddress.ip, '127.0.0.1');
    T.eq(a.localAddress.port, a.port);
    T.eq(a.path, null);

    a.setBroadcast(false);
    a.setMulticastTtl(1);
    a.setMulticastLoopback(true);

    /* Object target form + Uint8Array payload */
    const rxP = b.receive(1024, { timeout: 1000 });
    const sent = await a.send(new Uint8Array([0x11, 0x22, 0x33, 0x44]), { host: '127.0.0.1', port: b.port });
    T.eq(sent, 4);
    const pkt = await rxP;
    T.bufEq(pkt.data, [0x11, 0x22, 0x33, 0x44]);
    T.eq(pkt.address.ip, '127.0.0.1');
    T.eq(pkt.address.port, a.port);

    /* Positional (data, host, port) form + string payload */
    const rxP2 = a.receive(1024, { timeout: 1000 });
    const sent2 = await b.send('hello-udp', '127.0.0.1', a.port);
    T.eq(sent2, 9);
    const pkt2 = await rxP2;
    T.eq(new TextDecoder().decode(pkt2.data), 'hello-udp');
    T.eq(pkt2.address.port, b.port);

    /* receive() timeout & AbortController cancellation do NOT poison DatagramSocket */
    const udpTimeout = await T.rejects(() => b.receive(128, { timeout: 25 }));
    T.ok(udpTimeout instanceof Error && udpTimeout.name === 'TimeoutError');

    const udpAc = new AbortController();
    setTimeout(() => udpAc.abort('stop-udp'), 20);
    const udpAborted = await T.rejects(() => b.receive(128, { signal: udpAc.signal }));
    T.eq(udpAborted, 'stop-udp');

    /* Socket still receives cleanly after cancelled receive() */
    const rxP3 = b.receive(64, { timeout: 1000 });
    await a.send('still-ok', '127.0.0.1', b.port);
    const pkt3 = await rxP3;
    T.eq(new TextDecoder().decode(pkt3.data), 'still-ok');

    /* Closing socket cancels pending receive() */
    const pendingRx = b.receive(64);
    const rxCancelled = T.rejects(() => pendingRx, /cancelled/i);
    await b.close();
    await rxCancelled;
    await a.close();

    /* Unix domain datagram socket via Os.Unix.Socket.bind */
    const uPathA = Path.join(workDir, 'dgram_a.sock');
    const uPathB = Path.join(workDir, 'dgram_b.sock');
    const ua = await Os.Unix.Socket.bind({ path: uPathA });
    const ub = await Os.Unix.Socket.bind({ path: uPathB });
    T.eq(ua.path, uPathA);
    T.eq(ua.port, null);
    const urxP = ub.receive(256, { timeout: 1000 });
    await ua.send('unix-dgram', { path: uPathB });
    const upkt = await urxP;
    T.eq(new TextDecoder().decode(upkt.data), 'unix-dgram');
    T.eq(upkt.address.path, uPathA);
    await T.rejects(() => ua.send('bad', { host: '127.0.0.1', port: 1234 }), /path/i);
    await ua.close();
    await ub.close();
  });

  T.test('Socket TLS options validation & live GIO TLS handshake (when glib-networking present)', async () => {
    T.eq(typeof Socket.tlsSupported, 'boolean');

    /* Option validation errors work regardless of glib-networking */
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0, tls: true }), /cert/i);
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0, tls: {} }), /cert/i);
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0, tls: { cert: 'a', certFile: 'b' } }), /both/i);
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0, tls: { cert: 'a', authMode: 'bogus' } }), /authMode/i);
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: 1, tls: 123 }), /boolean or object/i);
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: 1, tls: { rejectUnauthorized: 'nope' } }), /boolean/i);
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: 1, tls: { key: 'orphan-key' } }), /requires tls\.cert/i);

    if (Socket.tlsSupported) {
      const certFile = Path.join(workDir, 'srv.crt');
      const keyFile = Path.join(workDir, 'srv.key');
      const gen = await Subprocess.exec([
        'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-keyout', keyFile, '-out', certFile, '-days', '1',
        '-subj', '/CN=localhost',
      ]);
      T.eq(gen.status, 0);

      const tlsListener = await Socket.listen({
        family: 'ipv4', host: '127.0.0.1', port: 0,
        tls: { certFile, keyFile },
      });

      /* 1. Client with matching caFile succeeds */
      const acc1 = tlsListener.accept({ timeout: 5000 });
      const cli1 = await Socket.connect({
        family: 'ipv4', host: '127.0.0.1', port: tlsListener.port,
        tls: { caFile: certFile, serverName: 'localhost' },
        timeout: 5000,
      });
      const srv1 = await acc1;
      const [w1, r1] = await Promise.all([
        cli1.output.writeAll(new TextEncoder().encode('tls-ok')),
        srv1.input.readAll(6),
      ]);
      T.eq(w1, 6);
      T.eq(new TextDecoder().decode(r1), 'tls-ok');
      await cli1.close();
      await srv1.close();

      /* 2. Client with rejectUnauthorized: false succeeds */
      const acc2 = tlsListener.accept({ timeout: 5000 });
      const cli2 = await Socket.connect({
        family: 'ipv4', host: '127.0.0.1', port: tlsListener.port,
        tls: { rejectUnauthorized: false },
        timeout: 5000,
      });
      const srv2 = await acc2;
      await cli2.close();
      await srv2.close();

      /* 3. Inline tls.ca replaces OS store: matching CA succeeds, mismatched CA rejects */
      const otherCert = Path.join(workDir, 'other.crt');
      const otherKey = Path.join(workDir, 'other.key');
      const gen2 = await Subprocess.exec([
        'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-keyout', otherKey, '-out', otherCert, '-days', '1',
        '-subj', '/CN=other',
      ]);
      T.eq(gen2.status, 0);
      const certPem = File.readAllText(certFile);
      const keyPem = File.readAllText(keyFile);
      const otherCertPem = File.readAllText(otherCert);
      const otherKeyPem = File.readAllText(otherKey);

      const acc3 = tlsListener.accept({ timeout: 5000 });
      const cli3 = await Socket.connect({
        family: 'ipv4', host: '127.0.0.1', port: tlsListener.port,
        tls: { ca: certPem, serverName: 'localhost' },
        timeout: 5000,
      });
      const srv3 = await acc3;
      await cli3.close();
      await srv3.close();

      const accBad = tlsListener.accept({ timeout: 2000 }).catch(() => null);
      await T.rejects(() => Socket.connect({
        family: 'ipv4', host: '127.0.0.1', port: tlsListener.port,
        tls: { ca: otherCertPem, serverName: 'localhost' },
        timeout: 5000,
      }));
      const badSrv = await accBad;
      if (badSrv) await badSrv.close();

      await tlsListener.close();

      /* 4. Server mTLS with inline ca: accepts valid client cert, rejects wrong CA cert */
      const mtlsListener = await Socket.listen({
        family: 'ipv4', host: '127.0.0.1', port: 0,
        tls: { cert: certPem, key: keyPem, ca: certPem, authMode: 'required' },
      });
      const accOk = mtlsListener.accept({ timeout: 5000 });
      const cliOk = await Socket.connect({
        family: 'ipv4', host: '127.0.0.1', port: mtlsListener.port,
        tls: { ca: certPem, cert: certPem, key: keyPem, serverName: 'localhost' },
        timeout: 5000,
      });
      const srvOk = await accOk;
      await cliOk.close();
      await srvOk.close();

      const accRej = mtlsListener.accept({ timeout: 5000 });
      const cliRej = (async () => {
        const cli = await Socket.connect({
          family: 'ipv4', host: '127.0.0.1', port: mtlsListener.port,
          tls: { ca: certPem, cert: otherCertPem, key: otherKeyPem, serverName: 'localhost' },
          timeout: 5000,
        });
        /* In TLS 1.3 the client finishes its handshake before the server's
         * bad_certificate alert arrives; the first read surfaces rejection. */
        try {
          const buf = await cli.input.read(1, { timeout: 2000 });
          if (buf.byteLength === 0)
            throw new Error('server closed connection after client cert rejection');
        } finally {
          await cli.close().catch(() => {});
        }
      })();
      await T.rejects(() => accRej, /certificate/i);
      await T.rejects(() => cliRej);
      await mtlsListener.close();
    }
  });

  T.test('Socket & Stream hardening regressions (no $r, family/null guards, unix anonymous)', async () => {
    /* Non-object options return rejected Promise instead of throwing synchronously */
    await T.rejects(() => Socket.listen(null));
    await T.rejects(() => Socket.connect(null));
    await T.rejects(() => Socket.bind(null));

    /* host: null rejects promptly without hanging */
    await T.rejects(() => Socket.connect({ host: null, port: 12345 }));

    /* Family vs address mismatch rejected cleanly */
    await T.rejects(() => Socket.listen({ family: 'ipv4', host: '::1', port: 0 }));
    await T.rejects(() => Socket.bind({ family: 'ipv4', host: '::1', port: 0 }));

    /* Unix anonymous listener does not crash or cast to GInetSocketAddress */
    const anon = await Os.Unix.Socket.listen({ type: 'anonymous' });
    T.ok(!Object.getOwnPropertyNames(anon).includes('$r'));
    await anon.close();
    await T.rejects(() => Os.Unix.Socket.listen(null));
    await T.rejects(() => Os.Unix.Socket.connect(null));
    await T.rejects(() => Os.Unix.Socket.bind(null));

    /* Os.Unix.InputStream / OutputStream fd >= 0 guard and optional null options */
    T.throws(() => new Os.Unix.InputStream(-1));
    T.throws(() => new Os.Unix.OutputStream(-1));
    T.throws(() => new Os.Unix.InputStream(NaN));
    const stdinWrap = new Os.Unix.InputStream(0, null);
    T.ok(!Object.getOwnPropertyNames(stdinWrap).includes('$r'));

    /* IOStream caches substreams via private symbols (no $i / $o / $r string props) */
    const srv = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const [peer, cli] = await Promise.all([
      srv.accept({ timeout: 2000 }),
      Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port, timeout: 2000 }),
    ]);
    T.eq(cli.input, cli.input);
    T.eq(cli.output, cli.output);
    const props = Object.getOwnPropertyNames(cli);
    T.ok(!props.includes('$i') && !props.includes('$o') && !props.includes('$r'));
    await cli.close();
    await peer.close();
    await srv.close();
  });

  T.test('Socket.resolve and Socket.reverseResolve (async GResolver)', async () => {
    const addrsV4 = await Socket.resolve('localhost', { family: 'ipv4', timeout: 3000 });
    T.ok(Array.isArray(addrsV4) && addrsV4.includes('127.0.0.1'));

    const addrsAny = await Socket.resolve('localhost', { timeout: 3000 });
    T.ok(Array.isArray(addrsAny) && addrsAny.length >= 1);

    const host = await Socket.reverseResolve('127.0.0.1', { timeout: 3000 });
    T.ok(typeof host === 'string' && host.length > 0);

    await T.rejects(() => Socket.resolve('localhost', { family: 'bogus' }));
    await T.rejects(() => Socket.resolve(''));
    await T.rejects(() => Socket.reverseResolve('not-an-ip'));
    const aborted = await T.rejects(() => Socket.resolve('localhost', { signal: AbortSignal.abort('cancel-dns') }));
    T.eq(aborted, 'cancel-dns');
  });

  T.test('Resource drain: multi-accept + concurrent close, IOStream parent-child gate & partialData', async () => {
    /* 3 concurrent accept()s + duplicate close() + mid-closing 4th accept() rejected immediately */
    const listener = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const a1 = listener.accept();
    const a2 = listener.accept();
    const a3 = listener.accept();
    const c1 = listener.close();
    const c2 = listener.close();
    const a4 = listener.accept();

    await Promise.all([
      T.rejects(() => a4, /closed/i),
      T.rejects(() => a1, /cancelled/i),
      T.rejects(() => a2, /cancelled/i),
      T.rejects(() => a3, /cancelled/i),
    ]);
    await Promise.all([c1, c2]);
    await listener.close(); /* idempotent after CLOSED */

    /* IOStream.close() gates even never-accessed child output stream while input.read() drains */
    const srv = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const [peer, cli] = await Promise.all([
      srv.accept({ timeout: 2000 }),
      Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port, timeout: 2000 }),
    ]);

    const pendingRead = cli.input.read(64);
    const closeStreamP = cli.close();
    /* Accessing cli.output for the first time while cli is CLOSING must inherit CLOSING gate */
    const blockedWrite = cli.output.write(new Uint8Array([1, 2, 3]));
    const concurrentInClose = cli.input.close();
    await Promise.all([
      T.rejects(() => blockedWrite, /closed/i),
      T.rejects(() => pendingRead, /cancelled/i),
    ]);
    T.eq(await closeStreamP, true);
    T.eq(await concurrentInClose, true);
    T.eq(await cli.close(), true);
    await peer.close();

    /* Reverse order: input.close() in flight followed immediately by IOStream.close() */
    const [peer2, cli2] = await Promise.all([
      srv.accept({ timeout: 2000 }),
      Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port, timeout: 2000 }),
    ]);
    const r2 = cli2.input.read(32);
    const inClose2 = cli2.input.close();
    const streamClose2 = cli2.close();
    await T.rejects(() => r2, /cancelled/i);
    T.eq(await inClose2, true);
    T.eq(await streamClose2, true);
    await peer2.close();

    /* readAll() cancelled mid-read attaches partialData to AbortSignal reason */
    const [peer3, cli3] = await Promise.all([
      srv.accept({ timeout: 2000 }),
      Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port, timeout: 2000 }),
    ]);
    await peer3.output.writeAll(new Uint8Array([0xde, 0xad, 0xbe]));
    const abortErr = await T.rejects(() => cli3.input.readAll(64, { timeout: 40 }));
    T.eq(abortErr.name, 'TimeoutError');
    T.eq(abortErr.code, 'TIMEOUT_ERR');
    T.ok(abortErr.partialData instanceof ArrayBuffer);
    T.deepEq(Array.from(new Uint8Array(abortErr.partialData)), [0xde, 0xad, 0xbe]);
    await cli3.close();
    await peer3.close();
    await srv.close();

    /* DatagramSocket: multiple concurrent receive() + concurrent close() + mid-close receive() */
    const dg = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const dr1 = dg.receive(128);
    const dr2 = dg.receive(128);
    const dc1 = dg.close();
    const dc2 = dg.close();
    const dr3 = dg.receive(128);
    await Promise.all([
      T.rejects(() => dr3, /closed/i),
      T.rejects(() => dr1, /cancelled/i),
      T.rejects(() => dr2, /cancelled/i),
    ]);
    await Promise.all([dc1, dc2]);
    await dg.close();
  });

  T.test('Options validation regressions (null options, function rejection, NUL family, closed setters)', async () => {
    /* null cancel options are accepted uniformly across Socket/Stream/Datagram */
    const resolved = await Socket.resolve('localhost', null);
    T.ok(Array.isArray(resolved) && resolved.length >= 1);
    const rev = await Socket.reverseResolve('127.0.0.1', null);
    T.ok(typeof rev === 'string' && rev.length > 0);

    const srv = await Socket.listen({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const [peer, cli] = await Promise.all([
      srv.accept(null),
      Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: srv.port }),
    ]);
    T.eq(await cli.output.write(new Uint8Array([1, 2]), null), 2);
    T.bufEq(await peer.input.read(2, null), [1, 2]);
    T.eq(await cli.output.writeAll(new Uint8Array([3, 4]), null), 2);
    T.bufEq(await peer.input.readAll(2, null), [3, 4]);
    T.eq(await cli.output.writeAll(new Uint8Array(0)), 0);
    T.ok((await T.rejects(() => peer.input.readAll(0))) instanceof RangeError);

    /* Socket.connect SSRF host:port override & port 0 rejection; 'localhost' listen */
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1:22', port: srv.port }));
    await T.rejects(() => Socket.connect({ family: 'ipv4', host: '127.0.0.1', port: 0 }));
    const lhSrv = await Socket.listen({ family: 'ipv4', host: 'localhost', port: 0 });
    T.ok(lhSrv.port > 0);
    await lhSrv.close();

    const dgA = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const dgB = await Socket.bind({ family: 'ipv4', host: '127.0.0.1', port: 0 });
    const rxNullP = dgB.receive(32, null);
    await dgA.send('hi', '127.0.0.1', dgB.port);
    const rxMsg = await rxNullP;
    T.eq(new TextDecoder().decode(rxMsg.data), 'hi');
    T.eq(rxMsg.truncated, false);

    /* Datagram send(data, target) accepts receive().address directly ({ ip, port }) + MSG_TRUNC + receive(0) */
    const echoP = dgA.receive(4);
    await dgB.send('0123456789ABCDEF', rxMsg.address);
    const truncMsg = await echoP;
    T.eq(new TextDecoder().decode(truncMsg.data), '0123');
    T.eq(truncMsg.truncated, true);
    T.ok((await T.rejects(() => dgA.receive(0))) instanceof RangeError);

    /* Embedded NUL in family string is rejected */
    await T.rejects(() => Socket.listen({ family: 'ipv4\0junk', host: '127.0.0.1', port: 0 }));
    await T.rejects(() => Socket.connect({ family: 'ipv4\0junk', host: '127.0.0.1', port: srv.port }));
    await T.rejects(() => Socket.bind({ family: 'ipv4\0junk', host: '127.0.0.1', port: 0 }));
    await T.rejects(() => Socket.resolve('localhost', { family: 'ipv4\0junk' }));

    /* Functions must be rejected with TypeError when passed as options */
    const fn = () => {};
    for (const run of [
      () => Socket.listen(fn),
      () => Socket.connect(fn),
      () => Socket.bind(fn),
      () => Socket.resolve('localhost', fn),
      () => Socket.reverseResolve('127.0.0.1', fn),
      () => srv.accept(fn),
      () => peer.input.read(4, fn),
      () => cli.output.write(new Uint8Array([1]), fn),
      () => dgB.receive(16, fn),
      () => Os.Unix.Socket.listen(fn),
      () => Os.Unix.Socket.connect(fn),
      () => Os.Unix.Socket.bind(fn),
    ]) {
      const err = await T.rejects(run);
      T.ok(err instanceof TypeError, `expected TypeError, got ${err}`);
    }

    /* Closed socket setters fail cleanly instead of mutating closed GSocket */
    await cli.close();
    await peer.close();
    await srv.close();
    await dgA.close();
    await dgB.close();
    T.throws(() => cli.setKeepAlive(true), /closed/i);
    T.throws(() => cli.setTimeout(100), /closed/i);
    T.throws(() => dgA.setBroadcast(true), /closed/i);
    T.throws(() => dgA.setMulticastTtl(2), /closed/i);
    T.throws(() => dgA.setMulticastLoopback(false), /closed/i);
  });

  try {
    await T.run('test_socket_stream');
  } finally {
    for (const name of Fs.listDir(workDir))
      Fs.remove(Path.join(workDir, name));
    Fs.rmdir(workDir);
  }
})();
