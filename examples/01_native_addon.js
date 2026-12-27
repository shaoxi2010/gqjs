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

// 3. Async native GumQuickPromise scheduled on the VM's GMainContext
const reading = await readSensorAsync('soc-temp', 5);
assert(reading.channel === 'soc-temp' && reading.celsius === 36.75, 'async sensor reading');

// 4. First-class native class with ES6 subclass inheritance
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
ch.push(5.2);
const stats = ch.stats();
assert(stats.count === 2 && Math.abs(stats.avg - 5.1) < 1e-9, 'channel stats');
ch.close();

console.log(
  `[01_native_addon] OK | add=${add(20, 22)} | fnv1a=0x${fnv1a('gumquick').toString(16)} | ` +
  `sensor=${reading.channel}:${reading.celsius}C | ${ch.summary()}`
);
