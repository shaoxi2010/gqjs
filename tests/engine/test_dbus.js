/* Comprehensive DBus & GVariant test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const BUS_NAME = `org.gumqjs.TestSvc${Process.getPid()}`;
  const OBJ_PATH = '/org/gumqjs/TestObj';
  const IFACE = 'org.gumqjs.TestIface';

  const XML = `<node>
    <interface name='${IFACE}'>
      <method name='EchoPrimitives'>
        <arg type='b' name='b' direction='in'/>
        <arg type='y' name='y' direction='in'/>
        <arg type='n' name='n' direction='in'/>
        <arg type='q' name='q' direction='in'/>
        <arg type='i' name='i' direction='in'/>
        <arg type='u' name='u' direction='in'/>
        <arg type='x' name='x' direction='in'/>
        <arg type='t' name='t' direction='in'/>
        <arg type='d' name='d' direction='in'/>
        <arg type='s' name='s' direction='in'/>
        <arg type='o' name='o' direction='in'/>
        <arg type='g' name='g' direction='in'/>
        <arg type='b' name='ob' direction='out'/>
        <arg type='y' name='oy' direction='out'/>
        <arg type='n' name='on' direction='out'/>
        <arg type='q' name='oq' direction='out'/>
        <arg type='i' name='oi' direction='out'/>
        <arg type='u' name='ou' direction='out'/>
        <arg type='x' name='ox' direction='out'/>
        <arg type='t' name='ot' direction='out'/>
        <arg type='d' name='od' direction='out'/>
        <arg type='s' name='os' direction='out'/>
        <arg type='o' name='oo' direction='out'/>
        <arg type='g' name='og' direction='out'/>
      </method>
      <method name='EchoComplex'>
        <arg type='ay' name='bytes' direction='in'/>
        <arg type='as' name='strs' direction='in'/>
        <arg type='ai' name='ints' direction='in'/>
        <arg type='a{sv}' name='dict' direction='in'/>
        <arg type='(su(bd))' name='tup' direction='in'/>
        <arg type='ay' name='obytes' direction='out'/>
        <arg type='as' name='ostrs' direction='out'/>
        <arg type='ai' name='oints' direction='out'/>
        <arg type='a{sv}' name='odict' direction='out'/>
        <arg type='(su(bd))' name='otup' direction='out'/>
      </method>
      <method name='AsyncDouble'>
        <arg type='i' name='x' direction='in'/>
        <arg type='i' name='res' direction='out'/>
      </method>
      <method name='SyncThrow'>
        <arg type='s' name='msg' direction='in'/>
        <arg type='s' name='res' direction='out'/>
      </method>
      <method name='AsyncReject'>
        <arg type='s' name='msg' direction='in'/>
        <arg type='s' name='res' direction='out'/>
      </method>
      <method name='TriggerSignal'>
        <arg type='s' name='tag' direction='in'/>
        <arg type='u' name='seq' direction='in'/>
      </method>
      <property name='ReadOnlyProp' type='s' access='read'/>
      <property name='MutableLevel' type='i' access='readwrite'/>
      <signal name='Pulse'>
        <arg type='s' name='tag'/>
        <arg type='u' name='seq'/>
      </signal>
    </interface>
  </node>`;

  const conn = await DBus.session();
  let mutableLevel = 50;

  const exportId = conn.exportObject(OBJ_PATH, XML, {
    [IFACE]: {
      methods: {
        EchoPrimitives(...args) { return args; },
        EchoComplex(bytes, strs, ints, dict, tup) { return [bytes, strs, ints, dict, tup]; },
        async AsyncDouble(x) {
          await new Promise(r => setTimeout(r, 10));
          return x * 2;
        },
        SyncThrow(msg) { throw new Error('SYNC_ERR:' + msg); },
        async AsyncReject(msg) {
          await new Promise(r => setTimeout(r, 10));
          throw new Error('ASYNC_ERR:' + msg);
        },
        TriggerSignal(tag, seq) {
          conn.emitSignal(null, OBJ_PATH, IFACE, 'Pulse', 'su', [tag, seq]);
        }
      },
      properties: {
        ReadOnlyProp: { get() { return 'fixed-hmi'; } },
        MutableLevel: {
          get() { return mutableLevel; },
          set(v) {
            if (v < 0 || v > 100)
              throw new Error('out of range');
            mutableLevel = v;
          }
        }
      }
    }
  });
  T.ok(typeof exportId === 'number' && exportId > 0);
  const nameId = await conn.ownName(BUS_NAME);
  T.ok(typeof nameId === 'number' && nameId > 0);

  T.test('DBus constructor guard, malformed XML, bad signature & missing target errors', async () => {
    T.throws(() => new DBusConnection());
    T.throws(() => conn.exportObject('/bad', '<not-valid-xml', {}));
    T.throws(() => conn.emitSignal(null, OBJ_PATH, IFACE, 'Pulse', 'INVALID_SIG!!!', []));
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncDouble', 'INVALID_SIG!!!', [1]));
    await T.rejects(() => conn.call('org.gumqjs.DoesNotExist999', '/', 'org.a.B', 'Missing'));
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'NoSuchMethod'));
    T.eq(conn.unsubscribeSignal(999999), false);
    T.eq(conn.unexportObject(999999), false);
    T.eq(conn.unownName(999999), false);
  });

  T.test('DBus daemon introspection: ListNames and NameHasOwner', async () => {
    const names = await conn.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
      'org.freedesktop.DBus', 'ListNames');
    T.ok(Array.isArray(names) && names.includes(BUS_NAME));

    const owned = await conn.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
      'org.freedesktop.DBus', 'NameHasOwner', 's', [BUS_NAME]);
    T.eq(owned, true);
  });

  T.test('GVariant full primitive type matrix round-trip (b,y,n,q,i,u,x,t,d,s,o,g)', async () => {
    const input = [
      true, 254, -12345, 54321, -1000000, 3000000000,
      -9000000000000, 9000000000000, 3.14159265,
      'hello-中文', '/org/gumqjs/Path', 'a{sv}',
    ];
    const out = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'EchoPrimitives',
      'bynqiu' + 'xtd' + 'sog', input);
    T.eq(out.length, 12);
    T.eq(out[0], true);
    T.eq(out[1], 254);
    T.eq(out[2], -12345);
    T.eq(out[3], 54321);
    T.eq(out[4], -1000000);
    T.eq(out[5], 3000000000);
    T.eq(out[6], -9000000000000);
    T.eq(out[7], 9000000000000);
    T.approx(out[8], 3.14159265, 1e-8);
    T.eq(out[9], 'hello-中文');
    T.eq(out[10], '/org/gumqjs/Path');
    T.eq(out[11], 'a{sv}');
  });

  T.test('GVariant complex types: zero-copy ay with NULs, arrays, a{sv}, nested tuples & empty arrays', async () => {
    const raw = new Uint8Array([0x00, 0x01, 0x00, 0xfe, 0xff]).buffer;
    const strs = ['one', 'two', '三'];
    const ints = [-5, 0, 42];
    const dict = { flag: true, count: 7, ratio: 2.5, label: 'ok' };
    const tup = ['head', 99, [false, 1.25]];

    const out = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'EchoComplex',
      'ayasaia{sv}(su(bd))', [raw, strs, ints, dict, tup]);
    T.ok(out[0] instanceof ArrayBuffer, 'ay must decode as zero-copy ArrayBuffer');
    T.bufEq(out[0], [0x00, 0x01, 0x00, 0xfe, 0xff]);
    T.deepEq(out[1], strs);
    T.deepEq(out[2], ints);
    T.deepEq(out[3], dict);
    T.deepEq(out[4], tup);

    const empty = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'EchoComplex',
      'ayasaia{sv}(su(bd))', [new ArrayBuffer(0), [], [], {}, ['', 0, [true, 0]]]);
    T.eq(empty[0].byteLength, 0);
    T.deepEq(empty[1], []);
    T.deepEq(empty[2], []);
    T.deepEq(empty[3], {});
  });

  T.test('DBus async Promise method & sync/async error propagation', async () => {
    const res = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncDouble', 'i', [21]);
    T.eq(res, 42);

    await T.rejects(
      () => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'SyncThrow', 's', ['kaboom']),
      /SYNC_ERR:kaboom/
    );
    await T.rejects(
      () => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncReject', 's', ['latefail']),
      /ASYNC_ERR:latefail/
    );
  });

  T.test('DBus Properties: Get, Set (writable + validation error + readonly error), GetAll', async () => {
    const ro = await conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'Get', 'ss', [IFACE, 'ReadOnlyProp']);
    T.eq(ro, 'fixed-hmi');

    const lvl0 = await conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'Get', 'ss', [IFACE, 'MutableLevel']);
    T.eq(lvl0, 50);

    await conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'Set', 'ssv', [IFACE, 'MutableLevel', 88]);
    const lvl1 = await conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'Get', 'ss', [IFACE, 'MutableLevel']);
    T.eq(lvl1, 88);

    await T.rejects(
      () => conn.call(BUS_NAME, OBJ_PATH,
        'org.freedesktop.DBus.Properties', 'Set', 'ssv', [IFACE, 'MutableLevel', 999]),
      /out of range/
    );
    await T.rejects(
      () => conn.call(BUS_NAME, OBJ_PATH,
        'org.freedesktop.DBus.Properties', 'Set', 'ssv', [IFACE, 'ReadOnlyProp', 'hack'])
    );

    const all = await conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'GetAll', 's', [IFACE]);
    T.deepEq(all, { ReadOnlyProp: 'fixed-hmi', MutableLevel: 88 });
  });

  T.test('DBus signals: subscribeSignal receives payloads, unsubscribeSignal stops delivery', async () => {
    const received = [];
    const subId = conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, (...args) => {
      received.push(args);
    });
    T.ok(subId > 0);

    await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['ping', 1]);
    await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['pong', 2]);
    await new Promise(r => setTimeout(r, 30));
    T.eq(received.length, 2);
    T.deepEq(received[0], [['ping', 1]]);
    T.deepEq(received[1], [['pong', 2]]);

    T.eq(conn.unsubscribeSignal(subId), true);
    T.eq(conn.unsubscribeSignal(subId), false);
    await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['ignored', 3]);
    await new Promise(r => setTimeout(r, 30));
    T.eq(received.length, 2);
  });

  T.test('DBus cleanup: unexportObject & unownName cleanly release resources', async () => {
    T.eq(conn.unexportObject(exportId), true);
    T.eq(conn.unexportObject(exportId), false);
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncDouble', 'i', [1]));

    T.eq(conn.unownName(nameId), true);
    T.eq(conn.unownName(nameId), false);
    await new Promise(r => setTimeout(r, 20));
    const owned = await conn.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
      'org.freedesktop.DBus', 'NameHasOwner', 's', [BUS_NAME]);
    T.eq(owned, false);
  });

  T.test('DBus hardening regressions (repeated session, o/g validation, nested v & empty XML)', async () => {
    /* P1-26: Repeated DBus.session() reuses wrapper cleanly */
    const conn2 = await DBus.session();
    T.eq(conn2, conn);

    /* P0-13: Invalid object path ('o') and signature ('g') reject cleanly */
    await T.rejects(() => conn.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
      'org.freedesktop.DBus', 'NameHasOwner', 'o', ['not_a_valid_path']));
    await T.rejects(() => conn.call('org.freedesktop.DBus', '/org/freedesktop/DBus',
      'org.freedesktop.DBus', 'NameHasOwner', 'g', ['((((invalid']));

    /* Reject empty introspection XML with 0 interfaces */
    T.throws(() => conn.exportObject('/com/gqjs/Empty', '<node></node>', {}));

    /* Variant nested array/object/ArrayBuffer & non-string-keyed dict a{is} */
    const regXml = `
      <node>
        <interface name="com.gqjs.Reg">
          <method name="EchoVar">
            <arg name="in" type="v" direction="in"/>
            <arg name="out" type="v" direction="out"/>
          </method>
          <method name="EchoIntDict">
            <arg name="in" type="a{is}" direction="in"/>
            <arg name="out" type="a{is}" direction="out"/>
          </method>
          <method name="EchoU64">
            <arg name="in" type="t" direction="in"/>
            <arg name="out" type="t" direction="out"/>
          </method>
          <method name="ThenableResolveThenThrow">
            <arg name="out" type="i" direction="out"/>
          </method>
          <method name="SlowEcho">
            <arg name="ms" type="i" direction="in"/>
            <arg name="out" type="i" direction="out"/>
          </method>
          <method name="EchoStruct">
            <arg name="pair" type="(su)" direction="in"/>
            <arg name="out" type="(su)" direction="out"/>
          </method>
          <method name="ThrowBadSurrogate">
            <arg name="out" type="s" direction="out"/>
          </method>
        </interface>
      </node>
    `;
    const regBus = `org.gumqjs.RegSvc${Process.getPid()}`;
    const regNameId = await conn.ownName(regBus);
    const regId = conn.exportObject('/com/gqjs/Reg', regXml, {
      EchoVar: v => v,
      EchoIntDict: d => d,
      EchoU64: v => v,
      ThenableResolveThenThrow: () => ({
        then(resolve) {
          resolve(77);
          throw new Error('POST_RESOLVE_THROW');
        },
      }),
      SlowEcho: async ms => {
        await sleep(ms);
        return ms;
      },
      EchoStruct: pair => pair,
      ThrowBadSurrogate: () => { throw new Error('bad\uD800surrogate\x00tail'); },
    });
    try {
      const arrOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoVar', 'v', [[1, 2, 3]]);
      T.deepEq(arrOut, [1, 2, 3]);

      const objOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoVar', 'v', [{ k: 'v', n: 7 }]);
      T.deepEq(objOut, { k: 'v', n: 7 });

      const dictOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoIntDict', 'a{is}', [{ 1: 'one', 2: 'two' }]);
      T.deepEq(dictOut, { 1: 'one', 2: 'two' });

      /* P1-2: Cyclic JS object in D-Bus 'v' rejects cleanly without stack overflow */
      const cyc = {};
      cyc.self = cyc;
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoVar', 'v', [cyc]), /nesting depth/);

      /* P1-5: DataView slice in D-Bus 'v' preserves exact byteOffset/byteLength */
      const dvBacking = new Uint8Array([0xAA, 0x01, 0x02, 0x03, 0xBB]);
      const dvSlice = new DataView(dvBacking.buffer, 1, 3);
      const dvOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoVar', 'v', [dvSlice]);
      T.bufEq(dvOut, [0x01, 0x02, 0x03]);

      /* P1-4: 64-bit uint64 BigInt > 2^63 + overflow rejection */
      const bigU64 = (1n << 63n) + 12345n;
      const gotU64 = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoU64', 't', [bigU64]);
      T.eq(gotU64, bigU64);
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoU64', 't', [1n << 64n]));
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoU64', 't', [-1n]));

      /* P0-8: Thenable that resolves synchronously then throws must not double-reply or UAF */
      const thOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'ThenableResolveThenThrow');
      T.eq(thOut, 77);

      /* P2: Embedded NUL in string rejected cleanly for D-Bus 's' */
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoVar', 'v', ['bad\0nul']), /NUL/);

      /* Up-front D-Bus identifier validation (never hang on g_return_if_fail) */
      await T.rejects(() => conn.call('not a bus', '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar'));
      await T.rejects(() => conn.call(regBus, 'not/a/path', 'com.gqjs.Reg', 'EchoVar'));
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'bad iface', 'EchoVar'));
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'bad.method'));
      await T.rejects(() => conn.ownName(':1.9999'));
      await T.rejects(() => conn.ownName('not a name'));
      T.throws(() => conn.subscribeSignal('bad sender', 'com.gqjs.Reg', 'Sig', '/com/gqjs/Reg', () => {}));
      T.throws(() => conn.subscribeSignal(null, 'bad iface', 'Sig', '/com/gqjs/Reg', () => {}));
      T.throws(() => conn.subscribeSignal(null, 'com.gqjs.Reg', 'bad.sig', '/com/gqjs/Reg', () => {}));
      T.throws(() => conn.subscribeSignal(null, 'com.gqjs.Reg', 'Sig', 'bad/path', () => {}));
      T.throws(() => conn.exportObject('bad/path', regXml, {}));
      T.throws(() => conn.emitSignal(null, 'bad/path', 'com.gqjs.Reg', 'Sig', null, null));
      T.throws(() => conn.emitSignal(null, '/com/gqjs/Reg', 'bad iface', 'Sig', null, null));
      T.throws(() => conn.emitSignal(null, '/com/gqjs/Reg', 'com.gqjs.Reg', 'bad.sig', null, null));

      /* D-Bus 'v' supports BigInt and rejects null/undefined */
      const bigVar = (1n << 63n) + 5n;
      T.eq(await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar', 'v', [bigVar]), bigVar);
      T.eq(await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar', 'v', [99n]), 99);
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar', 'v', [null]));
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar', 'v', [undefined]));
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'EchoVar', 'v', [() => {}]));

      /* Per-call AbortSignal & timeout on DBusConnection.call and DBus.session */
      const preDbus = await T.rejects(() => DBus.session({ signal: AbortSignal.abort('no-dbus') }));
      T.eq(preDbus, 'no-dbus');
      const callTimeout = await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg',
        'com.gqjs.Reg', 'SlowEcho', 'i', [300], { timeout: 25 }));
      T.ok(callTimeout instanceof Error && callTimeout.name === 'TimeoutError');
      /* Connection remains usable after single-call timeout */
      T.eq(await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg', 'SlowEcho', 'i', [5], { timeout: 2000 }), 5);

      /* Single-struct signature '(su)' works directly without manual outer parens */
      const stOut = await conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'EchoStruct', '(su)', [['item', 42]]);
      T.deepEq(stOut, ['item', 42]);

      /* Exported method throwing lone surrogate / NUL produces sanitized D-Bus error */
      await T.rejects(() => conn.call(regBus, '/com/gqjs/Reg', 'com.gqjs.Reg',
        'ThrowBadSurrogate'), /bad/);

      /* exportObject pre-validates XML interface/method names & signatures */
      T.throws(() => conn.exportObject('/com/gqjs/BadXml',
        '<node><interface name="bad iface"><method name="M"/></interface></node>', {}));
      T.throws(() => conn.exportObject('/com/gqjs/BadSig',
        '<node><interface name="com.gqjs.BadSig"><method name="M"><arg type="not_a_sig" direction="in"/></method></interface></node>', {}));
      T.eq(conn.unownName(999999), false);
    } finally {
      conn.unexportObject(regId);
      conn.unownName(regNameId);
    }
  });

  await T.run('test_dbus');
})();
