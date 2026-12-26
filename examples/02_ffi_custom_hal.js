/*
 * Example 02 (JS side): Wrap a custom C HAL shared library (libdemo_hal.so)
 *
 * Highlights:
 *  - Struct returned by value via libffi (['int32', 'int32', 'double'])
 *  - SystemFunction mapping C errno into idiomatic JS RangeError
 *  - Zero-copy waveform buffer filled by C and viewed via ArrayBuffer.wrap()
 *  - NativeCallback subscribing JS event listeners to C callbacks
 *
 * Run:
 *   GQJS_DEMO_HAL_SO=./libdemo_hal.so gqjs run examples/02_ffi_custom_hal.js
 */

const soPath = Process.getenv('GQJS_DEMO_HAL_SO') || './libdemo_hal.so';

class DemoHal {
  constructor(path) {
    this.mod = Module.load(path);
    this._setBacklight = new SystemFunction(
      this.mod.getExportByName('hal_set_backlight'), 'int32', ['int32']
    );
    this._getBacklight = new NativeFunction(
      this.mod.getExportByName('hal_get_backlight'), 'int32', []
    );
    this._setVolume = new SystemFunction(
      this.mod.getExportByName('hal_set_volume'), 'int32', ['int32']
    );
    /* Struct return type: [int32 backlight, int32 volume, double temp_c] */
    this._queryStatus = new NativeFunction(
      this.mod.getExportByName('hal_query_status'), ['int32', 'int32', 'double'], []
    );
    this._fillWaveform = new NativeFunction(
      this.mod.getExportByName('hal_fill_waveform'), 'void', ['pointer', 'size_t', 'uint8']
    );
    this._subscribeEvents = new NativeFunction(
      this.mod.getExportByName('hal_subscribe_events'), 'void', ['pointer', 'pointer']
    );
    this._emitEvent = new NativeFunction(
      this.mod.getExportByName('hal_emit_event'), 'void', ['int32', 'pointer']
    );
    this._eventCb = null;
  }

  setBacklight(pct) {
    const r = this._setBacklight(pct);
    if (r.value !== 0)
      throw new RangeError(`hal_set_backlight(${pct}) failed (errno=${r.errno})`);
  }

  getBacklight() {
    return this._getBacklight();
  }

  setVolume(pct) {
    const r = this._setVolume(pct);
    if (r.value !== 0)
      throw new RangeError(`hal_set_volume(${pct}) failed (errno=${r.errno})`);
  }

  queryStatus() {
    const [backlight, volume, tempC] = this._queryStatus();
    return { backlight, volume, tempC };
  }

  fillWaveform(length, amplitude) {
    const raw = Memory.alloc(length);
    this._fillWaveform(raw, length, amplitude);
    /* Zero-copy view over C heap buffer; copy out before `raw` is GC'd */
    return Array.from(new Uint8Array(ArrayBuffer.wrap(raw, length)));
  }

  onEvent(handler) {
    /* Keep NativeCallback referenced on `this` while registered in C */
    this._eventCb = new NativeCallback((code, detailPtr, _ud) => {
      handler(code, detailPtr.readUtf8String());
    }, 'void', ['int32', 'pointer', 'pointer']);
    this._subscribeEvents(this._eventCb, NULL);
  }

  clearEvents() {
    this._subscribeEvents(NULL, NULL);
    this._eventCb = null;
  }

  emitTestEvent(code, detail) {
    const cstr = Memory.allocUtf8String(detail);
    this._emitEvent(code, cstr);
  }
}

const hal = new DemoHal(soPath);

hal.setBacklight(65);
hal.setVolume(30);
if (hal.getBacklight() !== 65)
  throw new Error('backlight mismatch');

let threwRange = false;
try {
  hal.setBacklight(150);
} catch (e) {
  threwRange = e instanceof RangeError;
}
if (!threwRange)
  throw new Error('expected RangeError for out-of-range backlight');

const status = hal.queryStatus();
if (status.backlight !== 65 || status.volume !== 30 || Math.abs(status.tempC - 42.5) > 1e-9)
  throw new Error(`unexpected status: ${JSON.stringify(status)}`);

const wave = hal.fillWaveform(6, 10);
if (JSON.stringify(wave) !== JSON.stringify([0, 10, 20, 30, 40, 50]))
  throw new Error(`unexpected waveform: ${JSON.stringify(wave)}`);

const received = [];
hal.onEvent((code, detail) => received.push({ code, detail }));
hal.emitTestEvent(101, 'thermal-ok');
hal.emitTestEvent(202, 'audio-plugged');
hal.clearEvents();

if (received.length !== 2 || received[0].detail !== 'thermal-ok' || received[1].code !== 202)
  throw new Error(`unexpected events: ${JSON.stringify(received)}`);

console.log(
  `[02_ffi_custom_hal] OK | status=${JSON.stringify(status)} | events=${received.length}`
);
