const kInternal = Symbol('internal');
const kAbort = Symbol('abort');
const kMarkAbort = Symbol('markAbort');
const kGetCancellable = Symbol('getCancellable');
const kDispose = Symbol('dispose');
const kAdjustKeepAlive = Symbol('adjustKeepAlive');
const kAddDependent = Symbol('addDependent');
const kRemoveDependent = Symbol('removeDependent');
const kPinDependent = Symbol('pinDependent');
const kUnpinDependent = Symbol('unpinDependent');
const kOnAbortSlot = Symbol('onabort');

const _setTimeoutFn = _setTimeout;
const _clearTimeoutFn = clearTimeout;
const _setTimerKeepAliveFn = _setTimerKeepAlive;
const _createCancellableFn = _createCancellable;

function reportListenerError(err) {
  _setTimeoutFn(() => {
    throw err;
  }, 0, true);
}

export function createAbortError(message = 'This operation was aborted') {
  const err = new Error(message);
  err.name = 'AbortError';
  err.code = 'ABORT_ERR';
  return err;
}

export function createTimeoutError(message = 'The operation timed out') {
  const err = new Error(message);
  err.name = 'TimeoutError';
  err.code = 'TIMEOUT_ERR';
  return err;
}

export class AbortSignal {
  #aborted = false;
  #reason = undefined;
  #onabort = null;
  #listeners = null;
  #timerId = 0;
  #externalKeepAlive = 0;
  #keepAliveActive = false;
  #dependents = null;
  #dependentsPruneAt = 16;
  #strongDependents = null;
  #sources = null;
  #sourceRefs = null;
  #cancellable = null;
  #ownedTimeout = null;

  constructor(token) {
    if (token !== kInternal)
      throw new TypeError('Illegal constructor');
  }

  get aborted() { return this.#aborted; }
  get reason() { return this.#reason; }

  get onabort() { return this.#onabort; }
  set onabort(fn) {
    const next = (typeof fn === 'function') ? fn : null;
    const prev = this.#onabort;
    this.#onabort = next;
    if (next !== null && prev === null && !this.#aborted) {
      if (this.#listeners === null)
        this.#listeners = new Map();
      this.#listeners.set(kOnAbortSlot, null);
    } else if (next === null && prev !== null && this.#listeners !== null) {
      this.#listeners.delete(kOnAbortSlot);
    }
    this.#syncKeepAlive();
  }

  throwIfAborted() {
    if (this.#aborted)
      throw this.#reason;
  }

  addEventListener(type, callback, options) {
    if (type !== 'abort' || callback === null || callback === undefined)
      return;
    if (typeof callback !== 'function' && typeof callback !== 'object')
      throw new TypeError('AbortSignal listener must be a function or EventListener object');
    if (this.#aborted)
      return;

    let optSignal = null;
    if (options !== null && typeof options === 'object' && options.signal !== undefined) {
      if (!(options.signal instanceof AbortSignal))
        throw new TypeError('addEventListener options.signal must be an AbortSignal');
      if (options.signal.aborted)
        return;
      optSignal = options.signal;
    }

    if (this.#listeners === null)
      this.#listeners = new Map();
    if (!this.#listeners.has(callback)) {
      let cleanup = null;
      if (optSignal !== null) {
        const remover = () => {
          this.removeEventListener('abort', callback);
        };
        optSignal.addEventListener('abort', remover);
        cleanup = () => optSignal.removeEventListener('abort', remover);
      }
      this.#listeners.set(callback, cleanup);
      this.#syncKeepAlive();
    }
  }

  removeEventListener(type, callback) {
    if (type !== 'abort' || this.#listeners === null)
      return;
    if (this.#listeners.has(callback)) {
      const cleanup = this.#listeners.get(callback);
      this.#listeners.delete(callback);
      if (cleanup !== null)
        cleanup();
      this.#syncKeepAlive();
    }
  }

  [kAdjustKeepAlive](delta) {
    if (this.#aborted)
      return;
    this.#externalKeepAlive = Math.max(0, this.#externalKeepAlive + delta);
    this.#syncKeepAlive();
  }

  #syncKeepAlive() {
    const listenerCount = (this.#listeners !== null ? this.#listeners.size : 0);
    const need = !this.#aborted && (listenerCount + this.#externalKeepAlive) > 0;
    if (need === this.#keepAliveActive)
      return;
    this.#keepAliveActive = need;

    if (this.#timerId !== 0)
      _setTimerKeepAliveFn(this.#timerId, need);

    if (this.#sources !== null) {
      const step = need ? 1 : -1;
      for (let i = 0; i < this.#sources.length; i++) {
        this.#sources[i][kAdjustKeepAlive](step);
        if (need)
          this.#sources[i][kPinDependent](this);
        else
          this.#sources[i][kUnpinDependent](this);
      }
    }
  }

  [kAddDependent](child) {
    if (this.#dependents === null)
      this.#dependents = new Set();
    if (this.#dependents.size >= this.#dependentsPruneAt) {
      for (const ref of this.#dependents) {
        if (ref.deref() === undefined)
          this.#dependents.delete(ref);
      }
      this.#dependentsPruneAt = Math.max(16, this.#dependents.size * 2);
    }
    const ref = new WeakRef(child);
    this.#dependents.add(ref);
    return ref;
  }

  [kRemoveDependent](ref) {
    if (this.#dependents !== null)
      this.#dependents.delete(ref);
  }

  [kPinDependent](child) {
    if (this.#aborted)
      return;
    if (this.#strongDependents === null)
      this.#strongDependents = new Set();
    this.#strongDependents.add(child);
  }

  [kUnpinDependent](child) {
    if (this.#strongDependents !== null)
      this.#strongDependents.delete(child);
  }

  [kGetCancellable]() {
    if (this.#cancellable === null) {
      this.#cancellable = _createCancellableFn();
      if (this.#aborted)
        this.#cancellable.cancel();
    }
    return this.#cancellable;
  }

  /* Release internal timeout timer & upstream links for { timeout } sugar signals. */
  [kDispose]() {
    if (this.#ownedTimeout !== null) {
      this.#ownedTimeout[kDispose]();
      this.#ownedTimeout = null;
    }
    if (this.#timerId !== 0) {
      _clearTimeoutFn(this.#timerId);
      this.#timerId = 0;
    }
    if (this.#sources !== null) {
      for (let i = 0; i < this.#sources.length; i++) {
        if (this.#keepAliveActive) {
          this.#sources[i][kAdjustKeepAlive](-1);
          this.#sources[i][kUnpinDependent](this);
        }
        if (this.#sourceRefs !== null)
          this.#sources[i][kRemoveDependent](this.#sourceRefs[i]);
      }
      this.#sources = null;
      this.#sourceRefs = null;
    }
    this.#keepAliveActive = false;
    this.#externalKeepAlive = 0;
    if (this.#listeners !== null) {
      for (const cleanup of this.#listeners.values()) {
        if (cleanup !== null)
          cleanup();
      }
      this.#listeners = null;
    }
    this.#onabort = null;
  }

  /* Phase 1: recursively mark aborted, stop timers, and broadcast GCancellable
   * across this signal and all live dependents before invoking any JS listener. */
  [kMarkAbort](reason, toDispatch) {
    if (this.#aborted)
      return;

    this.#aborted = true;
    this.#reason = reason;

    if (this.#ownedTimeout !== null) {
      this.#ownedTimeout[kDispose]();
      this.#ownedTimeout = null;
    }

    if (this.#timerId !== 0) {
      _clearTimeoutFn(this.#timerId);
      this.#timerId = 0;
    }

    if (this.#sources !== null) {
      for (let i = 0; i < this.#sources.length; i++) {
        if (this.#keepAliveActive) {
          this.#sources[i][kAdjustKeepAlive](-1);
          this.#sources[i][kUnpinDependent](this);
        }
        if (this.#sourceRefs !== null)
          this.#sources[i][kRemoveDependent](this.#sourceRefs[i]);
      }
    }
    this.#keepAliveActive = false;
    this.#externalKeepAlive = 0;
    this.#sources = null;
    this.#sourceRefs = null;
    const strongDeps = this.#strongDependents;
    this.#strongDependents = null;

    if (this.#cancellable !== null)
      this.#cancellable.cancel();

    toDispatch.push(this);

    if (this.#dependents !== null) {
      const deps = this.#dependents;
      this.#dependents = null;
      for (const ref of deps) {
        const child = ref.deref();
        if (child !== undefined)
          child[kMarkAbort](reason, toDispatch);
      }
    }
    (void strongDeps);
  }

  #dispatchAbortListeners() {
    const event = { type: 'abort', target: this };
    const entries = this.#listeners !== null ? Array.from(this.#listeners.entries()) : null;

    if (entries !== null) {
      for (let i = 0; i < entries.length; i++) {
        const [key, cleanup] = entries[i];
        if (this.#listeners === null || !this.#listeners.has(key))
          continue;
        this.#listeners.delete(key);
        if (cleanup !== null)
          cleanup();
        try {
          if (key === kOnAbortSlot) {
            const onabort = this.#onabort;
            if (typeof onabort === 'function')
              onabort.call(this, event);
          } else if (typeof key === 'function') {
            key.call(this, event);
          } else if (typeof key.handleEvent === 'function') {
            key.handleEvent(event);
          }
        } catch (err) {
          reportListenerError(err);
        }
      }
    }
    this.#listeners = null;
  }

  [kAbort](reason) {
    if (this.#aborted)
      return;
    const resolved = (reason !== undefined) ? reason : createAbortError();
    const toDispatch = [];
    this[kMarkAbort](resolved, toDispatch);
    for (let i = 0; i < toDispatch.length; i++)
      toDispatch[i].#dispatchAbortListeners();
  }

  static abort(reason) {
    const sig = new AbortSignal(kInternal);
    sig[kAbort](reason);
    return sig;
  }

  static timeout(milliseconds) {
    const ms = Number(milliseconds);
    if (!Number.isFinite(ms) || ms < 0)
      throw new TypeError('AbortSignal.timeout() requires a non-negative finite number');
    const delay = Math.min(Math.trunc(ms), 2147483647);
    const sig = new AbortSignal(kInternal);
    sig.#timerId = _setTimeoutFn(() => {
      sig.#timerId = 0;
      sig[kAbort](createTimeoutError());
    }, delay, false);
    return sig;
  }

  static any(signals) {
    if (signals === null || signals === undefined || typeof signals[Symbol.iterator] !== 'function')
      throw new TypeError('AbortSignal.any() requires an iterable of AbortSignal objects');

    const sources = [];
    for (const item of signals) {
      if (!(item instanceof AbortSignal))
        throw new TypeError('AbortSignal.any() elements must be AbortSignal instances');
      sources.push(item);
    }

    const composite = new AbortSignal(kInternal);
    for (let i = 0; i < sources.length; i++) {
      if (sources[i].aborted) {
        composite[kAbort](sources[i].reason);
        return composite;
      }
    }

    const unique = Array.from(new Set(sources));
    composite.#sources = unique;
    composite.#sourceRefs = new Array(unique.length);
    for (let i = 0; i < unique.length; i++)
      composite.#sourceRefs[i] = unique[i][kAddDependent](composite);
    return composite;
  }

  static _createTimeoutCancelSignal(ms, userSignal) {
    const timeoutSig = AbortSignal.timeout(ms);
    if (userSignal === undefined || userSignal === null)
      return timeoutSig;
    try {
      const combined = AbortSignal.any([userSignal, timeoutSig]);
      combined.#ownedTimeout = timeoutSig;
      return combined;
    } catch (err) {
      timeoutSig[kDispose]();
      throw err;
    }
  }
}

export class AbortController {
  #signal;

  constructor() {
    this.#signal = new AbortSignal(kInternal);
  }

  get signal() { return this.#signal; }

  abort(reason) {
    this.#signal[kAbort](reason);
  }
}

const createTimeoutCancelSignal = AbortSignal._createTimeoutCancelSignal;
delete AbortSignal._createTimeoutCancelSignal;

if (typeof _registerAbortRuntime === 'function')
  _registerAbortRuntime(AbortSignal, kGetCancellable, kDispose, createTimeoutCancelSignal);
