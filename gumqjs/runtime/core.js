import { AbortController, AbortSignal } from './abort.js';
import { Console } from './console.js';

const MAX_TIMER_DELAY = 2147483647;

const _setTimeoutFn = _setTimeout;
const _setIntervalFn = _setInterval;
const _clearTimeoutFn = clearTimeout;

function normalizeTimerDelay(delay) {
  const d = Number(delay);
  if (!Number.isFinite(d) || d <= 0)
    return 0;
  return Math.min(Math.trunc(d), MAX_TIMER_DELAY);
}

Object.defineProperties(globalThis, {
  AbortController: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: AbortController,
  },
  AbortSignal: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: AbortSignal,
  },
  setTimeout: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (func, delay = 0, ...args) {
      if (typeof func !== 'function')
        throw new TypeError('setTimeout callback must be a function');
      return _setTimeoutFn(function () {
        func.apply(null, args);
      }, normalizeTimerDelay(delay));
    }
  },
  setInterval: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (func, delay = 0, ...args) {
      if (typeof func !== 'function')
        throw new TypeError('setInterval callback must be a function');
      return _setIntervalFn(function () {
        func.apply(null, args);
      }, normalizeTimerDelay(delay));
    }
  },
  setImmediate: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (func, ...args) {
      if (typeof func !== 'function')
        throw new TypeError('setImmediate callback must be a function');
      return _setTimeoutFn(function () {
        func.apply(null, args);
      }, 0);
    }
  },
  clearImmediate: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (id) {
      return _clearTimeoutFn(id);
    }
  },
  console: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: new Console()
  },
});

const _nextTick = Script._nextTick;
Script.nextTick = function (callback, ...args) {
  _nextTick(callback.bind(globalThis, ...args));
};

if ('Fs' in globalThis && 'Dir' in Fs) {
  Fs.Dir.prototype[Symbol.iterator] = function* () {
    while (true) {
      const name = this.readName();
      if (name === null)
        break;
      yield name;
    }
  };
}

if ('Variant' in globalThis) {
  Variant.prototype[Symbol.iterator] = function* () {
    if (!this.isContainer)
      throw new TypeError(`Variant of type '${this.type}' is not a container`);
    const n = this.length;
    for (let i = 0; i < n; i++)
      yield this.getChild(i);
  };
}

if ('Os' in globalThis && Os.Unix && typeof Os.Unix.mmap === 'function') {
  /* Upstream quickjs-ng v0.9.0 ArrayBuffer.prototype.transfer() passes external
   * buffers to realloc() and clears opaque to NULL on same-length transfer. */
  const _mmapBuffers = new WeakSet();
  const _weakSetAdd = WeakSet.prototype.add;
  const _weakSetHas = WeakSet.prototype.has;
  const _ArrayBuffer = ArrayBuffer;
  const _origMmap = Os.Unix.mmap;

  Object.defineProperty(Os.Unix, 'mmap', {
    enumerable: true,
    value: function (path) {
      const ab = _origMmap.call(this, path);
      if (ab instanceof _ArrayBuffer && ab.byteLength > 0)
        _weakSetAdd.call(_mmapBuffers, ab);
      return ab;
    },
  });

  for (const method of ['transfer', 'transferToFixedLength']) {
    const orig = ArrayBuffer.prototype[method];
    if (typeof orig !== 'function')
      continue;
    Object.defineProperty(ArrayBuffer.prototype, method, {
      configurable: true,
      writable: true,
      enumerable: false,
      value: function (...args) {
        if (_weakSetHas.call(_mmapBuffers, this))
          throw new TypeError('cannot transfer an mmap-backed ArrayBuffer');
        return orig.apply(this, args);
      },
    });
  }
}

if ('Process' in globalThis && 'Os' in globalThis &&
    Os.Unix && Os.Unix.InputStream && Os.Unix.OutputStream) {
  const _UnixInputStream = Os.Unix.InputStream;
  const _UnixOutputStream = Os.Unix.OutputStream;
  let _stdinStream = null;
  let _stdoutStream = null;
  let _stderrStream = null;

  Object.defineProperties(Process, {
    getStdin: {
      enumerable: true,
      value: function () {
        if (_stdinStream === null)
          _stdinStream = new _UnixInputStream(0, { autoClose: false });
        return _stdinStream;
      },
    },
    getStdout: {
      enumerable: true,
      value: function () {
        if (_stdoutStream === null)
          _stdoutStream = new _UnixOutputStream(1, { autoClose: false });
        return _stdoutStream;
      },
    },
    getStderr: {
      enumerable: true,
      value: function () {
        if (_stderrStream === null)
          _stderrStream = new _UnixOutputStream(2, { autoClose: false });
        return _stderrStream;
      },
    },
  });
}

if ('SqliteDatabase' in globalThis) {
  const sqliteOpenFlags = Object.assign(Object.create(null), {
    readonly: 1,
    readwrite: 2,
    create: 4,
  });

  Object.defineProperties(SqliteDatabase, {
    open: {
      enumerable: true,
      value: function (file, options = {}) {
        if (typeof file !== 'string' || (options === null || typeof options !== 'object'))
          throw new Error('invalid argument');

        const {
          flags = ['readwrite', 'create'],
        } = options;

        if (!(flags instanceof Array) || flags.length === 0)
          throw new Error('flags must be a non-empty array');

        const flagsValue = flags.reduce((result, name) => {
          const value = sqliteOpenFlags[name];
          if (value === undefined)
            throw new Error(`unknown flag: ${name}`);
          return result | value;
        }, 0);

        if (flagsValue === 3 || flagsValue === 4 || flagsValue === 5 || flagsValue === 7)
          throw new Error(`invalid flags combination: ${flags.join(' | ')}`);

        return SqliteDatabase._open(file, flagsValue);
      }
    }
  });
}
