import { hexdump } from './hexdump.js';

const MAX_FORMAT_DEPTH = 4;
const MAX_FORMAT_ITEMS = 100;

export class Console {
  #counters = new Map();
  #timers = new Map();

  info(...args) {
    sendLogMessage('info', args);
  }

  log(...args) {
    sendLogMessage('info', args);
  }

  debug(...args) {
    sendLogMessage('debug', args);
  }

  warn(...args) {
    sendLogMessage('warning', args);
  }

  error(...args) {
    sendLogMessage('error', args);
  }

  dir(value) {
    _emitLog('info', formatValue(value, 0, new Set(), false));
  }

  assert(condition, ...args) {
    if (condition)
      return;
    if (args.length === 0)
      _emitLog('error', 'Assertion failed');
    else
      _emitLog('error', 'Assertion failed: ' + args.map(formatTopLevel).join(' '));
  }

  count(label = 'default') {
    const key = String(label);
    const newValue = (this.#counters.get(key) ?? 0) + 1;
    this.#counters.set(key, newValue);
    this.log(`${key}: ${newValue}`);
  }

  countReset(label = 'default') {
    const key = String(label);
    if (this.#counters.has(key)) {
      this.#counters.delete(key);
    } else {
      this.warn(`Count for '${key}' does not exist`);
    }
  }

  time(label = 'default') {
    const key = String(label);
    if (this.#timers.has(key)) {
      this.warn(`Timer '${key}' already exists`);
      return;
    }
    this.#timers.set(key, performance.now());
  }

  timeLog(label = 'default', ...args) {
    const key = String(label);
    const start = this.#timers.get(key);
    if (start === undefined) {
      this.warn(`Timer '${key}' does not exist`);
      return;
    }
    const elapsed = formatDuration(performance.now() - start);
    if (args.length > 0)
      this.log(`${key}: ${elapsed}`, ...args);
    else
      this.log(`${key}: ${elapsed}`);
  }

  timeEnd(label = 'default') {
    const key = String(label);
    const start = this.#timers.get(key);
    if (start === undefined) {
      this.warn(`Timer '${key}' does not exist`);
      return;
    }
    this.#timers.delete(key);
    this.log(`${key}: ${formatDuration(performance.now() - start)}`);
  }

  table(data) {
    if (data === null || typeof data !== 'object') {
      this.log(data);
      return;
    }
    const rows = Array.isArray(data)
      ? data.map((v, i) => [String(i), v])
      : Object.entries(data);
    if (rows.length === 0) {
      this.log('(empty table)');
      return;
    }
    const lines = rows.slice(0, MAX_FORMAT_ITEMS).map(([k, v]) =>
      `${k}: ${formatValue(v, 0, new Set(), false)}`
    );
    if (rows.length > MAX_FORMAT_ITEMS)
      lines.push(`... (${rows.length - MAX_FORMAT_ITEMS} more rows)`);
    _emitLog('info', lines.join('\n'));
  }
}

function formatDuration(ms) {
  return ms >= 1000 ? `${(ms / 1000).toFixed(3)}s` : `${ms.toFixed(3)}ms`;
}

function sendLogMessage(level, values) {
  const text = values.map(formatTopLevel).join(' ');
  _emitLog(level, text);
}

function formatTopLevel(value) {
  if (typeof value === 'string')
    return value;
  if (value instanceof ArrayBuffer)
    return hexdump(value);
  return formatValue(value, 0, new Set(), true);
}

function formatValue(value, depth, seen, isTopLevel) {
  if (value === undefined)
    return 'undefined';
  if (value === null)
    return 'null';

  const t = typeof value;
  if (t === 'string')
    return isTopLevel ? value : `'${value}'`;
  if (t === 'boolean' || t === 'number')
    return Object.is(value, -0) ? '-0' : String(value);
  if (t === 'bigint')
    return `${value}n`;
  if (t === 'symbol')
    return value.toString();
  if (t === 'function')
    return value.name ? `[Function: ${value.name}]` : '[Function (anonymous)]';

  if (value instanceof Date)
    return Number.isNaN(value.getTime()) ? 'Invalid Date' : value.toISOString();
  if (value instanceof RegExp)
    return value.toString();
  if (value instanceof Error)
    return value.stack ? String(value.stack) : `${value.name}: ${value.message}`;
  if (value instanceof NativePointer || value instanceof Int64 || value instanceof UInt64)
    return value.toString();
  if (value instanceof ArrayBuffer)
    return `ArrayBuffer { byteLength: ${value.byteLength} }`;

  if (ArrayBuffer.isView(value)) {
    const ctorName = value.constructor?.name ?? 'TypedArray';
    if (value instanceof DataView)
      return `DataView { byteLength: ${value.byteLength}, byteOffset: ${value.byteOffset} }`;
    const len = value.length;
    const shown = Math.min(len, MAX_FORMAT_ITEMS);
    const items = new Array(shown);
    for (let i = 0; i < shown; i++)
      items[i] = typeof value[i] === 'bigint' ? `${value[i]}n` : String(value[i]);
    if (len > shown)
      items.push(`... ${len - shown} more`);
    return `${ctorName}(${len}) [ ${items.join(', ')} ]`;
  }

  if (seen.has(value))
    return '[Circular]';

  if (depth >= MAX_FORMAT_DEPTH) {
    if (Array.isArray(value))
      return `[Array(${value.length})]`;
    const name = value.constructor?.name;
    return name && name !== 'Object' ? `[${name}]` : '[Object]';
  }

  seen.add(value);
  try {
    if (value instanceof Map) {
      const entries = [];
      let count = 0;
      for (const [k, v] of value.entries()) {
        if (count++ >= MAX_FORMAT_ITEMS) {
          entries.push(`... ${value.size - MAX_FORMAT_ITEMS} more`);
          break;
        }
        entries.push(`${formatValue(k, depth + 1, seen, false)} => ${formatValue(v, depth + 1, seen, false)}`);
      }
      return entries.length > 0 ? `Map(${value.size}) { ${entries.join(', ')} }` : 'Map(0) {}';
    }

    if (value instanceof Set) {
      const items = [];
      let count = 0;
      for (const item of value.values()) {
        if (count++ >= MAX_FORMAT_ITEMS) {
          items.push(`... ${value.size - MAX_FORMAT_ITEMS} more`);
          break;
        }
        items.push(formatValue(item, depth + 1, seen, false));
      }
      return items.length > 0 ? `Set(${value.size}) { ${items.join(', ')} }` : 'Set(0) {}';
    }

    if (Array.isArray(value)) {
      const len = value.length;
      const shown = Math.min(len, MAX_FORMAT_ITEMS);
      const items = [];
      for (let i = 0; i < shown; i++) {
        items.push((i in value) ? formatValue(value[i], depth + 1, seen, false) : '<empty>');
      }
      if (len > shown)
        items.push(`... ${len - shown} more`);
      return items.length > 0 ? `[ ${items.join(', ')} ]` : '[]';
    }

    const keys = Object.keys(value);
    const ctorName = value.constructor?.name;
    const prefix = (ctorName && ctorName !== 'Object') ? `${ctorName} ` : '';
    if (keys.length === 0)
      return `${prefix}{}`;

    const shown = Math.min(keys.length, MAX_FORMAT_ITEMS);
    const props = new Array(shown);
    for (let i = 0; i < shown; i++) {
      const k = keys[i];
      let v;
      try {
        v = value[k];
      } catch {
        props[i] = `${k}: [Getter threw]`;
        continue;
      }
      props[i] = `${k}: ${formatValue(v, depth + 1, seen, false)}`;
    }
    if (keys.length > shown)
      props.push(`... ${keys.length - shown} more`);
    return `${prefix}{ ${props.join(', ')} }`;
  } finally {
    seen.delete(value);
  }
}
