const kInternal = Symbol('internal');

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
  #sources = null;
  #sourceRefs = null;

  constructor(token) {
    if (token !== kInternal)
      throw new TypeError('Illegal constructor');
  }

  get aborted() { return this.#aborted; }
  get reason() { return this.#reason; }

  get onabort() { return this.#onabort; }
  set onabort(fn) {
    this.#onabort = (typeof fn === 'function') ? fn : null;
    this.#syncKeepAlive();
  }

  throwIfAborted() {
    if (this.#aborted)
      throw this.#reason;
  }

  addEventListener(type, callback, options) {
    if (type !== 'abort' || callback === null || callback === undefined)
      return;
    if (typeof callback !== 'function')
      throw new TypeError('AbortSignal listener must be a function');
    if (this.#aborted)
      return;

    const once = Boolean(options && typeof options === 'object' && options.once);
    if (this.#listeners === null)
      this.#listeners = new Map();
    if (!this.#listeners.has(callback)) {
      this.#listeners.set(callback, once);
      this.#syncKeepAlive();
    }
  }

  removeEventListener(type, callback) {
    if (type !== 'abort' || this.#listeners === null)
      return;
    if (this.#listeners.delete(callback))
      this.#syncKeepAlive();
  }

  _adjustExternalKeepAlive(delta) {
    if (this.#aborted)
      return;
    this.#externalKeepAlive = Math.max(0, this.#externalKeepAlive + delta);
    this.#syncKeepAlive();
  }

  #syncKeepAlive() {
    const listenerCount = (this.#listeners !== null ? this.#listeners.size : 0) +
      (this.#onabort !== null ? 1 : 0);
    const need = !this.#aborted && (listenerCount + this.#externalKeepAlive) > 0;
    if (need === this.#keepAliveActive)
      return;
    this.#keepAliveActive = need;

    if (this.#timerId !== 0)
      _setTimerKeepAlive(this.#timerId, need);

    if (this.#sources !== null) {
      const step = need ? 1 : -1;
      for (let i = 0; i < this.#sources.length; i++)
        this.#sources[i]._adjustExternalKeepAlive(step);
    }
  }

  _addDependent(child) {
    if (this.#dependents === null)
      this.#dependents = new Set();
    if (this.#dependents.size >= 16) {
      for (const ref of this.#dependents) {
        if (ref.deref() === undefined)
          this.#dependents.delete(ref);
      }
    }
    const ref = new WeakRef(child);
    this.#dependents.add(ref);
    return ref;
  }

  _removeDependent(ref) {
    if (this.#dependents !== null)
      this.#dependents.delete(ref);
  }

  _abort(reason) {
    if (this.#aborted)
      return;

    this.#aborted = true;
    this.#reason = (reason !== undefined) ? reason : createAbortError();

    if (this.#timerId !== 0) {
      clearTimeout(this.#timerId);
      this.#timerId = 0;
    }

    if (this.#sources !== null) {
      for (let i = 0; i < this.#sources.length; i++) {
        if (this.#keepAliveActive)
          this.#sources[i]._adjustExternalKeepAlive(-1);
        if (this.#sourceRefs !== null)
          this.#sources[i]._removeDependent(this.#sourceRefs[i]);
      }
    }
    this.#keepAliveActive = false;
    this.#externalKeepAlive = 0;
    this.#sources = null;
    this.#sourceRefs = null;

    const event = { type: 'abort', target: this };
    const onabort = this.#onabort;
    const listeners = this.#listeners !== null ? Array.from(this.#listeners.keys()) : null;
    this.#listeners = null;

    if (onabort !== null)
      onabort.call(this, event);
    if (listeners !== null) {
      for (let i = 0; i < listeners.length; i++)
        listeners[i].call(this, event);
    }

    if (this.#dependents !== null) {
      const deps = this.#dependents;
      this.#dependents = null;
      for (const ref of deps) {
        const child = ref.deref();
        if (child !== undefined)
          child._abort(this.#reason);
      }
    }
  }

  static abort(reason) {
    const sig = new AbortSignal(kInternal);
    sig._abort(reason);
    return sig;
  }

  static timeout(milliseconds) {
    const ms = Number(milliseconds);
    if (!Number.isFinite(ms) || ms < 0)
      throw new TypeError('AbortSignal.timeout() requires a non-negative finite number');
    const delay = Math.trunc(ms);
    const sig = new AbortSignal(kInternal);
    sig.#timerId = _setTimeout(() => {
      sig.#timerId = 0;
      sig._abort(createTimeoutError());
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
        composite._abort(sources[i].reason);
        return composite;
      }
    }

    const unique = Array.from(new Set(sources));
    composite.#sources = unique;
    composite.#sourceRefs = new Array(unique.length);
    for (let i = 0; i < unique.length; i++)
      composite.#sourceRefs[i] = unique[i]._addDependent(composite);
    return composite;
  }
}

export class AbortController {
  #signal;

  constructor() {
    this.#signal = new AbortSignal(kInternal);
  }

  get signal() { return this.#signal; }

  abort(reason) {
    this.#signal._abort(reason);
  }
}
