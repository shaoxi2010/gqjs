#!/usr/bin/env gqjs
/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 01: Importing a native .so addon via standard ES Modules
 *
 * Run via meson test or standalone:
 *   GQJS_MODULE_PATH=/path/to/builddir gqjs run examples/01_native_addon.js
 */

import addon, { add, fnv1a, readSensorAsync, DeviceChannel } from 'native_addon';

function assert(cond, msg) {
  if (!cond) throw new Error(`Assertion failed: ${msg}`);
}

// 1. Default & named imports resolve to the exact same exports object
assert(addon.add === add, 'default.add === named add');
assert(add(20, 22) === 42, 'add(20, 22) === 42');
assert(add(9007199254740991n, 10n) === 9007199254741001n, '64-bit BigInt add');
assert(fnv1a('gumquick') === fnv1a(new TextEncoder().encode('gumquick')), 'fnv1a string/bytes match');

// 2. Dynamic import() returns the same per-VM singleton instance
const dyn = await import('native_addon');
assert(dyn.default === addon, 'dynamic import singleton');

// 3. Cancellable GSource-backed GumQuickPromise (success, structured GError reject & timeout)
const reading = await readSensorAsync('soc-temp', 5);
assert(reading.channel === 'soc-temp' && reading.celsius === 36.75, 'async sensor reading');

let offlineErr = null;
try {
  await readSensorAsync('offline', 5);
} catch (e) {
  offlineErr = e;
}
assert(offlineErr && offlineErr.code === 'ENOENT', 'readSensorAsync structured GError reject');

let timedOut = false;
try {
  await readSensorAsync('slow-temp', 500, { timeout: 10 });
} catch (e) {
  timedOut = e && e.name === 'TimeoutError';
}
assert(timedOut, 'readSensorAsync supports { timeout } cancellation');

// 4. First-class GumQuickResource class with ES6 subclass inheritance & serialized GTask work
class LabeledChannel extends DeviceChannel {
  constructor(name, unit) {
    super(name);
    this.unit = unit;
  }
  summary() {
    const s = this.stats();
    return `${s.name}: ${s.avg}${this.unit} (n=${s.count})`;
  }
}

const ch = new LabeledChannel('vbus', 'V');
ch.push(5.0);
const [c2, c3] = await Promise.all([
  ch.sampleAsync(5.2, 5),
  ch.sampleAsync(5.4, 5),
]);
assert(c2 === 2 && c3 === 3, 'serialized sampleAsync preserves FIFO order');

// 4a. GTask worker business error -> rejected Promise (finish_fn is skipped)
let invalidErr = null;
try {
  await ch.sampleAsync(-1, 5);
} catch (e) {
  invalidErr = e;
}
assert(invalidErr && invalidErr.code === 'EINVAL', 'sampleAsync GTask worker error');

// 4b. GTask finish_fn *error -> rejected Promise on JS thread without mutating channel state
let finishErr = null;
try {
  await ch.sampleAsync(1500, 5);
} catch (e) {
  finishErr = e;
}
assert(finishErr && finishErr.code === 'EINVAL' && /limit 1000/.test(finishErr.message),
  'sampleAsync GTask finish_fn GError reject');
assert(ch.stats().count === 3, 'finish_fn error does not mutate channel state');

// 4c. GTask aborted mid-flight via AbortController -> rejects with AbortSignal.reason
const acInFlight = new AbortController();
const inFlightP = ch.sampleAsync(6.0, 500, { signal: acInFlight.signal });
setTimeout(() => acInFlight.abort('abort-inflight'), 10);
let abortInFlightReason = null;
try {
  await inFlightP;
} catch (e) {
  abortInFlightReason = e;
}
assert(abortInFlightReason === 'abort-inflight', 'sampleAsync in-flight GTask abort');

// 4d. Queued serialized GTask aborted before entering worker -> skipped without affecting queue
const acQueued = new AbortController();
const headP = ch.sampleAsync(5.6, 20);
const queuedP = ch.sampleAsync(99.0, 20, { signal: acQueued.signal });
acQueued.abort('abort-queued');
let abortQueuedReason = null;
try {
  await queuedP;
} catch (e) {
  abortQueuedReason = e;
}
assert(abortQueuedReason === 'abort-queued', 'sampleAsync queued GTask abort');
assert((await headP) === 4, 'head serialized job still succeeds after queued sibling abort');

const stats = ch.stats();
assert(stats.count === 4 && Math.abs(stats.avg - 5.3) < 1e-9 && !stats.closed, 'channel stats');
await ch.close();
assert(ch.stats().closed === true, 'channel closed state');

// 4e. Calling async method on closed GumQuickResource returns rejected Promise immediately
let closedErr = null;
try {
  await ch.sampleAsync(1.0, 5);
} catch (e) {
  closedErr = e;
}
assert(closedErr && /closed/i.test(closedErr.message), 'closed resource rejects immediately');

console.log(
  `[01_native_addon] OK | add=${add(20, 22)} | fnv1a=0x${fnv1a('gumquick').toString(16)} | ` +
  `sensor=${reading.channel}:${reading.celsius}C | ${ch.summary()}`
);
