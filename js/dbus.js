/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS standard ES module: high-level D-Bus ergonomics built purely on top
 * of the core GDBus & Variant primitives (`DBus`, `DBusConnection`, `Variant`).
 *
 * Usage:
 *   import { DBusProxy, DBusError, emitPropertiesChanged } from 'gumqjs/dbus.js';
 */

const PROPERTIES_IFACE = 'org.freedesktop.DBus.Properties';
const INTROSPECTABLE_IFACE = 'org.freedesktop.DBus.Introspectable';

export class DBusError extends Error {
  constructor(dbusName, message = '') {
    if (typeof dbusName !== 'string' || dbusName.length === 0)
      throw new TypeError('dbusName must be a non-empty string');
    super(message || dbusName);
    this.name = 'DBusError';
    this.dbusName = dbusName;
  }
}

export function emitPropertiesChanged(bus, path, iface, changed = {}, invalidated = [], dest = null) {
  if (!bus || typeof bus.emitSignal !== 'function')
    throw new TypeError('bus must be a DBusConnection');
  bus.emitSignal(dest, path, PROPERTIES_IFACE, 'PropertiesChanged', 'sa{sv}as', [
    iface,
    changed ?? {},
    invalidated ?? [],
  ]);
}

function mergeCallOptions(defaults, override) {
  if (override === null || override === undefined)
    return defaults;
  if (override instanceof AbortSignal)
    return defaults ? { ...defaults, signal: override } : override;
  if (typeof override !== 'object')
    throw new TypeError('options must be an object or AbortSignal');
  return defaults ? { ...defaults, ...override } : override;
}

export class DBusProxy {
  constructor(bus, busName, path, iface, defaultOptions = null) {
    if (!bus || typeof bus.call !== 'function')
      throw new TypeError('bus must be a DBusConnection');
    if (busName !== null && busName !== undefined &&
        (typeof busName !== 'string' || busName.length === 0))
      throw new TypeError('busName must be a non-empty string or null');
    if (typeof path !== 'string' || path.length === 0)
      throw new TypeError('path must be a non-empty string');
    if (typeof iface !== 'string' || iface.length === 0)
      throw new TypeError('iface must be a non-empty string');
    if (defaultOptions !== null && defaultOptions !== undefined && typeof defaultOptions !== 'object')
      throw new TypeError('defaultOptions must be an object, AbortSignal, or null');

    this.bus = bus;
    this.busName = busName ?? null;
    this.path = path;
    this.iface = iface;
    if (defaultOptions instanceof AbortSignal)
      this.defaultOptions = { signal: defaultOptions };
    else
      this.defaultOptions = defaultOptions ? { ...defaultOptions } : null;
    this._handles = new Set();
  }

  async call(method, sig = null, args = null, options = null) {
    return this.bus.call(
      this.busName,
      this.path,
      this.iface,
      method,
      sig,
      args,
      mergeCallOptions(this.defaultOptions, options),
    );
  }

  async get(prop, options = null) {
    return this.bus.call(
      this.busName,
      this.path,
      PROPERTIES_IFACE,
      'Get',
      'ss',
      [this.iface, prop],
      mergeCallOptions(this.defaultOptions, options),
    );
  }

  async set(prop, value, sigOrOptions = null, maybeOptions = null) {
    let wrapped = value;
    let options = sigOrOptions;
    if (typeof sigOrOptions === 'string') {
      wrapped = new Variant(sigOrOptions, value);
      if (sigOrOptions === 'v')
        wrapped = new Variant('v', wrapped);
      options = maybeOptions;
    }
    return this.bus.call(
      this.busName,
      this.path,
      PROPERTIES_IFACE,
      'Set',
      'ssv',
      [this.iface, prop, wrapped],
      mergeCallOptions(this.defaultOptions, options),
    );
  }

  async getAll(options = null) {
    return this.bus.call(
      this.busName,
      this.path,
      PROPERTIES_IFACE,
      'GetAll',
      's',
      [this.iface],
      mergeCallOptions(this.defaultOptions, options),
    );
  }

  async introspect(options = null) {
    return this.bus.call(
      this.busName,
      this.path,
      INTROSPECTABLE_IFACE,
      'Introspect',
      null,
      null,
      mergeCallOptions(this.defaultOptions, options),
    );
  }

  _trackHandle(id, unsubscribeFn) {
    let cancelled = false;
    const handles = this._handles;
    const handle = {
      id,
      get isCancelled() {
        return cancelled;
      },
      cancel() {
        if (cancelled)
          return false;
        cancelled = true;
        handles.delete(handle);
        return unsubscribeFn(id);
      },
      [Symbol.dispose]() {
        this.cancel();
      },
    };
    handles.add(handle);
    return handle;
  }

  onSignal(member, callback, options = null) {
    if (typeof callback !== 'function')
      throw new TypeError('callback must be a function');
    const id = this.bus.subscribeSignal(
      this.busName,
      this.iface,
      member,
      this.path,
      callback,
      options,
    );
    return this._trackHandle(id, subId => this.bus.unsubscribeSignal(subId));
  }

  onPropertiesChanged(callback) {
    if (typeof callback !== 'function')
      throw new TypeError('callback must be a function');
    const id = this.bus.subscribeSignal(
      this.busName,
      PROPERTIES_IFACE,
      'PropertiesChanged',
      this.path,
      (payload, meta) => {
        if (!Array.isArray(payload) || payload.length < 3)
          return;
        callback(payload[1], payload[2], meta);
      },
      { arg0: this.iface },
    );
    return this._trackHandle(id, subId => this.bus.unsubscribeSignal(subId));
  }

  watchOwner(handlers) {
    if (!this.busName)
      throw new TypeError('watchOwner requires a well-known busName');
    const id = this.bus.watchName(this.busName, handlers);
    return this._trackHandle(id, watchId => this.bus.unwatchName(watchId));
  }

  dispose() {
    for (const handle of Array.from(this._handles))
      handle.cancel();
  }

  [Symbol.dispose]() {
    this.dispose();
  }
}

export default {
  DBusError,
  DBusProxy,
  emitPropertiesChanged,
};
