/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 05: All-in-one Linux edge / system agent script (zero npm / zero native addons)
 *
 * Showcases gqjs's clean functional JS standard library working together:
 *  - System / Process / Path / Os.Unix : host info, clocks, PID, UNIX signal watcher (Os.Unix.onSignal)
 *  - KeyFile + Fs.watch      : INI config + live inotify hot-reload
 *  - File.replaceContents    : crash-safe atomic snapshot persistence
 *  - SqliteDatabase          : local persistent SQLite telemetry store & SQL aggregation
 *  - Os.Unix.Socket          : async local RPC server & client over GIO streams
 *  - Subprocess              : async command execution + shellQuote / parseArgv
 *  - Crypto / Uint8Array Base64 / Fs.Dir: UUIDv4, SHA-256 integrity hash, Base64, directory iteration
 *
 * Run:
 *   gqjs run examples/05_linux_agent.js
 */

const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder();

function withTimeout(promise, ms, label) {
  let timer = null;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => reject(new Error(`timeout waiting for ${label}`)), ms);
  });
  return Promise.race([promise, timeout]).finally(() => clearTimeout(timer));
}

async function readLine(input) {
  const dec = new TextDecoder();
  let text = '';
  while (!text.includes('\n')) {
    const chunk = await input.read(256);
    if (chunk.byteLength === 0)
      break;
    text += dec.decode(chunk, { stream: true });
  }
  return (text + dec.decode()).trim();
}

function removeTree(dirPath) {
  if (!Fs.exists(dirPath))
    return;
  const d = Fs.openDir(dirPath);
  const entries = [];
  try {
    for (const name of d)
      entries.push(name);
  } finally {
    d.close();
  }
  for (const name of entries) {
    const full = Path.join(dirPath, name);
    if (Fs.stat(full, false).isDir)
      removeTree(full);
    else
      Fs.unlink(full);
  }
  Fs.rmdir(dirPath);
}

(async () => {
  const workDir = Fs.mkdtemp('gqjs-agent-XXXXXX');
  const confDir = Path.join(workDir, 'conf.d');
  const confPath = Path.join(confDir, 'agent.ini');
  const dbPath = Path.join(workDir, 'telemetry.db');
  const sockPath = Path.join(workDir, 'agent.sock');
  const snapPath = Path.join(workDir, 'snapshot.json');

  let listener = null;
  let db = null;
  let watcher = null;
  let sigWatcher = null;

  try {
    Fs.mkdir(confDir, 0o755);

    /* 1. Initial INI config via KeyFile + live hot-reload via Fs.watch */
    const kf = new KeyFile();
    kf.setString('agent', 'id', Crypto.randomUUID());
    kf.setString('agent', 'host', System.getHostName());
    kf.setInteger('agent', 'cpus', System.getCpuCount());
    kf.setInteger('policy', 'threshold_c', 75);
    kf.setStringList('policy', 'tags', ['edge', 'linux', 'gqjs']);
    await kf.save(confPath);

    let activeThreshold = kf.getInteger('policy', 'threshold_c');
    let reloadCount = 0;
    let resolveReload, rejectReload;
    const reloaded = new Promise((resolve, reject) => {
      resolveReload = resolve;
      rejectReload = reject;
    });

    watcher = Fs.watch(confDir, (ev, path, otherPath) => {
      if ((path === confPath || otherPath === confPath) &&
          (ev === 'created' || ev === 'changed' || ev === 'changes-done-hint' ||
           ev === 'moved-in' || ev === 'renamed')) {
        try {
          const next = new KeyFile().loadFromFile(confPath);
          activeThreshold = next.getInteger('policy', 'threshold_c');
          reloadCount++;
          resolveReload(activeThreshold);
        } catch (err) {
          rejectReload(err);
        }
      }
    });

    /* Trigger an atomic config update */
    setTimeout(() => {
      kf.setInteger('policy', 'threshold_c', 65);
      kf.save(confPath).catch(rejectReload);
    }, 20);

    await withTimeout(reloaded, 3000, 'Fs.watch config reload');
    watcher.cancel();
    watcher = null;
    if (activeThreshold !== 65)
      throw new Error(`expected reloaded threshold 65, got ${activeThreshold}`);

    /* 2. Persist telemetry samples into SQLite3 (optional built-in) */
    let cpuAvg = 45.0;
    if ('SqliteDatabase' in globalThis) {
      db = SqliteDatabase.open(dbPath);
      db.exec(`
        CREATE TABLE samples (
          id INTEGER PRIMARY KEY AUTOINCREMENT,
          sensor TEXT NOT NULL,
          value REAL NOT NULL,
          ts INTEGER NOT NULL
        );
      `);
      const ins = db.prepare('INSERT INTO samples (sensor, value, ts) VALUES (?, ?, ?)');
      for (const [sensor, val] of [['cpu', 42.5], ['cpu', 47.5], ['gpu', 55.0]]) {
        ins.bindText(1, sensor);
        ins.bindFloat(2, val);
        ins.bindInteger(3, Math.floor(System.getMonotonicTime() / 1000));
        ins.step();
        ins.reset();
      }
      const agg = db.prepare('SELECT COUNT(*), AVG(value) FROM samples WHERE sensor = ?');
      agg.bindText(1, 'cpu');
      const [cpuCount, avgVal] = agg.step();
      cpuAvg = avgVal;
      if (cpuCount !== 2 || Math.abs(cpuAvg - 45.0) > 1e-9)
        throw new Error(`unexpected SQLite aggregate: count=${cpuCount}, avg=${cpuAvg}`);
    }

    /* 3. Run an external system probe via Subprocess.exec + shell helpers */
    const quoted = Subprocess.shellQuote('edge agent ok');
    const argv = Subprocess.parseArgv(`/bin/echo ${quoted}`);
    const probe = await Subprocess.exec(argv);
    if (probe.status !== 0 || probe.stdout.trim() !== 'edge agent ok')
      throw new Error(`probe failed: ${JSON.stringify(probe)}`);

    /* 4. Serve status over an async Unix-domain Socket + query it as a client */
    listener = await Os.Unix.Socket.listen({ path: sockPath });

    const serverTask = (async () => {
      const conn = await listener.accept();
      try {
        const req = await readLine(conn.input);
        const payload = JSON.stringify({
          req,
          pid: Process.getPid(),
          os: System.getOsInfo('ID') || 'linux',
          threshold: activeThreshold,
          cpuAvg,
        });
        await conn.output.writeAll(utf8Encoder.encode(payload + '\n'));
      } finally {
        await conn.close();
      }
    })();

    const cli = await Os.Unix.Socket.connect({ path: sockPath });
    let rpcReply;
    try {
      await cli.output.writeAll(utf8Encoder.encode('STATUS\n'));
      rpcReply = JSON.parse(await readLine(cli.input));
    } finally {
      await cli.close();
    }
    await serverTask;

    if (rpcReply.req !== 'STATUS' || rpcReply.threshold !== 65 || rpcReply.cpuAvg !== 45)
      throw new Error(`unexpected socket RPC reply: ${JSON.stringify(rpcReply)}`);

    /* 5. Atomic snapshot + SHA-256 integrity hash + Base64 token + Os.Unix.onSignal */
    const snapText = JSON.stringify(rpcReply, null, 2);
    await File.replaceContents(snapPath, snapText);
    const snapHash = Crypto.hash('sha256', File.readAllBytes(snapPath));
    const token = utf8Encoder.encode(snapHash.slice(0, 16)).toBase64();
    if (utf8Decoder.decode(Uint8Array.fromBase64(token)) !== snapHash.slice(0, 16))
      throw new Error('Base64 round-trip mismatch');

    /* Demonstrate clean signal subscription + self-delivered SIGUSR1 */
    let sigReceived = false;
    let onSig;
    const sigDone = new Promise(resolve => { onSig = resolve; });
    sigWatcher = Os.Unix.onSignal('SIGUSR1', sig => {
      sigReceived = (sig === 'SIGUSR1');
      onSig();
    }, { once: true });
    await Subprocess.exec(['kill', '-USR1', String(Process.getPid())]);
    await withTimeout(sigDone, 3000, 'SIGUSR1 delivery');
    if (!sigReceived || !sigWatcher.isCancelled)
      throw new Error('Os.Unix.onSignal check failed');

    /* 6. Iterate workspace directory using Fs.openDir() + for..of + Fs.stat() */
    const files = [];
    const dir = Fs.openDir(workDir);
    try {
      for (const name of dir) {
        const st = Fs.stat(Path.join(workDir, name));
        files.push(`${name}(${st.isDir ? 'dir' : System.formatSize(st.size)})`);
      }
    } finally {
      dir.close();
    }

    console.log(
      `[05_linux_agent] OK | os=${rpcReply.os} | reloads=${reloadCount} | ` +
      `cpuAvg=${cpuAvg} | sha256=${snapHash.slice(0, 12)} | sh=${System.which('sh')} | ` +
      `entries=${files.sort().join(',')}`
    );
  } finally {
    if (sigWatcher && !sigWatcher.isCancelled) sigWatcher.cancel();
    if (watcher && !watcher.isCancelled) watcher.cancel();
    if (listener) await listener.close();
    if (db) db.close();
    removeTree(workDir);
  }
})();
