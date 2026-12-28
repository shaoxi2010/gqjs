/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — Optional systemd integration module (`gumqjs/systemd.js`)
 * Built on Os.Unix.Socket / DatagramSocket with zero C-core coupling.
 */

export async function sdNotify(state, options = null) {
  if (typeof state !== 'string')
    throw new TypeError('state must be a string');

  let signal;
  let timeout;
  if (options instanceof AbortSignal) {
    signal = options;
  } else if (options !== null && options !== undefined) {
    if (typeof options !== 'object')
      throw new TypeError('options must be an object or AbortSignal');
    ({ signal, timeout } = options);
    if (signal !== undefined && signal !== null && !(signal instanceof AbortSignal))
      throw new TypeError('options.signal must be an AbortSignal');
    if (timeout !== undefined && timeout !== null) {
      const ms = Number(timeout);
      if (!Number.isFinite(ms) || ms < 0)
        throw new RangeError('options.timeout must be a non-negative finite number');
      timeout = ms;
    } else {
      timeout = undefined;
    }
    signal = signal ?? undefined;
  }

  if (typeof Os === 'undefined' || !Os.Unix || !Os.Unix.Socket)
    return false;

  const sockPath = Process.getenv('NOTIFY_SOCKET');
  if (!sockPath || (sockPath[0] !== '/' && sockPath[0] !== '@') || sockPath.length < 2)
    return false;

  const isAbstract = sockPath[0] === '@';
  const target = {
    path: isAbstract ? sockPath.slice(1) : sockPath,
    type: isAbstract ? 'abstract' : 'path',
  };

  /* Share a single deadline across bind() and send() so timeout is never doubled. */
  let sharedSignal = signal;
  if (timeout !== undefined) {
    const tSig = AbortSignal.timeout(timeout);
    sharedSignal = sharedSignal !== undefined
      ? AbortSignal.any([sharedSignal, tSig])
      : tSig;
  }

  const bindOpts = sharedSignal !== undefined
    ? { type: 'anonymous', signal: sharedSignal }
    : { type: 'anonymous' };
  const sendOpts = sharedSignal !== undefined ? sharedSignal : null;

  const sock = await Os.Unix.Socket.bind(bindOpts);
  try {
    await sock.send(state, target, sendOpts);
  } finally {
    await sock.close();
  }
  return true;
}

export default {
  sdNotify,
};
