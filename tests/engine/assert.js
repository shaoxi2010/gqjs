/* Minimal ESM test runner & assertion library for gqjs engine tests */

const cases = [];

export function test(name, fn) {
  cases.push({ name, fn });
}

export function ok(cond, msg = 'expected truthy value') {
  if (!cond)
    throw new Error(`Assertion failed: ${msg} (got ${cond})`);
}

function formatVal(v) {
  if (typeof v === 'bigint')
    return `${v}n`;
  if (typeof v === 'symbol')
    return v.toString();
  try {
    return JSON.stringify(v);
  } catch {
    return String(v);
  }
}

export function eq(actual, expected, msg) {
  if (!Object.is(actual, expected))
    throw new Error(msg || `expected ${formatVal(expected)}, got ${formatVal(actual)}`);
}

export function neq(actual, unexpected, msg) {
  if (Object.is(actual, unexpected))
    throw new Error(msg || `expected value different from ${formatVal(unexpected)}`);
}

export function approx(actual, expected, eps = 1e-6, msg) {
  if (typeof actual !== 'number' || !Number.isFinite(actual) || Math.abs(actual - expected) > eps)
    throw new Error(msg || `expected ~${expected} (±${eps}), got ${actual}`);
}

function isDeepEqual(a, b) {
  if (Object.is(a, b))
    return true;
  if (a === null || b === null || typeof a !== 'object' || typeof b !== 'object')
    return false;
  if (a instanceof ArrayBuffer && b instanceof ArrayBuffer) {
    if (a.byteLength !== b.byteLength)
      return false;
    const ua = new Uint8Array(a);
    const ub = new Uint8Array(b);
    for (let i = 0; i < ua.length; i++) {
      if (ua[i] !== ub[i])
        return false;
    }
    return true;
  }
  if (ArrayBuffer.isView(a) && ArrayBuffer.isView(b)) {
    if (a.byteLength !== b.byteLength)
      return false;
    const ua = new Uint8Array(a.buffer, a.byteOffset, a.byteLength);
    const ub = new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
    for (let i = 0; i < ua.length; i++) {
      if (ua[i] !== ub[i])
        return false;
    }
    return true;
  }
  if (Array.isArray(a) !== Array.isArray(b))
    return false;
  if (Array.isArray(a)) {
    if (a.length !== b.length)
      return false;
    for (let i = 0; i < a.length; i++) {
      if (!isDeepEqual(a[i], b[i]))
        return false;
    }
    return true;
  }
  const ka = Object.keys(a).sort();
  const kb = Object.keys(b).sort();
  if (ka.length !== kb.length)
    return false;
  for (let i = 0; i < ka.length; i++) {
    if (ka[i] !== kb[i] || !isDeepEqual(a[ka[i]], b[kb[i]]))
      return false;
  }
  return true;
}

export function deepEq(actual, expected, msg) {
  if (!isDeepEqual(actual, expected))
    throw new Error(msg || `deep mismatch:\n  actual:   ${JSON.stringify(actual)}\n  expected: ${JSON.stringify(expected)}`);
}

function toUint8View(buf) {
  if (buf instanceof ArrayBuffer)
    return new Uint8Array(buf);
  if (ArrayBuffer.isView(buf))
    return new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
  return new Uint8Array(buf);
}

export function bufEq(actual, expected, msg) {
  const ua = toUint8View(actual);
  const ub = toUint8View(expected);
  if (ua.length !== ub.length)
    throw new Error(msg || `buffer length mismatch: got ${ua.length}, expected ${ub.length}`);
  for (let i = 0; i < ua.length; i++) {
    if (ua[i] !== ub[i])
      throw new Error(msg || `buffer mismatch at byte ${i}: got 0x${ua[i].toString(16)}, expected 0x${ub[i].toString(16)}`);
  }
}

export function match(str, regex, msg) {
  if (typeof str !== 'string' || !regex.test(str))
    throw new Error(msg || `expected ${JSON.stringify(str)} to match ${regex}`);
}

export function throws(fn, pattern, msg) {
  let caught = null;
  try {
    fn();
  } catch (e) {
    caught = e;
  }
  if (caught === null)
    throw new Error(msg || 'expected function to throw, but it succeeded');
  if (pattern !== undefined) {
    const text = caught instanceof Error ? caught.message : String(caught);
    if (pattern instanceof RegExp ? !pattern.test(text) : !text.includes(pattern))
      throw new Error(msg || `thrown error "${text}" did not match ${pattern}`);
  }
  return caught;
}

export async function rejects(fn, pattern, msg) {
  let caught = null;
  try {
    await fn();
  } catch (e) {
    caught = e;
  }
  if (caught === null)
    throw new Error(msg || 'expected promise to reject, but it resolved');
  if (pattern !== undefined) {
    const text = caught instanceof Error ? caught.message : String(caught);
    if (pattern instanceof RegExp ? !pattern.test(text) : !text.includes(pattern))
      throw new Error(msg || `rejection "${text}" did not match ${pattern}`);
  }
  return caught;
}

export async function run(suiteName) {
  let passed = 0;
  let failed = 0;
  for (const { name, fn } of cases) {
    try {
      await fn();
      passed++;
    } catch (e) {
      failed++;
      console.error(`  FAIL [${suiteName}] ${name}: ${e && e.stack ? e.stack : e}`);
    }
  }
  if (failed > 0)
    throw new Error(`${suiteName}: ${passed}/${cases.length} passed, ${failed} failed`);
  console.log(`PASS [${suiteName}] ${passed}/${cases.length} tests`);
}
