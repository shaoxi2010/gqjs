/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 * Shared sub-service plugin (compatible with both JS `main.js` and C `main.c`).
 */

export const name = 'led';

const IFACE = 'org.gumqjs.Led1';
const PROFILE_BRIGHTNESS = {
  performance: 100,
  balanced: 60,
  powersave: 20,
};

const XML = `
  <node>
    <interface name='${IFACE}'>
      <method name='SetBrightness'>
        <arg type='u' name='level' direction='in'/>
        <arg type='u' name='applied' direction='out'/>
      </method>
      <method name='BlinkAsync'>
        <arg type='u' name='times' direction='in'/>
        <arg type='u' name='completed' direction='out'/>
      </method>
      <property name='Brightness' type='u' access='readwrite'/>
    </interface>
  </node>`;

export function init(ctx) {
  const path = `${ctx.basePath}/Led`;
  let brightness = PROFILE_BRIGHTNESS.balanced;

  ctx.setMetric('brightness', brightness);

  function setBrightness(level) {
    if (level > 100)
      throw new Error(`brightness ${level} out of [0, 100]`);
    brightness = level;
    ctx.setMetric('brightness', brightness);
    ctx.log(`brightness=${brightness}`);
    return brightness;
  }

  ctx.on('power:profile', ({ profile }) => {
    const mapped = PROFILE_BRIGHTNESS[profile];
    if (mapped !== undefined)
      setBrightness(mapped);
  });

  ctx.exportObject(path, XML, {
    [IFACE]: {
      methods: {
        SetBrightness(level) {
          return setBrightness(level);
        },
        async BlinkAsync(times) {
          for (let i = 0; i < times; i++)
            await sleep(5);
          return times;
        },
      },
      properties: {
        Brightness: {
          get() { return brightness; },
          set(val) { setBrightness(val); },
        },
      },
    },
  });
}

export function exit(ctx) {
  /* Turn LED off cleanly when the LED service stops, reloads, or is removed. */
  ctx.setMetric('brightness', 0);
  ctx.log('led turned off on exit');
}
