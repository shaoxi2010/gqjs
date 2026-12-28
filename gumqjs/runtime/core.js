import { AbortController, AbortSignal, createTimeoutError } from './abort.js';
import { Console } from './console.js';

const MAX_TIMER_DELAY = 2147483647;
/* Bitmasks shared with C bindings (file/keyfile create flags, DBus call/own flags). */
const FILE_CREATE_PRIVATE = 1;
const DBUS_CALL_NO_AUTO_START = 1;
const DBUS_CALL_ALLOW_INTERACTIVE_AUTH = 2;
const DBUS_OWN_ALLOW_REPLACEMENT = 1;
const DBUS_OWN_REPLACE = 2;
const DBUS_OWN_DO_NOT_QUEUE = 4;

const _setTimeoutFn = _setTimeout;
const _setIntervalFn = _setInterval;
const _clearTimeoutFn = clearTimeout;
const _createCancellableFn = _createCancellable;

function normalizeTimerDelay(delay) {
  const d = Number(delay);
  if (!Number.isFinite(d) || d <= 0)
    return 0;
  return Math.min(Math.trunc(d), MAX_TIMER_DELAY);
}

function normalizeCancelOptions(options) {
  if (options === undefined || options === null)
    return { signal: undefined, timeout: undefined };
  if (options instanceof AbortSignal)
    return { signal: options, timeout: undefined };
  if (typeof options !== 'object')
    throw new TypeError('options must be an object or AbortSignal');

  const { signal, timeout } = options;
  if (signal !== undefined && signal !== null && !(signal instanceof AbortSignal))
    throw new TypeError('options.signal must be an AbortSignal');

  let normalizedTimeout;
  if (timeout !== undefined && timeout !== null) {
    const ms = Number(timeout);
    if (!Number.isFinite(ms) || ms < 0)
      throw new RangeError('options.timeout must be a non-negative finite number');
    normalizedTimeout = Math.min(Math.trunc(ms), MAX_TIMER_DELAY);
  }

  return {
    signal: signal ?? undefined,
    timeout: normalizedTimeout,
  };
}

function promisifyCancelable(fn, target, options, propName, ...args) {
  let parsed;
  try {
    parsed = normalizeCancelOptions(options);
  } catch (e) {
    return Promise.reject(e);
  }

  const { signal, timeout } = parsed;
  if (signal !== undefined && signal.aborted)
    return Promise.reject(signal.reason);

  return new Promise((resolve, reject) => {
    let cancelHandle = null;
    let aborted = false;
    let abortReason;
    let timerId = 0;
    let onAbort = null;

    const cleanup = () => {
      if (timerId !== 0) {
        _clearTimeoutFn(timerId);
        timerId = 0;
      }
      if (signal !== undefined && onAbort !== null) {
        signal.removeEventListener('abort', onAbort);
        onAbort = null;
      }
    };

    try {
      if (signal !== undefined || timeout !== undefined) {
        cancelHandle = _createCancellableFn();
        const triggerCancel = reason => {
          if (aborted)
            return;
          aborted = true;
          abortReason = reason;
          cancelHandle.cancel();
        };

        if (signal !== undefined) {
          onAbort = () => triggerCancel(signal.reason);
          signal.addEventListener('abort', onAbort, { once: true });
        }
        if (timeout !== undefined) {
          timerId = _setTimeoutFn(() => {
            timerId = 0;
            triggerCancel(createTimeoutError());
          }, timeout, true);
        }
      }

      const done = (error, value) => {
        cleanup();
        if (error === null) {
          resolve(value);
        } else if (aborted) {
          if (propName !== null && abortReason !== null && typeof abortReason === 'object') {
            try { abortReason[propName] = value; } catch {}
          }
          reject(abortReason);
        } else {
          if (propName !== null) {
            try { error[propName] = value; } catch {}
          }
          reject(error);
        }
      };

      if (cancelHandle !== null)
        fn.call(target, ...args, done, cancelHandle);
      else
        fn.call(target, ...args, done);
    } catch (err) {
      cleanup();
      reject(err);
    }
  });
}

function promisify(fn, target, ...args) {
  return promisifyCancelable(fn, target, null, null, ...args);
}

function isPlainOptions(options) {
  return options !== null && options !== undefined &&
      typeof options === 'object' && !(options instanceof AbortSignal);
}

function parseEncodingFlag(encoding) {
  if (typeof encoding !== 'string')
    throw new TypeError('encoding must be a string');
  const enc = encoding.toLowerCase();
  if (enc === 'utf8' || enc === 'utf-8')
    return true;
  if (enc === 'binary')
    return false;
  throw new TypeError(`unsupported encoding '${encoding}' (expected 'utf8' or 'binary')`);
}

function parseWriteOptions(options) {
  let makeBackup = false;
  let createFlags = 0;
  if (isPlainOptions(options)) {
    if (options.makeBackup)
      makeBackup = true;
    if (options.private)
      createFlags |= FILE_CREATE_PRIVATE;
  }
  return { makeBackup, createFlags };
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
  sleep: {
    enumerable: true,
    writable: true,
    configurable: true,
    value: function (ms, options) {
      const delay = Number(ms);
      if (!Number.isFinite(delay) || delay < 0)
        throw new RangeError('sleep duration must be a non-negative finite number');

      const { signal, timeout } = normalizeCancelOptions(options);
      if (signal !== undefined && signal.aborted)
        return Promise.reject(signal.reason);

      return new Promise((resolve, reject) => {
        let onAbort = null;
        let timeoutId = 0;
        const cleanup = () => {
          if (timeoutId !== 0) {
            _clearTimeoutFn(timeoutId);
            timeoutId = 0;
          }
          if (signal !== undefined && onAbort !== null) {
            signal.removeEventListener('abort', onAbort);
            onAbort = null;
          }
        };

        const timerId = _setTimeoutFn(() => {
          cleanup();
          resolve();
        }, Math.min(Math.trunc(delay), MAX_TIMER_DELAY));

        const fail = reason => {
          _clearTimeoutFn(timerId);
          cleanup();
          reject(reason);
        };

        if (signal !== undefined) {
          onAbort = () => fail(signal.reason);
          signal.addEventListener('abort', onAbort, { once: true });
        }
        if (timeout !== undefined) {
          timeoutId = _setTimeoutFn(() => {
            timeoutId = 0;
            fail(createTimeoutError());
          }, timeout, true);
        }
      });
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

if ('File' in globalThis) {
  Object.defineProperties(File, {
    readContents: {
      enumerable: true,
      value: function (path, options = null) {
        let asText = false;
        let cancelOpts = options;
        try {
          if (typeof options === 'string') {
            asText = parseEncodingFlag(options);
            cancelOpts = null;
          } else if (isPlainOptions(options) &&
              options.encoding !== undefined && options.encoding !== null) {
            asText = parseEncodingFlag(options.encoding);
          }
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(File._readContents, File, cancelOpts, null, path, asText);
      },
    },
    replaceContents: {
      enumerable: true,
      value: function (path, data, options = null) {
        let parsed;
        try {
          parsed = parseWriteOptions(options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(File._replaceContents, File, options, null,
          path, data, parsed.makeBackup, parsed.createFlags);
      },
    },
    openRead: {
      enumerable: true,
      value: function (path, options = null) {
        return promisifyCancelable(File._openRead, File, options, null, path);
      },
    },
    openWrite: {
      enumerable: true,
      value: function (path, options = null) {
        let parsed;
        let append;
        try {
          parsed = parseWriteOptions(options);
          append = isPlainOptions(options) && Boolean(options.append);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(File._openWrite, File, options, null,
          path, append, parsed.makeBackup, parsed.createFlags);
      },
    },
  });
}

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
  const _origMmap = Os.Unix.mmap;

  Object.defineProperty(Os.Unix, 'mmap', {
    enumerable: true,
    value: function (path) {
      const ab = _origMmap.call(this, path);
      if (ab instanceof ArrayBuffer && ab.byteLength > 0)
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

if ('KeyFile' in globalThis) {
  const _keyFileSave = KeyFile.prototype._save;
  KeyFile.prototype.save = function (path, options = null) {
    let parsed;
    try {
      parsed = parseWriteOptions(options);
    } catch (e) {
      return Promise.reject(e);
    }
    return promisifyCancelable(_keyFileSave, this, options, null,
      path, parsed.makeBackup, parsed.createFlags);
  };
}

if ('Subprocess' in globalThis) {
  Object.defineProperty(Subprocess, 'exec', {
    enumerable: true,
    value: function (argv, options = null) {
      return promisifyCancelable(Subprocess._exec, Subprocess, options, null, argv, options);
    },
  });

  const _subprocessWait = Subprocess.prototype._wait;
  Subprocess.prototype.wait = function (options) {
    return promisifyCancelable(_subprocessWait, this, options, null);
  };
}

if ('DBus' in globalThis) {
  Object.defineProperties(DBus, {
    session: {
      enumerable: true,
      value: function (options) {
        return promisifyCancelable(DBus._get, DBus, options, null, 'session');
      },
    },
    system: {
      enumerable: true,
      value: function (options) {
        return promisifyCancelable(DBus._get, DBus, options, null, 'system');
      },
    },
  });
}

if ('DBusConnection' in globalThis) {
  const _dbusCall = DBusConnection.prototype._call;
  DBusConnection.prototype.call = function (busName, path, iface, method, sig = null, args = null, options = null) {
    let callFlags = 0;
    if (isPlainOptions(options)) {
      if (options.noAutoStart)
        callFlags |= DBUS_CALL_NO_AUTO_START;
      if (options.allowInteractiveAuthorization)
        callFlags |= DBUS_CALL_ALLOW_INTERACTIVE_AUTH;
    }
    return promisifyCancelable(_dbusCall, this, options, null, busName, path, iface, method, sig, args, callFlags);
  };

  const _dbusOwnName = DBusConnection.prototype._ownName;
  DBusConnection.prototype.ownName = function (name, options = null) {
    let flags = 0;
    let onLost = null;
    if (options !== null && options !== undefined) {
      if (typeof options !== 'object')
        return Promise.reject(new TypeError('options must be an object'));
      if (options.allowReplacement)
        flags |= DBUS_OWN_ALLOW_REPLACEMENT;
      if (options.replace)
        flags |= DBUS_OWN_REPLACE;
      if (options.doNotQueue)
        flags |= DBUS_OWN_DO_NOT_QUEUE;
      if (options.onLost !== undefined && options.onLost !== null) {
        if (typeof options.onLost !== 'function')
          return Promise.reject(new TypeError('options.onLost must be a function'));
        onLost = options.onLost;
      }
    }
    return promisify(_dbusOwnName, this, name, flags, onLost);
  };
}

if ('IOStream' in globalThis) {
  const _closeIOStream = IOStream.prototype._close;
  IOStream.prototype.close = function () {
    return promisify(_closeIOStream, this);
  };
}

if ('InputStream' in globalThis) {
  const _closeInput = InputStream.prototype._close;
  InputStream.prototype.close = function () {
    return promisify(_closeInput, this);
  };

  const _readInput = InputStream.prototype._read;
  InputStream.prototype.read = function (size, options) {
    return promisifyCancelable(_readInput, this, options, null, size);
  };

  const _readAllInput = InputStream.prototype._readAll;
  InputStream.prototype.readAll = function (size, options) {
    return promisifyCancelable(_readAllInput, this, options, 'partialData', size);
  };
}

if ('OutputStream' in globalThis) {
  const _closeOutput = OutputStream.prototype._close;
  OutputStream.prototype.close = function () {
    return promisify(_closeOutput, this);
  };

  const _writeOutput = OutputStream.prototype._write;
  OutputStream.prototype.write = function (data, options) {
    return promisifyCancelable(_writeOutput, this, options, null, data);
  };

  const _writeAllOutput = OutputStream.prototype._writeAll;
  OutputStream.prototype.writeAll = function (data, options) {
    return promisifyCancelable(_writeAllOutput, this, options, 'partialSize', data);
  };
}

if ('SocketListener' in globalThis) {
  const _closeListener = SocketListener.prototype._close;
  SocketListener.prototype.close = function () {
    const listener = this;
    return new Promise(resolve => {
      _closeListener.call(listener, resolve);
    });
  };

  const _acceptListener = SocketListener.prototype._accept;
  SocketListener.prototype.accept = function (options) {
    return promisifyCancelable(_acceptListener, this, options, null);
  };
}

if ('SocketConnection' in globalThis) {
  const _setNoDelay = SocketConnection.prototype._setNoDelay;
  SocketConnection.prototype.setNoDelay = function (noDelay = true) {
    return promisify(_setNoDelay, this, noDelay);
  };
}

if ('DatagramSocket' in globalThis) {
  const _closeDatagram = DatagramSocket.prototype._close;
  DatagramSocket.prototype.close = function () {
    const sock = this;
    return new Promise(resolve => {
      _closeDatagram.call(sock, resolve);
    });
  };

  const _sendDatagram = DatagramSocket.prototype._send;
  DatagramSocket.prototype.send = function (data, targetOrHost, portOrOptions, maybeOptions) {
    let host = null;
    let port = 0;
    let type = null;
    let path = null;
    let options = null;

    if (targetOrHost !== null && typeof targetOrHost === 'object') {
      ({ host = null, port = 0, type = null, path = null } = targetOrHost);
      options = portOrOptions ?? null;
    } else {
      host = targetOrHost ?? null;
      port = portOrOptions ?? 0;
      options = maybeOptions ?? null;
    }

    return promisifyCancelable(_sendDatagram, this, options, null, data, host, port, type, path);
  };

  const _receiveDatagram = DatagramSocket.prototype._receive;
  DatagramSocket.prototype.receive = function (maxSize = 65536, options = null) {
    return promisifyCancelable(_receiveDatagram, this, options, null, maxSize);
  };
}

if ('Socket' in globalThis) {
  Object.defineProperties(Socket, {
    listen: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let family, host, port, backlog, tls;
        try {
          if ((options.path !== undefined && options.path !== null) ||
              (options.type !== undefined && options.type !== null))
            return Promise.reject(new Error('use Os.Unix.Socket for unix domain sockets'));
          ({
            family = null,
            host = null,
            port = 0,
            backlog = 10,
            tls = null,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(Socket._listen, Socket, options, null,
          family, host, port, backlog, tls);
      },
    },
    connect: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let family, host, port, tls, keepAlive;
        try {
          if ((options.path !== undefined && options.path !== null) ||
              (options.type !== undefined && options.type !== null))
            return Promise.reject(new Error('use Os.Unix.Socket for unix domain sockets'));
          ({
            family = null,
            host = 'localhost',
            port = 0,
            tls = false,
            keepAlive = false,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(Socket._connect, Socket, options, null,
          family, host, port, tls, keepAlive);
      },
    },
    bind: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let family, host, port, reuseAddress, broadcast, multicastLoopback, multicastTtl;
        try {
          if ((options.path !== undefined && options.path !== null) ||
              (options.type !== undefined && options.type !== null))
            return Promise.reject(new Error('use Os.Unix.Socket for unix domain sockets'));
          ({
            family = null,
            host = null,
            port = 0,
            reuseAddress = true,
            broadcast = false,
            multicastLoopback = true,
            multicastTtl = 1,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(Socket._bind, Socket, options, null,
          family, host, port,
          reuseAddress, broadcast, multicastLoopback, multicastTtl);
      },
    },
    resolve: {
      enumerable: true,
      value: function (host, options = null) {
        let family = null;
        try {
          if (isPlainOptions(options) && options.family !== undefined)
            family = options.family;
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(Socket._resolve, Socket, options, null, host, family);
      },
    },
    reverseResolve: {
      enumerable: true,
      value: function (ip, options = null) {
        return promisifyCancelable(Socket._reverseResolve, Socket, options, null, ip);
      },
    },
  });
}

if ('Os' in globalThis && Os.Unix && Os.Unix.Socket) {
  const unixSock = Os.Unix.Socket;
  Object.defineProperties(unixSock, {
    listen: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let type, path, backlog, tls;
        try {
          ({
            type = null,
            path = null,
            backlog = 10,
            tls = null,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(unixSock._listen, unixSock, options, null,
          type, path, backlog, tls);
      },
    },
    connect: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let type, path, tls;
        try {
          ({
            type = null,
            path = null,
            tls = false,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(unixSock._connect, unixSock, options, null,
          type, path, tls);
      },
    },
    bind: {
      enumerable: true,
      value: function (options = {}) {
        if (options === null || typeof options !== 'object')
          return Promise.reject(new TypeError('options must be an object'));
        let type, path, reuseAddress;
        try {
          ({
            type = null,
            path = null,
            reuseAddress = true,
          } = options);
        } catch (e) {
          return Promise.reject(e);
        }
        return promisifyCancelable(unixSock._bind, unixSock, options, null,
          type, path, reuseAddress);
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
