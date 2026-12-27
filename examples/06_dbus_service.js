/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 06: Native Linux D-Bus service export + async client + signal broadcast
 *
 * Highlights why gqjs shines on Linux desktops, systemd services & embedded HMI:
 *  - Zero third-party packages or C code generation: GDBus is built into the runtime
 *  - Export a full D-Bus object with async/sync methods, read/write Properties, and Signals
 *  - Automatic GVariant <-> JS marshalling (primitives, arrays, dicts a{sv}, tuples, variants)
 *  - Clean resource teardown (unsubscribeSignal / unexportObject / unownName)
 *
 * Run (uses your session bus, or wrap with dbus-run-session in headless environments):
 *   dbus-run-session -- gqjs run examples/06_dbus_service.js
 */

(async () => {
  const BUS_NAME = `org.gumqjs.ExamplePower${Process.getPid()}`;
  const OBJ_PATH = '/org/gumqjs/Power';
  const IFACE = 'org.gumqjs.Power1';

  const INTROSPECTION_XML = `
    <node>
      <interface name='${IFACE}'>
        <method name='SetProfile'>
          <arg type='s' name='profile' direction='in'/>
          <arg type='a{sv}' name='status' direction='out'/>
        </method>
        <method name='MeasureAsync'>
          <arg type='u' name='samples' direction='in'/>
          <arg type='d' name='watts' direction='out'/>
        </method>
        <property name='Profile' type='s' access='readwrite'/>
        <signal name='ProfileChanged'>
          <arg type='s' name='profile'/>
          <arg type='u' name='seq'/>
        </signal>
      </interface>
    </node>`;

  const conn = await DBus.session();
  let currentProfile = 'balanced';
  let seq = 0;
  let exportId = 0;
  let nameId = 0;
  let subId = 0;

  try {
    /* 1. Export D-Bus service object (methods + properties + signal emitter) */
    exportId = conn.exportObject(OBJ_PATH, INTROSPECTION_XML, {
      [IFACE]: {
        methods: {
          SetProfile(profile) {
            if (!['performance', 'balanced', 'powersave'].includes(profile))
              throw new Error(`unsupported profile '${profile}'`);
            currentProfile = profile;
            seq++;
            conn.emitSignal(null, OBJ_PATH, IFACE, 'ProfileChanged', 'su', [profile, seq]);
            return { profile: currentProfile, seq, host: System.getHostName() };
          },
          async MeasureAsync(samples) {
            await sleep(10);
            const base = currentProfile === 'performance' ? 28.5 : 12.0;
            return base + samples * 0.25;
          },
        },
        properties: {
          Profile: {
            get() { return currentProfile; },
            set(val) { currentProfile = val; },
          },
        },
      },
    });

    nameId = await conn.ownName(BUS_NAME);

    /* 2. Subscribe to D-Bus signals before invoking methods */
    const receivedSignals = [];
    let resolveSignal;
    let sigTimer = null;
    const gotSignal = new Promise((resolve, reject) => {
      resolveSignal = resolve;
      sigTimer = setTimeout(() => reject(new Error('timeout waiting for D-Bus signal')), 3000);
    }).finally(() => clearTimeout(sigTimer));

    subId = conn.subscribeSignal(null, IFACE, 'ProfileChanged', OBJ_PATH, payload => {
      receivedSignals.push(payload);
      resolveSignal(payload);
    });

    /* 3. Invoke exported sync method returning a{sv} dictionary */
    const status = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'SetProfile', 's', ['performance']);
    if (status.profile !== 'performance' || status.seq !== 1)
      throw new Error(`unexpected SetProfile status: ${JSON.stringify(status)}`);

    const sig = await gotSignal;
    if (sig[0] !== 'performance' || sig[1] !== 1)
      throw new Error(`unexpected ProfileChanged signal: ${JSON.stringify(sig)}`);

    /* 4. Invoke exported async method */
    const watts = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'MeasureAsync', 'u', [4]);
    if (Math.abs(watts - 29.5) > 1e-9)
      throw new Error(`unexpected MeasureAsync watts=${watts}`);

    /* 5. Read & update D-Bus Property via org.freedesktop.DBus.Properties */
    const prop = await conn.call(
      BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Get', 'ss', [IFACE, 'Profile']
    );
    if (prop !== 'performance')
      throw new Error(`unexpected D-Bus property Profile=${prop}`);

    await conn.call(
      BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'Profile', 'powersave']
    );
    const updatedProp = await conn.call(
      BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Get', 'ss', [IFACE, 'Profile']
    );
    if (updatedProp !== 'powersave')
      throw new Error(`unexpected updated D-Bus property Profile=${updatedProp}`);

    console.log(
      `[06_dbus_service] OK | bus=${BUS_NAME} | profile=${prop}->${updatedProp} | ` +
      `watts=${watts} | signals=${receivedSignals.length}`
    );
  } finally {
    if (subId) conn.unsubscribeSignal(subId);
    if (exportId) conn.unexportObject(exportId);
    if (nameId) conn.unownName(nameId);
  }
})();
