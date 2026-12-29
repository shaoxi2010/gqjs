import './core.js';
import './error-handler.js';

const _loadModule = Script._load;
const _untrackModule = Script._untrackModule;
delete Script._load;
delete Script._untrackModule;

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

for (const internalKey of [
  '_setTimeout',
  '_setInterval',
  '_setTimerKeepAlive',
  '_emitLog',
  '_emitError',
  '_setUnhandledExceptionCallback',
]) {
  delete globalThis[internalKey];
}
