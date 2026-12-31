(function (prim) {
  'use strict';

  const MAX_FORMAT_DEPTH = 4;
  const MAX_FORMAT_ITEMS = 100;

  const _emitLogFn = prim.emitLog;
  const _perfNow = performance.now.bind(performance);

  class Console {
  #counters = new Map();
  #timers = new Map();
  #groupDepth = 0;

  #emit(level, text) {
    if (this.#groupDepth > 0) {
      const pad = '  '.repeat(this.#groupDepth);
      text = text.split('\n').map(l => pad + l).join('\n');
    }
    _emitLogFn(level, text);
  }

  info(...args) {
    this.#emit('info', formatArgs(args));
  }

  log(...args) {
    this.#emit('info', formatArgs(args));
  }

  debug(...args) {
    this.#emit('debug', formatArgs(args));
  }

  warn(...args) {
    this.#emit('warning', formatArgs(args));
  }

  error(...args) {
    this.#emit('error', formatArgs(args));
  }

  trace(...args) {
    const label = args.length > 0 ? `Trace: ${formatArgs(args)}` : 'Trace';
    const err = new Error();
    const stack = typeof err.stack === 'string'
      ? err.stack.split('\n').slice(2).join('\n')
      : '';
    this.#emit('info', stack ? `${label}\n${stack}` : label);
  }

  group(...args) {
    if (args.length > 0)
      this.#emit('info', formatArgs(args));
    this.#groupDepth++;
  }

  groupCollapsed(...args) {
    this.group(...args);
  }

  groupEnd() {
    if (this.#groupDepth > 0)
      this.#groupDepth--;
  }

  clear() {
    this.#groupDepth = 0;
  }

  dir(value) {
    this.#emit('info', formatValue(value, 0, new Set(), false));
  }

  assert(condition, ...args) {
    if (condition)
      return;
    if (args.length === 0)
      this.#emit('error', 'Assertion failed');
    else
      this.#emit('error', 'Assertion failed: ' + formatArgs(args));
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
    this.#timers.set(key, _perfNow());
  }

  timeLog(label = 'default', ...args) {
    const key = String(label);
    const start = this.#timers.get(key);
    if (start === undefined) {
      this.warn(`Timer '${key}' does not exist`);
      return;
    }
    const elapsed = formatDuration(_perfNow() - start);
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
    this.log(`${key}: ${formatDuration(_perfNow() - start)}`);
  }

  table(data) {
    if (data === null || typeof data !== 'object') {
      this.log(data);
      return;
    }
    let rows;
    try {
      if (Array.isArray(data)) {
        const len = Math.min(data.length, MAX_FORMAT_ITEMS);
        rows = [];
        for (let i = 0; i < len; i++) {
          let v;
          try { v = data[i]; } catch { v = '[Getter threw]'; }
          rows.push([String(i), v]);
        }
        if (data.length > MAX_FORMAT_ITEMS)
          rows.push(['...', `(${data.length - MAX_FORMAT_ITEMS} more rows)`]);
      } else {
        const keys = Object.keys(data);
        const shown = Math.min(keys.length, MAX_FORMAT_ITEMS);
        rows = [];
        for (let i = 0; i < shown; i++) {
          const k = keys[i];
          let v;
          try { v = data[k]; } catch { v = '[Getter threw]'; }
          rows.push([k, v]);
        }
        if (keys.length > MAX_FORMAT_ITEMS)
          rows.push(['...', `(${keys.length - MAX_FORMAT_ITEMS} more rows)`]);
      }
    } catch {
      this.log('[Uninspectable Object]');
      return;
    }
    if (rows.length === 0) {
      this.log('(empty table)');
      return;
    }
    const lines = rows.map(([k, v]) =>
      k === '...' ? `... ${v}` : `${k}: ${formatValue(v, 0, new Set(), false)}`
    );
    this.#emit('info', lines.join('\n'));
  }
}

function safeCtorName(value) {
  try {
    const name = value?.constructor?.name;
    return typeof name === 'string' ? name : '';
  } catch {
    return '';
  }
}

function formatDuration(ms) {
  return ms >= 1000 ? `${(ms / 1000).toFixed(3)}s` : `${ms.toFixed(3)}ms`;
}

function formatArgs(values) {
  if (values.length === 0)
    return '';
  if (values.length === 1 || typeof values[0] !== 'string')
    return values.map(formatTopLevel).join(' ');

  const fmt = values[0];
  let out = '';
  let argIdx = 1;
  let last = 0;

  for (let i = 0; i < fmt.length; i++) {
    if (fmt.charCodeAt(i) !== 37 || i + 1 >= fmt.length)
      continue;
    const spec = fmt[i + 1];
    if (spec === '%') {
      out += fmt.slice(last, i) + '%';
      i++;
      last = i + 1;
      continue;
    }
    if (argIdx >= values.length)
      continue;
    let rep = null;
    const v = values[argIdx];
    if (spec === 's') {
      rep = typeof v === 'symbol' ? v.toString() : String(v);
    } else if (spec === 'd') {
      rep = typeof v === 'symbol' ? 'NaN' : (typeof v === 'bigint' ? `${v}n` : String(Number(v)));
    } else if (spec === 'i') {
      rep = typeof v === 'symbol' ? 'NaN' : (typeof v === 'bigint' ? `${v}n` : String(parseInt(v, 10)));
    } else if (spec === 'f') {
      rep = typeof v === 'symbol' ? 'NaN' : String(parseFloat(v));
    } else if (spec === 'j') {
      try { rep = JSON.stringify(v); } catch { rep = '[Circular]'; }
    } else if (spec === 'o' || spec === 'O') {
      rep = formatValue(v, 0, new Set(), false);
    }
    if (rep !== null) {
      out += fmt.slice(last, i) + rep;
      argIdx++;
      i++;
      last = i + 1;
    }
  }
  out += fmt.slice(last);
  for (; argIdx < values.length; argIdx++)
    out += ' ' + formatTopLevel(values[argIdx]);
  return out;
}

function formatTopLevel(value) {
  if (typeof value === 'string')
    return value;
  return formatValue(value, 0, new Set(), true);
}

const dateGetTime = Date.prototype.getTime;
const dateToISOString = Date.prototype.toISOString;
const regExpToString = RegExp.prototype.toString;
const arrayBufferByteLength = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'byteLength')?.get;
const mapEntries = Map.prototype.entries;
const mapSize = Object.getOwnPropertyDescriptor(Map.prototype, 'size')?.get;
const setValues = Set.prototype.values;
const setSize = Object.getOwnPropertyDescriptor(Set.prototype, 'size')?.get;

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
  if (t === 'function') {
    let fname = '';
    try { fname = value.name || ''; } catch {}
    return fname ? `[Function: ${fname}]` : '[Function (anonymous)]';
  }

  try {
    const ms = dateGetTime.call(value);
    return Number.isNaN(ms) ? 'Invalid Date' : dateToISOString.call(value);
  } catch {}

  try {
    if (value instanceof RegExp)
      return regExpToString.call(value);
  } catch {}

  try {
    if (value instanceof Error) {
      let stack;
      try { stack = value.stack; } catch {}
      if (stack)
        return String(stack);
      let ename = 'Error', emsg = '';
      try { ename = String(value.name); } catch {}
      try { emsg = String(value.message); } catch {}
      return emsg ? `${ename}: ${emsg}` : ename;
    }
  } catch {}

  if (arrayBufferByteLength !== undefined) {
    try {
      const bl = arrayBufferByteLength.call(value);
      return `ArrayBuffer { byteLength: ${bl} }`;
    } catch {}
  }

  if (ArrayBuffer.isView(value)) {
    const ctorName = safeCtorName(value) || 'TypedArray';
    try {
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
    } catch {
      return `${ctorName} [Detached]`;
    }
  }

  if (seen.has(value))
    return '[Circular]';

  if (depth >= MAX_FORMAT_DEPTH) {
    let isArr = false;
    try { isArr = Array.isArray(value); } catch {}
    if (isArr) {
      try { return `[Array(${value.length})]`; } catch { return '[Array]'; }
    }
    const name = safeCtorName(value);
    return name && name !== 'Object' ? `[${name}]` : '[Object]';
  }

  seen.add(value);
  try {
    if (mapSize !== undefined) {
      let msize;
      let isMap = false;
      try {
        msize = mapSize.call(value);
        isMap = true;
      } catch {}
      if (isMap) {
        const entries = [];
        let count = 0;
        for (const [k, v] of mapEntries.call(value)) {
          if (count++ >= MAX_FORMAT_ITEMS) {
            entries.push(`... ${msize - MAX_FORMAT_ITEMS} more`);
            break;
          }
          entries.push(`${formatValue(k, depth + 1, seen, false)} => ${formatValue(v, depth + 1, seen, false)}`);
        }
        return entries.length > 0 ? `Map(${msize}) { ${entries.join(', ')} }` : 'Map(0) {}';
      }
    }

    if (setSize !== undefined) {
      let ssize;
      let isSet = false;
      try {
        ssize = setSize.call(value);
        isSet = true;
      } catch {}
      if (isSet) {
        const items = [];
        let count = 0;
        for (const item of setValues.call(value)) {
          if (count++ >= MAX_FORMAT_ITEMS) {
            items.push(`... ${ssize - MAX_FORMAT_ITEMS} more`);
            break;
          }
          items.push(formatValue(item, depth + 1, seen, false));
        }
        return items.length > 0 ? `Set(${ssize}) { ${items.join(', ')} }` : 'Set(0) {}';
      }
    }

    let isArr = false;
    try { isArr = Array.isArray(value); } catch {}
    if (isArr) {
      let len = 0;
      try { len = value.length; } catch { return '[Uninspectable Array]'; }
      const shown = Math.min(len, MAX_FORMAT_ITEMS);
      const items = [];
      for (let i = 0; i < shown; i++) {
        try {
          items.push((i in value) ? formatValue(value[i], depth + 1, seen, false) : '<empty>');
        } catch {
          items.push('[Getter threw]');
        }
      }
      if (len > shown)
        items.push(`... ${len - shown} more`);
      return items.length > 0 ? `[ ${items.join(', ')} ]` : '[]';
    }

    let keys;
    try {
      keys = Object.keys(value);
    } catch {
      return '[Uninspectable Object]';
    }
    const ctorName = safeCtorName(value);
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

prim.Console = Console;
});
