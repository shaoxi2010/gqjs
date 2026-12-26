import { Cli } from './cli.js';
import { Console } from './console.js';
import { hexdump } from './hexdump.js';

function promisify(fn, target, ...args) {
  return new Promise((resolve, reject) => {
    fn.call(target, ...args, (error, value) => {
      if (error === null)
        resolve(value);
      else
        reject(error);
    });
  });
}

function promisifyPartial(fn, target, propName, ...args) {
  return new Promise((resolve, reject) => {
    fn.call(target, ...args, (error, value) => {
      if (error === null) {
        resolve(value);
      } else {
        error[propName] = value;
        reject(error);
      }
    });
  });
}

Object.defineProperties(globalThis, {
  setTimeout: {
    enumerable: true,
    value: function (func, delay = 0, ...args) {
      return _setTimeout(function () {
        func.apply(null, args);
      }, delay);
    }
  },
  setInterval: {
    enumerable: true,
    value: function (func, delay, ...args) {
      return _setInterval(function () {
        func.apply(null, args);
      }, delay);
    }
  },
  setImmediate: {
    enumerable: true,
    value: function (func, ...args) {
      return setTimeout(func, 0, ...args);
    }
  },
  clearImmediate: {
    enumerable: true,
    value: function (id) {
      return clearTimeout(id);
    }
  },
  sleep: {
    enumerable: true,
    value: function (ms) {
      const delay = Number(ms);
      if (!Number.isFinite(delay) || delay < 0)
        throw new RangeError('sleep duration must be a non-negative finite number');
      return new Promise(resolve => {
        setTimeout(resolve, delay);
      });
    }
  },
  Cli: {
    enumerable: true,
    value: Cli,
  },
  int64: {
    enumerable: true,
    value: function (value) {
      return new Int64(value);
    }
  },
  uint64: {
    enumerable: true,
    value: function (value) {
      return new UInt64(value);
    }
  },
  ptr: {
    enumerable: true,
    value: function (str) {
      return new NativePointer(str);
    }
  },
  NULL: {
    enumerable: true,
    value: new NativePointer('0')
  },
  console: {
    enumerable: true,
    value: new Console()
  },
  hexdump: {
    enumerable: true,
    value: hexdump
  },
});

[
  Int64,
  UInt64,
  NativePointer
].forEach(klass => {
  klass.prototype.equals = numberWrapperEquals;
});

function numberWrapperEquals(rhs) {
  return this.compare(rhs) === 0;
}

const _nextTick = Script._nextTick;
Script.nextTick = function (callback, ...args) {
  _nextTick(callback.bind(globalThis, ...args));
};

Object.defineProperties(Memory, {
  dup: {
    enumerable: true,
    value: function (mem, size) {
      const result = Memory.alloc(size);
      Memory.copy(result, mem, size);
      return result;
    }
  },
});

Object.defineProperties(Module, {
  getGlobalExportByName: {
    enumerable: true,
    value(symbolName) {
      const address = Module.findGlobalExportByName(symbolName);
      if (address === null)
        throw new Error(`unable to find global export '${symbolName}'`);
      return address;
    }
  },
});

Object.defineProperties(Module.prototype, {
  getExportByName: {
    enumerable: true,
    value(symbolName) {
      const address = this.findExportByName(symbolName);
      if (address === null)
        throw new Error(`${this.path}: unable to find export '${symbolName}'`);
      return address;
    }
  },
  toJSON: {
    enumerable: true,
    value() {
      const { name, path } = this;
      return { name, path };
    }
  },
});

Object.defineProperty(File, 'replaceContents', {
  enumerable: true,
  value: function (path, data) {
    return promisify(File._replaceContents, File, path, data);
  },
});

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

if ('Process' in globalThis && 'UnixInputStream' in globalThis && 'UnixOutputStream' in globalThis) {
  let _stdinStream = null;
  let _stdoutStream = null;
  let _stderrStream = null;

  Object.defineProperties(Process, {
    getStdin: {
      enumerable: true,
      value: function () {
        if (_stdinStream === null)
          _stdinStream = new UnixInputStream(0, { autoClose: false });
        return _stdinStream;
      },
    },
    getStdout: {
      enumerable: true,
      value: function () {
        if (_stdoutStream === null)
          _stdoutStream = new UnixOutputStream(1, { autoClose: false });
        return _stdoutStream;
      },
    },
    getStderr: {
      enumerable: true,
      value: function () {
        if (_stderrStream === null)
          _stderrStream = new UnixOutputStream(2, { autoClose: false });
        return _stderrStream;
      },
    },
  });
}

const _keyFileSave = KeyFile.prototype._save;
KeyFile.prototype.save = function (path) {
  return promisify(_keyFileSave, this, path);
};

Object.defineProperty(Subprocess, 'exec', {
  enumerable: true,
  value: function (argv, options = null) {
    return promisify(Subprocess._exec, Subprocess, argv, options);
  },
});

const _subprocessWait = Subprocess.prototype._wait;
Subprocess.prototype.wait = function () {
  return promisify(_subprocessWait, this);
};

Object.defineProperties(DBus, {
  session: {
    enumerable: true,
    value: function () {
      return promisify(DBus._get, DBus, 'session');
    },
  },
  system: {
    enumerable: true,
    value: function () {
      return promisify(DBus._get, DBus, 'system');
    },
  },
});

const _dbusCall = DBusConnection.prototype._call;
DBusConnection.prototype.call = function (busName, path, iface, method, sig = null, args = null) {
  return promisify(_dbusCall, this, busName, path, iface, method, sig, args);
};

const _dbusOwnName = DBusConnection.prototype._ownName;
DBusConnection.prototype.ownName = function (name) {
  return promisify(_dbusOwnName, this, name);
};

const _closeIOStream = IOStream.prototype._close;
IOStream.prototype.close = function () {
  return promisify(_closeIOStream, this);
};

const _closeInput = InputStream.prototype._close;
InputStream.prototype.close = function () {
  return promisify(_closeInput, this);
};

const _readInput = InputStream.prototype._read;
InputStream.prototype.read = function (size) {
  return promisify(_readInput, this, size);
};

const _readAllInput = InputStream.prototype._readAll;
InputStream.prototype.readAll = function (size) {
  return promisifyPartial(_readAllInput, this, 'partialData', size);
};

const _closeOutput = OutputStream.prototype._close;
OutputStream.prototype.close = function () {
  return promisify(_closeOutput, this);
};

const _writeOutput = OutputStream.prototype._write;
OutputStream.prototype.write = function (data) {
  return promisify(_writeOutput, this, data);
};

const _writeAllOutput = OutputStream.prototype._writeAll;
OutputStream.prototype.writeAll = function (data) {
  return promisifyPartial(_writeAllOutput, this, 'partialSize', data);
};

const _writeMemoryRegion = OutputStream.prototype._writeMemoryRegion;
OutputStream.prototype.writeMemoryRegion = function (address, length) {
  return promisifyPartial(_writeMemoryRegion, this, 'partialSize', address, length);
};

const _closeListener = SocketListener.prototype._close;
SocketListener.prototype.close = function () {
  const listener = this;
  return new Promise(resolve => {
    _closeListener.call(listener, resolve);
  });
};

const _acceptListener = SocketListener.prototype._accept;
SocketListener.prototype.accept = function () {
  return promisify(_acceptListener, this);
};

const _setNoDelay = SocketConnection.prototype._setNoDelay;
SocketConnection.prototype.setNoDelay = function (noDelay = true) {
  return promisify(_setNoDelay, this, noDelay);
};

Object.defineProperties(Socket, {
  listen: {
    enumerable: true,
    value: function (options = {}) {
      const {
        family = null,
        host = null,
        port = 0,
        type = null,
        path = null,
        backlog = 10,
      } = options;
      return promisify(Socket._listen, Socket, family, host, port, type, path, backlog);
    },
  },
  connect: {
    enumerable: true,
    value: function (options = {}) {
      const {
        family = null,
        host = 'localhost',
        port = 0,
        type = null,
        path = null,
        tls = false,
      } = options;
      return promisify(Socket._connect, Socket, family, host, port, type, path, tls);
    },
  },
});

SourceMap.prototype.resolve = function (generatedPosition) {
  const generatedColumn = generatedPosition.column;
  const position = (generatedColumn !== undefined)
      ? this._resolve(generatedPosition.line, generatedColumn)
      : this._resolve(generatedPosition.line);
  if (position === null)
    return null;

  const [source, line, column, name] = position;
  return { source, line, column, name };
};

if ('SqliteDatabase' in globalThis) {
  const sqliteOpenFlags = {
    readonly: 1,
    readwrite: 2,
    create: 4,
  };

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
