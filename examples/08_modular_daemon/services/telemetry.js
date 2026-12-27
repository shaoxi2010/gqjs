/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 * Shared sub-service plugin (compatible with both JS `main.js` and C `main.c`).
 */

export const name = 'telemetry';

const IFACE = 'org.gumqjs.Telemetry1';
const XML = `
  <node>
    <interface name='${IFACE}'>
      <method name='GetSnapshot'>
        <arg type='a{sv}' name='snapshot' direction='out'/>
      </method>
    </interface>
  </node>`;

let lastSamples = 0;

export function init(ctx) {
  const path = `${ctx.basePath}/Telemetry`;
  let samples = 0;
  lastSamples = 0;

  ctx.setInterval(() => {
    samples++;
    lastSamples = samples;
  }, 15);

  ctx.exportObject(path, XML, {
    [IFACE]: {
      methods: {
        async GetSnapshot() {
          const metrics = ctx.getMetrics();
          const tempC = await ctx.host.readHardwareTemp();
          return {
            samples,
            tempC,
            profile: metrics.profile ?? 'unknown',
            brightness: metrics.brightness ?? 0,
            host: System.getHostName(),
            pid: Process.getPid(),
          };
        },
      },
    },
  });
}

export async function exit(ctx) {
  /* Async teardown hook: awaited by both JS and C hosts before unloading. */
  await sleep(5);
  ctx.setMetric('telemetryFlushedSamples', lastSamples);
  ctx.log(`flushed ${lastSamples} samples on exit`);
}
