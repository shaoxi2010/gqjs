#!/usr/bin/env gqjs
/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 08: Single-process modular D-Bus daemon with supervision & Fs.watch hot-reload
 *
 * Production-style reference for consolidating multiple small services into 1 process:
 *  - Auto-discovers `services/*.js` and watches the directory live via `Fs.watch()`
 *  - Hot-adds new `*.js` files, hot-reloads modified files via versioned `Script.load()`,
 *    and auto-stops/unexports services when their `.js` file is removed
 *  - Shares one GDBusConnection & one Bus Name across multiple D-Bus object paths
 *  - Isolates per-service syntax/init failures with automatic partial-init rollback
 *  - Supervises managed callbacks (`ctx.setInterval`/`setTimeout`/`on`/`runTask`) and
 *    auto-quarantines flapping services after `maxFaults` consecutive errors
 *  - Exposes `/org/gumqjs/Daemon` control plane: ListServices, GetStatus, GetServiceInfo,
 *    StopService, RestartService & ServiceStateChanged signal
 *  - Note: isolates JS/async faults; untrusted FFI or tight CPU loops still require
 *    separate VMs/threads (`04_embed_multithread.c`) or separate processes
 *
 * Run self-test (verifies hot-add, hot-reload, hot-remove & fault quarantine):
 *   dbus-run-session -- gqjs run examples/08_modular_daemon/main.js
 *
 * Run as a persistent daemon (drop/edit/delete files in services/ while running):
 *   dbus-run-session -- ./examples/08_modular_daemon/main.js --serve
 */

import { Cli } from '../../js/cli.js';
import { sdNotify } from '../../js/systemd.js';

const BASE_PATH = '/org/gumqjs/Daemon';
const DAEMON_IFACE = 'org.gumqjs.Daemon1';
const DEFAULT_MAX_FAULTS = 3;
const WATCH_DEBOUNCE_MS = 40;
const EXIT_HOOK_TIMEOUT_MS = 1000;

const utf8Decoder = new TextDecoder();

const DAEMON_XML = `
  <node>
    <interface name='${DAEMON_IFACE}'>
      <method name='ListServices'>
        <arg type='as' name='services' direction='out'/>
      </method>
      <method name='GetStatus'>
        <arg type='a{sv}' name='status' direction='out'/>
      </method>
      <method name='GetServiceInfo'>
        <arg type='s' name='name' direction='in'/>
        <arg type='a{sv}' name='info' direction='out'/>
      </method>
      <method name='StopService'>
        <arg type='s' name='name' direction='in'/>
        <arg type='b' name='stopped' direction='out'/>
      </method>
      <method name='RestartService'>
        <arg type='s' name='name' direction='in'/>
        <arg type='b' name='running' direction='out'/>
      </method>
      <signal name='ServiceStateChanged'>
        <arg type='s' name='name'/>
        <arg type='s' name='status'/>
        <arg type='s' name='detail'/>
      </signal>
    </interface>
  </node>`;

const cli = Cli.parse({
  name: 'gqjs-modular-daemon',
  version: '0.2.0',
  description: 'Single-process modular D-Bus daemon with fault isolation & Fs.watch hot-reload',
  options: {
    serve: { short: 's', type: 'boolean', description: 'Run continuously until SIGTERM/SIGINT' },
    bus: {
      short: 'b',
      type: 'string',
      default: 'session',
      choices: ['session', 'system'],
      description: 'D-Bus bus type',
    },
    name: { short: 'n', type: 'string', description: 'Override D-Bus well-known bus name' },
    'services-dir': {
      short: 'd',
      type: 'string',
      default: Path.join(import.meta.dirname, 'services'),
      description: 'Directory containing *.js sub-service plugins',
    },
    watch: {
      type: 'boolean',
      default: true,
      description: 'Watch services dir for hot-add/reload/remove (--no-watch to disable)',
    },
  },
});

function formatError(err) {
  if (err instanceof Error)
    return err.message || err.toString();
  return String(err);
}

function assert(cond, msg) {
  if (!cond)
    throw new Error(msg);
}

function isServiceFileName(name) {
  return name.endsWith('.js') && !name.startsWith('_') && !name.startsWith('.');
}

function readServiceSnapshot(filePath) {
  if (!Fs.exists(filePath))
    return null;
  const st = Fs.stat(filePath);
  if (!st.isFile)
    return null;
  const bytes = File.readAllBytes(filePath);
  return {
    file: Path.canonicalize(filePath),
    hash: Crypto.hash('sha256', bytes),
    source: utf8Decoder.decode(bytes),
  };
}

function scanServiceDirectory(servicesDir) {
  const result = new Map();
  if (!Fs.exists(servicesDir))
    return result;
  const files = Fs.listDir(servicesDir).filter(isServiceFileName).sort();
  for (const name of files) {
    try {
      const snap = readServiceSnapshot(Path.join(servicesDir, name));
      if (snap !== null)
        result.set(snap.file, snap);
    } catch (_) {
      /* Ignore transient ENOENT if file vanished mid-scan; next watch tick reconciles. */
    }
  }
  return result;
}

function createEventBus() {
  const listeners = new Map();
  return {
    on(topic, fn) {
      let set = listeners.get(topic);
      if (!set) {
        set = new Set();
        listeners.set(topic, set);
      }
      set.add(fn);
      return () => {
        set.delete(fn);
        if (set.size === 0)
          listeners.delete(topic);
      };
    },
    emit(topic, payload) {
      const set = listeners.get(topic);
      if (!set)
        return;
      /* Snapshot & isolate each listener so one bad subscriber never breaks the emitter. */
      for (const fn of [...set]) {
        try {
          fn(payload);
        } catch (err) {
          console.error(`[event-bus] unhandled listener error on '${topic}':`, formatError(err));
        }
      }
    },
  };
}

function waitForShutdownSignal() {
  return new Promise(resolve => {
    let settled = false;
    const finish = sig => {
      if (settled)
        return;
      settled = true;
      sigTerm.cancel();
      sigInt.cancel();
      resolve(sig);
    };
    const sigTerm = Os.Unix.onSignal('SIGTERM', () => finish('SIGTERM'));
    const sigInt = Os.Unix.onSignal('SIGINT', () => finish('SIGINT'));
  });
}

function createSupervisor({ bus, busName, verbose }) {
  const events = createEventBus();
  const metrics = new Map();
  const entries = new Map();   /* service name -> entry */
  const byFile = new Map();    /* canonical file path -> entry */
  let daemonExportId = 0;
  let daemonReady = false;
  let moduleRev = 0;
  let nameSeq = 0;
  let watcher = null;
  let debounceTimer = null;
  let reconcileChain = Promise.resolve();
  let shuttingDown = false;

  const host = {
    async readHardwareTemp() {
      await sleep(5);
      const profile = metrics.get('profile');
      if (profile === 'performance') return 58.5;
      if (profile === 'powersave') return 36.0;
      return 42.5;
    },
  };

  function logDaemon(...args) {
    if (verbose)
      console.log('[08_modular_daemon]', ...args);
  }

  function emitStateChanged(entry, detail = '') {
    if (!daemonReady)
      return;
    bus.emitSignal(
      null, BASE_PATH, DAEMON_IFACE, 'ServiceStateChanged',
      'sss', [entry.name, entry.status, detail]
    );
  }

  function serialize(entry, task) {
    const next = entry.opChain.then(task, task);
    entry.opChain = next.catch(() => {});
    return next;
  }

  function isEpochActive(entry, epoch) {
    return entry.runEpoch === epoch &&
      (entry.status === 'starting' || entry.status === 'running');
  }

  function detachSync(entry) {
    for (const cancel of entry.syncDetach.splice(0).reverse()) {
      try {
        cancel();
      } catch (err) {
        logDaemon(`detach error in '${entry.name}':`, formatError(err));
      }
    }
    for (const id of entry.exportIds.splice(0).reverse())
      bus.unexportObject(id);
    entry.exportedPaths.length = 0;
  }

  function runWithTimeout(promise, ms) {
    let timer = null;
    const timeout = new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error(`exit hook timed out after ${ms}ms`)), ms);
    });
    return Promise.race([Promise.resolve(promise), timeout]).finally(() => clearTimeout(timer));
  }

  async function releaseResources(entry) {
    detachSync(entry);
    for (const fn of entry.cleanups.splice(0).reverse()) {
      try {
        await runWithTimeout(fn(), EXIT_HOOK_TIMEOUT_MS);
      } catch (err) {
        logDaemon(`cleanup error in '${entry.name}':`, formatError(err));
      }
    }
  }

  function recordBackgroundFault(entry, epoch, source, err) {
    if (!isEpochActive(entry, epoch))
      return;

    const reason = `${source}: ${formatError(err)}`;
    entry.faultCount++;
    entry.consecutiveFaults++;
    entry.lastError = reason;
    logDaemon(`fault in '${entry.name}' (${entry.consecutiveFaults}/${entry.maxFaults}): ${reason}`);

    if (entry.consecutiveFaults >= entry.maxFaults) {
      /* Invalidate epoch and detach timers/listeners/D-Bus exports immediately. */
      entry.runEpoch++;
      entry.status = 'faulted';
      detachSync(entry);
      serialize(entry, async () => {
        await releaseResources(entry);
        emitStateChanged(entry, reason);
      });
    }
  }

  function runGuarded(entry, epoch, source, fn, args) {
    if (!isEpochActive(entry, epoch))
      return;
    try {
      const res = fn(...args);
      if (res && typeof res.then === 'function') {
        res.then(
          () => {
            if (isEpochActive(entry, epoch))
              entry.consecutiveFaults = 0;
          },
          err => recordBackgroundFault(entry, epoch, source, err)
        );
      } else if (isEpochActive(entry, epoch)) {
        entry.consecutiveFaults = 0;
      }
    } catch (err) {
      recordBackgroundFault(entry, epoch, source, err);
    }
  }

  function createServiceContext(entry, epoch) {
    const timers = new Set();
    entry.syncDetach.push(() => {
      for (const cancel of timers)
        cancel();
      timers.clear();
    });

    return {
      bus,
      host,
      file: entry.file,
      basePath: BASE_PATH,
      setMetric(key, val) {
        metrics.set(key, val);
      },
      getMetrics() {
        return Object.fromEntries(metrics);
      },
      emit: events.emit,
      log(...args) {
        if (verbose)
          console.log(`[${entry.name}]`, ...args);
      },
      on(topic, fn) {
        const off = events.on(topic, payload => {
          runGuarded(entry, epoch, `event(${topic})`, fn, [payload]);
        });
        entry.syncDetach.push(off);
        return off;
      },
      setInterval(fn, ms) {
        const id = setInterval(() => {
          runGuarded(entry, epoch, 'interval', fn, []);
        }, ms);
        const cancel = () => {
          clearInterval(id);
          timers.delete(cancel);
        };
        timers.add(cancel);
        return cancel;
      },
      setTimeout(fn, ms) {
        let cancel = null;
        const id = setTimeout(() => {
          timers.delete(cancel);
          runGuarded(entry, epoch, 'timeout', fn, []);
        }, ms);
        cancel = () => {
          clearTimeout(id);
          timers.delete(cancel);
        };
        timers.add(cancel);
        return cancel;
      },
      runTask(fn) {
        runGuarded(entry, epoch, 'task', fn, []);
      },
      onStop(fn) {
        entry.cleanups.push(fn);
      },
      exportObject(path, xml, handlers) {
        const id = bus.exportObject(path, xml, handlers);
        entry.exportIds.push(id);
        entry.exportedPaths.push(path);
        return id;
      },
    };
  }

  async function compileFreshModule(entry, snap) {
    /* Unique `?rev=N` keeps directory prefix for relative imports while bypassing ESM cache. */
    const revName = `${entry.file}?rev=${++moduleRev}`;
    const mod = await Script.load(revName, snap.source);
    if (typeof mod.init !== 'function')
      throw new Error(`service '${Path.basename(entry.file)}' must export init(ctx)`);

    if (typeof mod.name === 'string' && mod.name.length > 0 && mod.name !== entry.name) {
      const conflict = entries.get(mod.name);
      if (conflict && conflict !== entry)
        throw new Error(`duplicate service name '${mod.name}'`);
      entries.delete(entry.name);
      entry.name = mod.name;
      entries.set(entry.name, entry);
    }

    entry.maxFaults = (Number.isInteger(mod.maxFaults) && mod.maxFaults > 0)
      ? mod.maxFaults
      : DEFAULT_MAX_FAULTS;
    entry.mod = mod;
    entry.sourceHash = snap.hash;
    entry.revision++;
  }

  async function startEntryUnlocked(entry, snap = null, detail = 'started') {
    if (entry.status === 'running' && snap === null)
      return true;

    entry.runEpoch++;
    const epoch = entry.runEpoch;
    entry.consecutiveFaults = 0;
    entry.lastError = '';
    entry.status = 'starting';

    try {
      if (snap !== null) {
        entry.sourceHash = snap.hash;
        entry.mod = null;
        await compileFreshModule(entry, snap);
      } else if (entry.mod === null) {
        const diskSnap = readServiceSnapshot(entry.file);
        if (diskSnap === null)
          throw new Error(`service file not found: ${entry.file}`);
        entry.sourceHash = diskSnap.hash;
        await compileFreshModule(entry, diskSnap);
      }

      const ctx = createServiceContext(entry, epoch);
      const handle = await entry.mod.init(ctx);
      if (handle && typeof handle.stop === 'function')
        entry.cleanups.push(() => handle.stop());
      /* Register symmetric `export [async] function exit(ctx)` only after init succeeds. */
      if (typeof entry.mod.exit === 'function')
        entry.cleanups.push(() => entry.mod.exit(ctx));

      if (entry.runEpoch !== epoch)
        return false;

      entry.status = 'running';
      logDaemon(`started '${entry.name}' (rev=${entry.revision})`);
      emitStateChanged(entry, detail);
      return true;
    } catch (err) {
      const reason = `init: ${formatError(err)}`;
      entry.runEpoch++;
      entry.faultCount++;
      entry.lastError = reason;
      entry.status = 'failed';
      await releaseResources(entry);
      logDaemon(`failed to start '${entry.name}': ${reason}`);
      emitStateChanged(entry, reason);
      return false;
    }
  }

  async function stopEntryUnlocked(entry, nextStatus = 'stopped', detail = 'stopped by control') {
    if (entry.status === nextStatus)
      return false;
    entry.runEpoch++;
    await releaseResources(entry);
    entry.status = nextStatus;
    emitStateChanged(entry, detail);
    return true;
  }

  function createEntry(filePath) {
    let initialName = Path.basename(filePath).replace(/\.js$/, '');
    if (entries.has(initialName))
      initialName = `${initialName}#${++nameSeq}`;
    const entry = {
      name: initialName,
      file: filePath,
      mod: null,
      sourceHash: '',
      revision: 0,
      status: 'stopped',
      maxFaults: DEFAULT_MAX_FAULTS,
      faultCount: 0,
      consecutiveFaults: 0,
      lastError: '',
      exportIds: [],
      exportedPaths: [],
      syncDetach: [],
      cleanups: [],
      runEpoch: 0,
      opChain: Promise.resolve(),
    };
    entries.set(entry.name, entry);
    byFile.set(entry.file, entry);
    return entry;
  }

  async function reconcileDirectoryUnlocked(servicesDir) {
    if (shuttingDown)
      return;

    const diskFiles = scanServiceDirectory(servicesDir);

    /* 1. Stop and remove services whose files were deleted or moved out. */
    for (const [filePath, entry] of [...byFile.entries()]) {
      if (!diskFiles.has(filePath)) {
        await serialize(entry, async () => {
          await stopEntryUnlocked(entry, 'removed', 'file removed');
          byFile.delete(filePath);
          if (entries.get(entry.name) === entry)
            entries.delete(entry.name);
        });
        logDaemon(`removed '${entry.name}'`);
      }
    }

    /* 2. Start newly added files and hot-reload modified files. */
    for (const [filePath, snap] of diskFiles.entries()) {
      let entry = byFile.get(filePath);
      if (!entry) {
        entry = createEntry(filePath);
        await serialize(entry, () => startEntryUnlocked(entry, snap, 'started'));
      } else if (snap.hash !== entry.sourceHash) {
        await serialize(entry, async () => {
          entry.runEpoch++;
          await releaseResources(entry);
          entry.status = 'stopped';
          await startEntryUnlocked(entry, snap, 'reloaded');
        });
      }
    }
  }

  function reconcileDirectory(servicesDir) {
    const next = reconcileChain.then(
      () => reconcileDirectoryUnlocked(servicesDir),
      () => reconcileDirectoryUnlocked(servicesDir)
    );
    reconcileChain = next.catch(err => {
      logDaemon('reconcile error:', formatError(err));
    });
    return next;
  }

  function watchDirectory(servicesDir) {
    if (watcher !== null)
      return;

    watcher = Fs.watch(servicesDir, (ev, changedPath, otherPath) => {
      if (shuttingDown)
        return;
      const base1 = changedPath ? Path.basename(changedPath) : '';
      const base2 = otherPath ? Path.basename(otherPath) : '';
      if (!isServiceFileName(base1) && !isServiceFileName(base2))
        return;

      if (debounceTimer !== null)
        clearTimeout(debounceTimer);
      debounceTimer = setTimeout(() => {
        debounceTimer = null;
        reconcileDirectory(servicesDir);
      }, WATCH_DEBOUNCE_MS);
    });
    logDaemon(`watching ${servicesDir}`);
  }

  function requireEntry(name) {
    const entry = entries.get(name);
    if (!entry)
      throw new Error(`unknown service '${name}'`);
    return entry;
  }

  function formatServiceInfo(entry) {
    return {
      name: entry.name,
      status: entry.status,
      revision: entry.revision,
      faultCount: entry.faultCount,
      consecutiveFaults: entry.consecutiveFaults,
      maxFaults: entry.maxFaults,
      lastError: entry.lastError,
      exportedPaths: [...entry.exportedPaths],
    };
  }

  function getDaemonStatus() {
    let runningCount = 0;
    let failedCount = 0;
    let faultedCount = 0;
    const exportedPaths = [BASE_PATH];
    for (const entry of entries.values()) {
      if (entry.status === 'running') runningCount++;
      else if (entry.status === 'failed') failedCount++;
      else if (entry.status === 'faulted') faultedCount++;
      exportedPaths.push(...entry.exportedPaths);
    }
    return {
      busName,
      host: System.getHostName(),
      pid: Process.getPid(),
      watching: watcher !== null,
      serviceCount: entries.size,
      runningCount,
      failedCount,
      faultedCount,
      exportedPaths,
    };
  }

  function exportControl() {
    daemonExportId = bus.exportObject(BASE_PATH, DAEMON_XML, {
      [DAEMON_IFACE]: {
        methods: {
          ListServices() {
            return [...entries.keys()].sort();
          },
          GetStatus() {
            return getDaemonStatus();
          },
          GetServiceInfo(name) {
            return formatServiceInfo(requireEntry(name));
          },
          StopService(name) {
            const entry = requireEntry(name);
            return serialize(entry, () => stopEntryUnlocked(entry));
          },
          RestartService(name) {
            const entry = requireEntry(name);
            return serialize(entry, async () => {
              const diskSnap = readServiceSnapshot(entry.file);
              const changed = diskSnap !== null && diskSnap.hash !== entry.sourceHash;
              if (entry.status === 'running')
                await stopEntryUnlocked(entry, 'stopped', 'restarting');
              return startEntryUnlocked(entry, changed ? diskSnap : null, 'restarted');
            });
          },
        },
      },
    });
    daemonReady = true;
  }

  async function shutdown() {
    shuttingDown = true;
    daemonReady = false;
    if (debounceTimer !== null) {
      clearTimeout(debounceTimer);
      debounceTimer = null;
    }
    if (watcher !== null) {
      watcher.cancel();
      watcher = null;
    }
    await reconcileChain;

    const list = [...entries.values()].reverse();
    await Promise.all(list.map(entry => serialize(entry, async () => {
      entry.runEpoch++;
      await releaseResources(entry);
      entry.status = 'stopped';
    })));
    if (daemonExportId) {
      bus.unexportObject(daemonExportId);
      daemonExportId = 0;
    }
  }

  return {
    loadDirectory: reconcileDirectory,
    watchDirectory,
    exportControl,
    shutdown,
    metrics,
    listRunning: () => [...entries.values()].filter(e => e.status === 'running').map(e => e.name),
  };
}

function copyServiceFixtures(srcDir, dstDir) {
  for (const name of Fs.listDir(srcDir).filter(isServiceFileName).sort())
    Fs.copyFile(Path.join(srcDir, name), Path.join(dstDir, name));
}

function removeTempDir(dirPath) {
  if (!Fs.exists(dirPath))
    return;
  for (const name of Fs.listDir(dirPath))
    Fs.unlink(Path.join(dirPath, name));
  Fs.rmdir(dirPath);
}

async function expectDBusError(promise, label) {
  let failed = false;
  try {
    await promise;
  } catch (_) {
    failed = true;
  }
  assert(failed, `expected D-Bus call to fail: ${label}`);
}

async function runSelfTest(bus, busName, supervisor, servicesDir) {
  const profileSignals = [];
  const stateSignals = [];
  const waiters = [];

  function waitForState(svcName, expectedStatus, expectedDetail = null, timeoutMs = 3000) {
    return new Promise((resolve, reject) => {
      const waiter = { svcName, expectedStatus, expectedDetail, resolve, timer: null };
      waiter.timer = setTimeout(() => {
        const idx = waiters.indexOf(waiter);
        if (idx >= 0) waiters.splice(idx, 1);
        reject(new Error(`timeout waiting for ${svcName} -> ${expectedStatus}`));
      }, timeoutMs);
      waiters.push(waiter);
    });
  }

  let onProfileSignal;
  let sigTimer = null;
  const gotProfileSignal = new Promise((resolve, reject) => {
    onProfileSignal = resolve;
    sigTimer = setTimeout(() => reject(new Error('timeout waiting for ProfileChanged')), 3000);
  }).finally(() => clearTimeout(sigTimer));

  const profileSubId = bus.subscribeSignal(
    busName, 'org.gumqjs.Power1', 'ProfileChanged', `${BASE_PATH}/Power`,
    payload => {
      profileSignals.push(payload);
      onProfileSignal(payload);
    }
  );
  const stateSubId = bus.subscribeSignal(
    busName, DAEMON_IFACE, 'ServiceStateChanged', BASE_PATH,
    payload => {
      stateSignals.push(payload);
      const [name, status, detail] = payload;
      for (let i = waiters.length - 1; i >= 0; i--) {
        const w = waiters[i];
        if (w.svcName === name && w.expectedStatus === status &&
            (w.expectedDetail === null || w.expectedDetail === detail)) {
          waiters.splice(i, 1);
          clearTimeout(w.timer);
          w.resolve(payload);
        }
      }
    }
  );

  try {
    /* 1. Verify baseline services & GDBus child-node introspection */
    const services = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'ListServices');
    assert(services.join(',') === 'led,power,telemetry', `unexpected services: ${services}`);

    const status = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'GetStatus');
    assert(status.watching === true && status.runningCount === 3 && status.exportedPaths.length === 4,
      `unexpected daemon status: ${JSON.stringify(status)}`);

    const xml = await bus.call(
      busName, BASE_PATH, 'org.freedesktop.DBus.Introspectable', 'Introspect'
    );
    const childNodes = Xml.findAll(Xml.parse(xml), 'node').map(n => n.attributes.name).sort();
    assert(childNodes.join(',') === 'Led,Power,Telemetry',
      `unexpected D-Bus object tree children: ${childNodes}`);

    /* 2. Fs.watch hot-add -> hot-reload (v1 -> v2) -> broken edit -> auto-recovery (v3) -> hot-remove */
    const hotPath = Path.join(servicesDir, 'hot_echo.js');
    const makeEchoPlugin = tag => `
      export const name = 'hot_echo';
      const IFACE = 'org.gumqjs.HotEcho1';
      const XML = "<node><interface name='" + IFACE + "'><method name='Echo'><arg type='s' name='msg' direction='in'/><arg type='s' name='reply' direction='out'/></method></interface></node>";
      export function init(ctx) {
        ctx.exportObject(ctx.basePath + '/HotEcho', XML, {
          [IFACE]: { methods: { Echo(msg) { return '${tag}:' + msg; } } }
        });
      }
      export async function exit(ctx) {
        await sleep(2);
        const count = ctx.getMetrics().hotEchoExits || 0;
        ctx.setMetric('hotEchoExits', count + 1);
      }
    `;

    const added = waitForState('hot_echo', 'running', 'started');
    await File.replaceContents(hotPath, makeEchoPlugin('v1'));
    await added;
    assert((await bus.call(busName, `${BASE_PATH}/HotEcho`, 'org.gumqjs.HotEcho1', 'Echo', 's', ['hi'])) === 'v1:hi',
      'hot-added service v1 failed');

    const reloaded = waitForState('hot_echo', 'running', 'reloaded');
    await File.replaceContents(hotPath, makeEchoPlugin('v2'));
    await reloaded;
    assert((await bus.call(busName, `${BASE_PATH}/HotEcho`, 'org.gumqjs.HotEcho1', 'Echo', 's', ['hi'])) === 'v2:hi',
      'hot-reloaded service v2 failed');

    const brokenEdit = waitForState('hot_echo', 'failed');
    await File.replaceContents(hotPath, 'export const broken = {{{;\n');
    await brokenEdit;
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/HotEcho`, 'org.gumqjs.HotEcho1', 'Echo', 's', ['hi']),
      'broken hot-reloaded service must be unexported'
    );

    const recovered = waitForState('hot_echo', 'running', 'reloaded');
    await File.replaceContents(hotPath, makeEchoPlugin('v3'));
    await recovered;
    assert((await bus.call(busName, `${BASE_PATH}/HotEcho`, 'org.gumqjs.HotEcho1', 'Echo', 's', ['ok'])) === 'v3:ok',
      'auto-recovered service v3 failed');

    const removed = waitForState('hot_echo', 'removed');
    Fs.unlink(hotPath);
    await removed;
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/HotEcho`, 'org.gumqjs.HotEcho1', 'Echo', 's', ['bye']),
      'deleted service must be unexported'
    );
    const afterRemove = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'ListServices');
    assert(!afterRemove.includes('hot_echo'), `hot_echo still listed after delete: ${afterRemove}`);
    /* exit(ctx) ran for v1->v2, v2->fail, v3->rm (3 times), never for failed syntax edit. */
    assert(supervisor.metrics.get('hotEchoExits') === 3,
      `expected hotEchoExits === 3, got ${supervisor.metrics.get('hotEchoExits')}`);

    /* 3. Fault isolation via live watched files: syntax error, partial-init, bad listener & flapping timer */
    const syntaxFile = Path.join(servicesDir, 'broken_syntax.js');
    const initFile = Path.join(servicesDir, 'broken_init.js');
    const listenerFile = Path.join(servicesDir, 'bad_listener.js');
    const flappingFile = Path.join(servicesDir, 'flapping_timer.js');

    const wSyntax = waitForState('broken_syntax', 'failed');
    const wInit = waitForState('broken_init', 'failed');
    const wListener = waitForState('bad_listener', 'running', 'started');
    const wFlapping = waitForState('flapping_timer', 'faulted');

    await File.replaceContents(syntaxFile, 'export const broken = {{{;\n');
    await File.replaceContents(initFile, `
      export const name = 'broken_init';
      const XML = "<node><interface name='org.gumqjs.Broken1'><method name='Ping'/></interface></node>";
      export function init(ctx) {
        ctx.exportObject(ctx.basePath + '/BrokenInit', XML, { 'org.gumqjs.Broken1': { methods: { Ping() {} } } });
        ctx.setInterval(() => { ctx.setMetric('leakedTick', true); }, 5);
        throw new Error('init boom');
      }
    `);
    await File.replaceContents(listenerFile, `
      export const name = 'bad_listener';
      export const maxFaults = 1;
      const XML = "<node><interface name='org.gumqjs.BadListener1'><method name='Ping'/></interface></node>";
      export function init(ctx) {
        ctx.exportObject(ctx.basePath + '/BadListener', XML, { 'org.gumqjs.BadListener1': { methods: { Ping() {} } } });
        ctx.on('power:profile', () => { throw new Error('listener boom'); });
      }
    `);
    await File.replaceContents(flappingFile, `
      export const name = 'flapping_timer';
      export const maxFaults = 2;
      const XML = "<node><interface name='org.gumqjs.Flapping1'><method name='Ping'/></interface></node>";
      export function init(ctx) {
        ctx.exportObject(ctx.basePath + '/Flapping', XML, { 'org.gumqjs.Flapping1': { methods: { Ping() {} } } });
        ctx.setInterval(async () => {
          await sleep(1);
          throw new Error('async tick boom');
        }, 10);
      }
    `);

    await Promise.all([wSyntax, wInit, wListener]);

    const initInfo = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'GetServiceInfo', 's', ['broken_init']);
    assert(initInfo.status === 'failed' && initInfo.lastError.includes('init boom') && initInfo.exportedPaths.length === 0,
      `expected broken_init rolled back: ${JSON.stringify(initInfo)}`);
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/BrokenInit`, 'org.gumqjs.Broken1', 'Ping'),
      'rolled-back BrokenInit path'
    );

    /* 4. Power profile change succeeds even when bad_listener throws, and LED still syncs */
    const wBadFaulted = waitForState('bad_listener', 'faulted');
    const powerRes = await bus.call(
      busName, `${BASE_PATH}/Power`, 'org.gumqjs.Power1', 'SetProfile', 's', ['performance']
    );
    assert(powerRes.profile === 'performance' && powerRes.seq === 1,
      `unexpected SetProfile result: ${JSON.stringify(powerRes)}`);

    const sig = await gotProfileSignal;
    assert(sig[0] === 'performance' && sig[1] === 1, `unexpected signal: ${JSON.stringify(sig)}`);

    const syncedBrightness = await bus.call(
      busName, `${BASE_PATH}/Led`, 'org.freedesktop.DBus.Properties',
      'Get', 'ss', ['org.gumqjs.Led1', 'Brightness']
    );
    assert(syncedBrightness === 100, `expected LED brightness synced to 100, got ${syncedBrightness}`);

    await Promise.all([wBadFaulted, wFlapping]);
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/BadListener`, 'org.gumqjs.BadListener1', 'Ping'),
      'quarantined BadListener path'
    );
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/Flapping`, 'org.gumqjs.Flapping1', 'Ping'),
      'quarantined Flapping path'
    );

    /* 5. Client input errors do NOT quarantine healthy service; Stop/Restart single service */
    assert((await bus.call(busName, `${BASE_PATH}/Led`, 'org.gumqjs.Led1', 'SetBrightness', 'u', [70])) === 70,
      'LED SetBrightness failed');
    assert((await bus.call(busName, `${BASE_PATH}/Led`, 'org.gumqjs.Led1', 'BlinkAsync', 'u', [2])) === 2,
      'LED BlinkAsync failed');

    for (let i = 0; i < 4; i++) {
      await expectDBusError(
        bus.call(busName, `${BASE_PATH}/Power`, 'org.gumqjs.Power1', 'SetProfile', 's', ['invalid']),
        'invalid profile input'
      );
    }
    const powerInfo = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'GetServiceInfo', 's', ['power']);
    assert(powerInfo.status === 'running' && powerInfo.faultCount === 0,
      `client input errors must not quarantine power: ${JSON.stringify(powerInfo)}`);

    assert((await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'StopService', 's', ['telemetry'])) === true,
      'StopService(telemetry) should return true');
    assert(typeof supervisor.metrics.get('telemetryFlushedSamples') === 'number',
      'expected telemetry async exit(ctx) to flush samples metric on stop');
    await expectDBusError(
      bus.call(busName, `${BASE_PATH}/Telemetry`, 'org.gumqjs.Telemetry1', 'GetSnapshot'),
      'stopped Telemetry path'
    );
    assert((await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'RestartService', 's', ['telemetry'])) === true,
      'RestartService(telemetry) should return true');

    await sleep(35);
    const snap = await bus.call(
      busName, `${BASE_PATH}/Telemetry`, 'org.gumqjs.Telemetry1', 'GetSnapshot'
    );
    assert(
      snap.profile === 'performance' && snap.brightness === 70 &&
      Math.abs(snap.tempC - 58.5) < 1e-6 && snap.samples >= 1,
      `unexpected telemetry snapshot after restart: ${JSON.stringify(snap)}`
    );

    /* 6. Delete fault files -> Fs.watch removes them and daemon returns to clean 3-service state */
    const cleanups = [
      waitForState('broken_syntax', 'removed'),
      waitForState('broken_init', 'removed'),
      waitForState('bad_listener', 'removed'),
      waitForState('flapping_timer', 'removed'),
    ];
    for (const f of [syntaxFile, initFile, listenerFile, flappingFile])
      Fs.unlink(f);
    await Promise.all(cleanups);

    const finalStatus = await bus.call(busName, BASE_PATH, DAEMON_IFACE, 'GetStatus');
    assert(!supervisor.metrics.get('leakedTick'), 'broken_init partial timer must never fire after rollback');
    assert(
      finalStatus.runningCount === 3 && finalStatus.failedCount === 0 && finalStatus.faultedCount === 0,
      `expected clean 3-service state after deleting fault plugins: ${JSON.stringify(finalStatus)}`
    );

    console.log(
      `[08_modular_daemon] OK | bus=${busName} | hotReload=v1->v2->fail->v3->rm | ` +
      `running=${finalStatus.runningCount} | stateSignals=${stateSignals.length} | samples=${snap.samples}`
    );
  } finally {
    for (const w of waiters.splice(0))
      clearTimeout(w.timer);
    bus.unsubscribeSignal(stateSubId);
    bus.unsubscribeSignal(profileSubId);
  }
}

const busName = cli.values.name || (
  cli.values.serve
    ? 'org.gumqjs.ModularDaemon'
    : `org.gumqjs.ModularDaemon${Process.getPid()}`
);

/* Self-test runs on a temporary copy of services/ so Fs.watch tests never mutate the repo. */
let tempServicesDir = null;
let activeServicesDir = cli.values['services-dir'];
if (!cli.values.serve) {
  tempServicesDir = Fs.mkdtemp('gqjs-daemon-svcs-XXXXXX');
  copyServiceFixtures(activeServicesDir, tempServicesDir);
  activeServicesDir = tempServicesDir;
}

const bus = cli.values.bus === 'system' ? await DBus.system() : await DBus.session();
const supervisor = createSupervisor({ bus, busName, verbose: cli.values.serve });
let nameId = 0;

try {
  await supervisor.loadDirectory(activeServicesDir);
  supervisor.exportControl();

  /* Claim the single bus name only after all healthy services & control plane are exported. */
  nameId = await bus.ownName(busName);

  if (cli.values.watch)
    supervisor.watchDirectory(activeServicesDir);

  if (cli.values.serve) {
    await sdNotify('READY=1');
    console.log(
      `[08_modular_daemon] serving ${busName} ` +
      `(${supervisor.listRunning().join(', ')}) on ${cli.values.bus} bus`
    );
    const sig = await waitForShutdownSignal();
    console.log(`[08_modular_daemon] received ${sig}, shutting down`);
  } else {
    await runSelfTest(bus, busName, supervisor, activeServicesDir);
  }
} finally {
  await supervisor.shutdown();
  if (nameId)
    bus.unownName(nameId);
  if (tempServicesDir !== null)
    removeTempDir(tempServicesDir);
}
