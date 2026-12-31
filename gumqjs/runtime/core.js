(function (prim) {
  'use strict';

  const {
    AbortController,
    AbortSignal,
    Console,
    setTimeout: _setTimeoutFn,
    setInterval: _setIntervalFn,
    clearTimer: _clearTimeoutFn,
    loadModule: _loadModule,
    untrackModule: _untrackModule,
  } = prim;

  const MAX_TIMER_DELAY = 2147483647;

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
        func.apply(globalThis, args);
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
        func.apply(globalThis, args);
      }, Math.max(1, normalizeTimerDelay(delay)));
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
        func.apply(globalThis, args);
      }, 0);
    }
  },
  clearImmediate: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (id) {
      _clearTimeoutFn(id);
    }
  },
  console: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: new Console()
  },
});

Script.load = (name, source) => {
  return new Promise((resolve, reject) => {
    _loadModule(name, source, async (evalResult, namespace) => {
      try {
        await evalResult;
        resolve(namespace);
      } catch (e) {
        _untrackModule(name);
        reject(e);
      }
    });
  });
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

if ('Process' in globalThis && typeof Process.getenv === 'function') {
  const _getenv = Process.getenv.bind(Process);
  const _setenv = Process.setenv.bind(Process);
  const _unsetenv = Process.unsetenv.bind(Process);
  const _listenv = Process.listenv.bind(Process);
  const _isValidEnvKey = prop =>
    typeof prop === 'string' && prop.length > 0 &&
    !prop.includes('=') && !prop.includes('\0');
  const _envTarget = Object.create(null);
  const _envProxy = new Proxy(_envTarget, {
    get(_t, prop) {
      if (!_isValidEnvKey(prop))
        return undefined;
      const v = _getenv(prop);
      return v === null ? undefined : v;
    },
    set(_t, prop, value) {
      if (typeof prop !== 'string')
        return false;
      _setenv(prop, String(value), true);
      return true;
    },
    deleteProperty(_t, prop) {
      if (_isValidEnvKey(prop))
        _unsetenv(prop);
      return true;
    },
    has(_t, prop) {
      if (!_isValidEnvKey(prop))
        return false;
      return _getenv(prop) !== null;
    },
    ownKeys() {
      return _listenv();
    },
    getOwnPropertyDescriptor(_t, prop) {
      if (!_isValidEnvKey(prop))
        return undefined;
      const v = _getenv(prop);
      if (v === null)
        return undefined;
      return { value: v, writable: true, enumerable: true, configurable: true };
    },
    defineProperty(_t, prop, desc) {
      if (typeof prop !== 'string' || desc === null || typeof desc !== 'object')
        return false;
      if ('get' in desc || 'set' in desc || !('value' in desc))
        return false;
      if (desc.configurable === false || desc.enumerable === false || desc.writable === false)
        return false;
      _setenv(prop, String(desc.value), true);
      return true;
    },
    preventExtensions() {
      return false;
    },
  });
  Object.defineProperty(Process, 'env', {
    enumerable: true,
    configurable: false,
    writable: false,
    value: _envProxy,
  });
}

if ('Process' in globalThis && 'Os' in globalThis &&
    Os.Unix && Os.Unix.InputStream && Os.Unix.OutputStream) {
  const _UnixInputStream = Os.Unix.InputStream;
  const _UnixOutputStream = Os.Unix.OutputStream;
  let _stdinStream = null;
  let _stdoutStream = null;
  let _stderrStream = null;

  function makeResettableStdStream(Ctor, fd, onClose) {
    const s = new Ctor(fd, { autoClose: false });
    const origClose = s.close;
    Object.defineProperty(s, 'close', {
      configurable: true,
      writable: true,
      value: function (...args) {
        onClose();
        return origClose.apply(this, args);
      },
    });
    return s;
  }

  Object.defineProperties(Process, {
    getStdin: {
      enumerable: true,
      value: function () {
        if (_stdinStream === null)
          _stdinStream = makeResettableStdStream(_UnixInputStream, 0, () => { _stdinStream = null; });
        return _stdinStream;
      },
    },
    getStdout: {
      enumerable: true,
      value: function () {
        if (_stdoutStream === null)
          _stdoutStream = makeResettableStdStream(_UnixOutputStream, 1, () => { _stdoutStream = null; });
        return _stdoutStream;
      },
    },
    getStderr: {
      enumerable: true,
      value: function () {
        if (_stderrStream === null)
          _stderrStream = makeResettableStdStream(_UnixOutputStream, 2, () => { _stderrStream = null; });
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
          busyTimeout,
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

        const db = SqliteDatabase._open(file, flagsValue);
        if (busyTimeout !== undefined) {
          try {
            db.busyTimeout(busyTimeout);
          } catch (err) {
            db.close();
            throw err;
          }
        }
        return db;
      }
    }
  });
}
});
