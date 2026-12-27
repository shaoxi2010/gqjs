/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 * Shared sub-service plugin (compatible with both JS `main.js` and C `main.c`).
 */

export const name = 'power';

const IFACE = 'org.gumqjs.Power1';
const VALID_PROFILES = ['performance', 'balanced', 'powersave'];

const XML = `
  <node>
    <interface name='${IFACE}'>
      <method name='SetProfile'>
        <arg type='s' name='profile' direction='in'/>
        <arg type='a{sv}' name='status' direction='out'/>
      </method>
      <property name='Profile' type='s' access='readwrite'/>
      <signal name='ProfileChanged'>
        <arg type='s' name='profile'/>
        <arg type='u' name='seq'/>
      </signal>
    </interface>
  </node>`;

export function init(ctx) {
  const path = `${ctx.basePath}/Power`;
  let profile = 'balanced';
  let seq = 0;

  ctx.setMetric('profile', profile);

  function applyProfile(next) {
    if (!VALID_PROFILES.includes(next))
      throw new Error(`unsupported profile '${next}'`);
    profile = next;
    seq++;
    ctx.setMetric('profile', profile);
    ctx.bus.emitSignal(null, path, IFACE, 'ProfileChanged', 'su', [profile, seq]);
    ctx.emit('power:profile', { profile, seq });
    ctx.log(`profile=${profile} seq=${seq}`);
    return { profile, seq };
  }

  ctx.exportObject(path, XML, {
    [IFACE]: {
      methods: {
        SetProfile(next) {
          return applyProfile(next);
        },
      },
      properties: {
        Profile: {
          get() { return profile; },
          set(val) { applyProfile(val); },
        },
      },
    },
  });
}

export function exit(ctx) {
  ctx.log('power service exiting');
}
