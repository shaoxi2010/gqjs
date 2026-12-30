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
      <property name='UintProp' type='u' access='readwrite'/>
      <signal name='Pulse'>
        <arg type='s' name='tag'/>
        <arg type='u' name='seq'/>
      </signal>
    </interface>
  </node>`;

  const conn = await DBus.session();
  let mutableLevel = 50;
  let uintProp = 10;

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
        },
        UintProp: {
          get() { return uintProp; },
          set(v) {
            if (v > 200) {
              const e = new Error('uint out of range');
              e.dbusName = 'org.freedesktop.DBus.Error.InvalidArgs';
              throw e;
            }
            uintProp = v;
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
    T.deepEq(all, { ReadOnlyProp: 'fixed-hmi', MutableLevel: 88, UintProp: 10 });
  });

  T.test('DBus signals: subscribeSignal delivers payload + meta, arg0 filtering & unsubscribeSignal', async () => {
    const received = [];
    const subId = conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, (payload, meta) => {
      received.push({ payload, meta });
    });
    const filtered = [];
    const arg0SubId = conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, (payload, meta) => {
      filtered.push({ payload, meta });
    }, { arg0: 'ping' });
    const nsFiltered = [];
    const nsSubId = conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, payload => {
      nsFiltered.push(payload);
    }, { arg0: 'org.demo', matchArg0Namespace: true });

    try {
      T.ok(subId > 0 && arg0SubId > 0 && nsSubId > 0);
      T.ok(typeof conn.uniqueName === 'string' && conn.uniqueName.startsWith(':'));
      T.eq(conn.isClosed, false);

      await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['ping', 1]);
      await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['pong', 2]);
      await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['org.demo.Child', 3]);
      await new Promise(r => setTimeout(r, 40));

      T.eq(received.length, 3);
      T.deepEq(received[0].payload, ['ping', 1]);
      T.eq(received[0].meta.sender, conn.uniqueName);
      T.eq(received[0].meta.path, OBJ_PATH);
      T.eq(received[0].meta.iface, IFACE);
      T.eq(received[0].meta.member, 'Pulse');
      T.deepEq(received[1].payload, ['pong', 2]);

      T.eq(filtered.length, 1);
      T.deepEq(filtered[0].payload, ['ping', 1]);

      T.eq(nsFiltered.length, 1);
      T.deepEq(nsFiltered[0], ['org.demo.Child', 3]);

      /* Option validation */
      T.throws(() => conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, () => {}, { matchArg0Namespace: true }));
      T.throws(() => conn.subscribeSignal(null, IFACE, 'Pulse', OBJ_PATH, () => {}, {
        arg0: 'org.demo', matchArg0Namespace: true, matchArg0Path: true,
      }));
    } finally {
      conn.unsubscribeSignal(nsSubId);
      conn.unsubscribeSignal(arg0SubId);
      T.eq(conn.unsubscribeSignal(subId), true);
      T.eq(conn.unsubscribeSignal(subId), false);
    }

    await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'TriggerSignal', 'su', ['ignored', 4]);
    await new Promise(r => setTimeout(r, 30));
    T.eq(received.length, 3);
  });

  T.test('DBus + Variant explicit typing, wire compatibility, custom err.dbusName, call flags & gumqjs/dbus.js proxy', async () => {
    const { DBusProxy, DBusError, emitPropertiesChanged } = await import('gumqjs/dbus.js');

    /* DBus.variant is removed in favor of global foundational Variant class */
    T.eq(typeof DBus.variant, 'undefined');
    T.eq(typeof Variant, 'function');

    /* Set uint32 property via explicit Variant('u', ...) & verify custom dbusName error */
    await conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'UintProp', new Variant('u', 77)]);
    T.eq(await conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Get', 'ss',
      [IFACE, 'UintProp']), 77);

    /* Already-boxed Variant('v', Variant('u', 79)) passes to 'v' without double-boxing */
    await conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'UintProp', new Variant('v', new Variant('u', 79))]);
    T.eq(await conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Get', 'ss',
      [IFACE, 'UintProp']), 79);

    /* Typed slot accepts matching Variant zero-copy and rejects mismatched Variant */
    T.eq(await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncDouble', 'i', [new Variant('i', 21)]), 42);
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'AsyncDouble', 'i', [new Variant('u', 21)]),
      /expected GVariant type 'i', got Variant\('u'\)/);

    /* Regression: GVariant-only types (Maybe 'm*', empty nested tuple '()') rejected at D-Bus boundary */
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'UintProp', new Variant('ms', null)]), /unsupported by the D-Bus wire protocol/);
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, 'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'UintProp', new Variant('()', [])]), /unsupported by the D-Bus wire protocol/);
    await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH, IFACE, 'EchoComplex',
      'ayasaia{sv}(su(bd))',
      [new ArrayBuffer(0), [], [], Variant.from({ bad: null }), ['a', 1, [true, 0.5]]]),
      /unsupported by the D-Bus wire protocol/);
    T.throws(() => conn.emitSignal(null, OBJ_PATH, IFACE, 'Pulse', 'v', [new Variant('ms', 'nope')]),
      /unsupported by the D-Bus wire protocol/);

    const propErr = await T.rejects(() => conn.call(BUS_NAME, OBJ_PATH,
      'org.freedesktop.DBus.Properties', 'Set', 'ssv',
      [IFACE, 'UintProp', new Variant('u', 999)]));
    T.eq(propErr.dbusName, 'org.freedesktop.DBus.Error.InvalidArgs');
    T.eq(propErr.message, 'uint out of range');

    /* Explicit Variant inside a{sv} (as, y, q, t, o) */
    const typedDict = {
      u32: new Variant('u', 123),
      strs: new Variant('as', ['1.1.1.1', '8.8.8.8']),
      byteVal: new Variant('y', 250),
      u16: new Variant('q', 60000),
      pathVal: new Variant('o', '/org/gumqjs/Ok'),
      u64: new Variant('t', (1n << 63n) + 7n),
    };
    const echoRes = await conn.call(BUS_NAME, OBJ_PATH, IFACE, 'EchoComplex',
      'ayasaia{sv}(su(bd))',
      [new ArrayBuffer(0), [], [], typedDict, ['a', 1, [true, 0.5]]],
      { noAutoStart: true });
    T.eq(echoRes[3].u32, 123);
    T.deepEq(echoRes[3].strs, ['1.1.1.1', '8.8.8.8']);
    T.eq(echoRes[3].byteVal, 250);
    T.eq(echoRes[3].u16, 60000);
    T.eq(echoRes[3].pathVal, '/org/gumqjs/Ok');
    T.eq(echoRes[3].u64, (1n << 63n) + 7n);

    /* Call nonexistent service: default gets ServiceUnknown; noAutoStart: true gets NameHasNoOwner */
    const missingDefaultErr = await T.rejects(() => conn.call(
      'org.gumqjs.NoSuchService999', '/', 'org.a.B', 'M'
    ));
    T.eq(missingDefaultErr.dbusName, 'org.freedesktop.DBus.Error.ServiceUnknown');

    const missingNoStartErr = await T.rejects(() => conn.call(
      'org.gumqjs.NoSuchService999', '/', 'org.a.B', 'M', null, null,
      { noAutoStart: true }
    ));
    T.eq(missingNoStartErr.dbusName, 'org.freedesktop.DBus.Error.NameHasNoOwner');

    /* Server custom DBusError propagation (sync throw, async reject, invalid fallback) + DBusProxy */
    const errBus = `org.gumqjs.ErrSvc${Process.getPid()}`;
    const errIface = 'org.gumqjs.ErrIface';
    const errPath = '/org/gumqjs/ErrObj';
    const errXml = `<node><interface name="${errIface}">
      <method name="SyncCustom"><arg type="s" direction="out"/></method>
      <method name="AsyncCustom"><arg type="s" direction="out"/></method>
      <method name="BadNameErr"><arg type="s" direction="out"/></method>
      <method name="BadMaybeReply"><arg type="v" direction="out"/></method>
      <property name="Level" type="u" access="readwrite"/>
      <property name="FailGet" type="s" access="read"/>
      <property name="BadMaybeProp" type="a{sv}" access="read"/>
    </interface></node>`;
    let level = 15;
    const errExpId = conn.exportObject(errPath, errXml, {
      [errIface]: {
        methods: {
          SyncCustom() { throw new DBusError('org.mcgs.Error.Busy', 'device busy'); },
          async AsyncCustom() {
            await sleep(5);
            throw new DBusError('org.mcgs.Error.NotSupported', 'feature disabled');
          },
          BadNameErr() {
            const e = new Error('fallback msg');
            e.dbusName = 'not a valid dbus name';
            throw e;
          },
          BadMaybeReply() { return new Variant('ms', null); },
        },
        properties: {
          Level: {
            get: () => level,
            set: v => {
              level = v;
              emitPropertiesChanged(conn, errPath, errIface, { Level: new Variant('u', level) });
            },
          },
          FailGet: {
            get() { throw new DBusError('org.mcgs.Error.Offline', 'sensor offline'); },
          },
          BadMaybeProp: {
            get() { return Variant.from({ bad: null }); },
          },
        },
      },
    });
    const errNameId = await conn.ownName(errBus);
    const proxy = new DBusProxy(conn, errBus, errPath, errIface, { timeout: 2000, noAutoStart: true });
    try {
      const e1 = await T.rejects(() => proxy.call('SyncCustom'));
      T.eq(e1.dbusName, 'org.mcgs.Error.Busy');
      T.eq(e1.message, 'device busy');

      const e2 = await T.rejects(() => proxy.call('AsyncCustom'));
      T.eq(e2.dbusName, 'org.mcgs.Error.NotSupported');
      T.eq(e2.message, 'feature disabled');

      const e3 = await T.rejects(() => proxy.call('BadNameErr'));
      T.eq(e3.dbusName, 'org.gumqjs.Error.Failed');
      T.eq(e3.message, 'fallback msg');

      const e4 = await T.rejects(() => proxy.get('FailGet'));
      T.eq(e4.dbusName, 'org.mcgs.Error.Offline');
      T.eq(e4.message, 'sensor offline');

      /* Regression: server returning Maybe Variant in reply/property fails cleanly instead of hanging */
      const e5 = await T.rejects(() => proxy.call('BadMaybeReply'));
      T.eq(e5.dbusName, 'org.gumqjs.Error.Marshal');
      await T.rejects(() => proxy.get('BadMaybeProp'), /unsupported by the D-Bus wire protocol/);

      /* Regression: DBusProxy constructor validation, omitted/null defaultOptions, AbortSignal & async rejection */
      T.throws(() => new DBusProxy(conn, '', errPath, errIface));
      const defaultProxy = new DBusProxy(conn, errBus, errPath, errIface);
      try {
        T.eq(await defaultProxy.get('Level'), 15);
      } finally {
        defaultProxy.dispose();
      }
      const abortedProxy = new DBusProxy(conn, errBus, errPath, errIface, AbortSignal.abort('proxy-aborted'));
      const abortReason = await T.rejects(() => abortedProxy.get('Level'));
      T.eq(abortReason, 'proxy-aborted');

      /* null options accepted & function options rejected with TypeError on DBus async APIs */
      T.eq(await DBus.session(null), conn);
      const nullOptBus = `org.gumqjs.NullOpt${Process.getPid()}`;
      const nullOptId = await conn.ownName(nullOptBus, null);
      T.eq(conn.unownName(nullOptId), true);
      const fn = () => {};
      T.ok((await T.rejects(() => DBus.session(fn))) instanceof TypeError);
      T.ok((await T.rejects(() => conn.call(errBus, errPath, errIface, 'SyncCustom', null, null, fn))) instanceof TypeError);
      T.ok((await T.rejects(() => conn.ownName(nullOptBus, fn))) instanceof TypeError);

      const badSetP = proxy.set('Level', -1, 'u');
      T.ok(badSetP instanceof Promise, 'proxy.set invalid Variant should reject asynchronously');
      await T.rejects(() => badSetP);
      const badOptsP = proxy.call('SyncCustom', null, null, 123);
      T.ok(badOptsP instanceof Promise, 'proxy.call invalid options should reject asynchronously');
      await T.rejects(() => badOptsP);

      /* DBusProxy get/set/getAll/introspect + onPropertiesChanged */
      const propChanges = [];
      const hProps = proxy.onPropertiesChanged((changed, invalidated, meta) => {
        propChanges.push({ changed, invalidated, meta });
      });
      T.eq(await proxy.get('Level'), 15);
      await proxy.set('Level', 64, 'u');
      T.eq(await proxy.get('Level'), 64);
      const xmlOut = await proxy.introspect();
      T.ok(typeof xmlOut === 'string' && xmlOut.includes(errIface));
      await sleep(30);
      T.eq(propChanges.length, 1);
      T.deepEq(propChanges[0].changed, { Level: 64 });
      T.deepEq(propChanges[0].invalidated, []);
      T.eq(propChanges[0].meta.path, errPath);
      T.eq(hProps.isCancelled, false);
      proxy.dispose();
      T.eq(hProps.isCancelled, true);
    } finally {
      proxy.dispose();
      conn.unexportObject(errExpId);
      conn.unownName(errNameId);
    }
  });

  T.test('DBus watchName/unwatchName & ownName Node.js exclusive defaults + replacement onLost', async () => {
    const watchBus = `org.gumqjs.WatchSvc${Process.getPid()}`;
    const watchEvents = [];
    let onAppearedRes, onVanishedRes;
    const appearedP = new Promise(r => { onAppearedRes = r; });
    let vanishedCount = 0;
    const vanishedAfterP = new Promise(r => { onVanishedRes = r; });

    const wid = conn.watchName(watchBus, {
      onAppeared(name, owner) {
        watchEvents.push({ type: 'appeared', name, owner });
        onAppearedRes({ name, owner });
      },
      onVanished(name) {
        watchEvents.push({ type: 'vanished', name });
        vanishedCount++;
        if (vanishedCount >= 2)
          onVanishedRes(name);
      },
    });
    T.ok(wid > 0);
    T.throws(() => conn.watchName(':1.999', { onVanished() {} }));
    T.throws(() => conn.watchName(watchBus, {}));

    /* Acquire exclusively (default NONE), verify appeared, then release and verify vanished */
    await sleep(20);
    const ownedId = await conn.ownName(watchBus);
    const appInfo = await appearedP;
    T.eq(appInfo.name, watchBus);
    T.eq(appInfo.owner, conn.uniqueName);
    T.eq(conn.unownName(ownedId), true);
    await vanishedAfterP;
    T.eq(conn.unwatchName(wid), true);
    T.eq(conn.unwatchName(wid), false);

    /* Cross-process ownName semantics: default exclusive rejects second owner with EADDRINUSE;
     * allowReplacement + replace steals name and fires onLost(name) in first owner. */
    const gqjsBin = File.readAllText('/proc/self/cmdline').split('\0')[0];
    const raceBus = `org.gumqjs.RaceSvc${Process.getPid()}`;
    const exclId = await conn.ownName(raceBus);
    try {
      const denyRes = await Subprocess.exec([
        gqjsBin, 'eval',
        `(async () => { const c = await DBus.session(); try { await c.ownName(${JSON.stringify(raceBus)}); console.log('STOLE'); } catch (e) { console.log('ERR:' + e.code); } })()`,
      ]);
      T.eq(denyRes.status, 0);
      T.eq(denyRes.stdout.trim(), 'ERR:EADDRINUSE');
    } finally {
      conn.unownName(exclId);
    }

    let lostResolve;
    const lostP = new Promise(r => { lostResolve = r; });
    await conn.ownName(raceBus, {
      allowReplacement: true,
      onLost(name) { lostResolve(name); },
    });
    const stealRes = await Subprocess.exec([
      gqjsBin, 'eval',
      `(async () => { const c = await DBus.session(); const id = await c.ownName(${JSON.stringify(raceBus)}, { replace: true }); console.log('REPLACED'); c.unownName(id); })()`,
    ]);
    T.eq(stealRes.status, 0);
    T.eq(stealRes.stdout.trim(), 'REPLACED');
    const lostTimeoutAc = new AbortController();
    let lostName;
    try {
      lostName = await Promise.race([
        lostP,
        sleep(2000, { signal: lostTimeoutAc.signal }).then(
          () => { throw new Error('onLost did not fire'); },
          () => new Promise(() => {}),
        ),
      ]);
    } finally {
      lostTimeoutAc.abort();
    }
    T.eq(lostName, raceBus);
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
        'com.gqjs.Reg', 'SlowEcho', 'i', [120], { timeout: 25 }));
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

      /* P1-21/22: ownName cancellation (pre-aborted + live JS-thread timeout/abort), Object.prototype isolation, DBus.currentInvocation, plain error .message, 'v' property */
      const abortedOwn = await T.rejects(() => conn.ownName(
        `org.gumqjs.AbortOwn${Process.getPid()}`, { signal: AbortSignal.abort('own-aborted') }));
      T.eq(abortedOwn, 'own-aborted');

      /* Regression for Carbon P0: live JS-thread AbortController while ownName is in-flight must NOT deadlock */
      const liveAc = new AbortController();
      const liveOwnP = conn.ownName(
        `org.gumqjs.LiveAbort${Process.getPid()}`, { signal: liveAc.signal });
      liveAc.abort('own-live-abort');
      const liveRes = await liveOwnP.then(
        id => { conn.unownName(id); return { ok: true, id }; },
        err => ({ ok: false, err }),
      );
      T.eq(liveRes.ok, false);
      T.eq(liveRes.err, 'own-live-abort');

      const secXml = `<node><interface name="com.gqjs.Sec">
        <method name="toString"><arg type="s" direction="out"/></method>
        <method name="WhoCalled"><arg type="s" direction="out"/></method>
        <method name="ThrowPlain"><arg type="s" direction="out"/></method>
        <method name="BadThenThrow"><arg type="s" direction="out"/></method>
        <method name="BadThenUnexportThrow"><arg type="s" direction="out"/></method>
        <method name="BadThenUnexportPlain"><arg type="s" direction="out"/></method>
        <property name="AnyProp" type="v" access="readwrite"/>
      </interface></node>`;
      let anyPropVal = new Variant('i', 7);
      let tmpUnexpId = 0;
      const secId = conn.exportObject('/com/gqjs/Sec', secXml, {
        'com.gqjs.Sec': {
          methods: {
            WhoCalled() {
              const ic = DBus.currentInvocation;
              return `${ic.sender}|${ic.path}|${ic.iface}|${ic.member}`;
            },
            ThrowPlain() {
              throw { dbusName: 'org.gumqjs.Error.PlainObj', message: 'plain obj reason' };
            },
            BadThenThrow() {
              return { get then() { throw new Error('then getter boom'); } };
            },
            BadThenUnexportThrow() {
              return { get then() { conn.unexportObject(tmpUnexpId); throw new Error('after unexport'); } };
            },
            BadThenUnexportPlain() {
              return { get then() { conn.unexportObject(tmpUnexpId); return undefined; } };
            },
          },
          properties: {
            AnyProp: {
              get: () => anyPropVal,
              set: v => { anyPropVal = new Variant('i', v); },
            },
          },
        },
      });
      try {
        T.eq(DBus.currentInvocation, null);
        const protoErr = await T.rejects(() => conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'toString'));
        T.eq(protoErr.dbusName, 'org.freedesktop.DBus.Error.UnknownMethod');

        const who = await conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'WhoCalled');
        T.eq(who, `${conn.uniqueName}|/com/gqjs/Sec|com.gqjs.Sec|WhoCalled`);
        T.eq(DBus.currentInvocation, null);

        const plainErr = await T.rejects(() => conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'ThrowPlain'));
        T.eq(plainErr.dbusName, 'org.gumqjs.Error.PlainObj');
        T.eq(plainErr.message, 'plain obj reason');

        /* Custom thenable getter throwing must fail cleanly without UAF */
        const thenErr = await T.rejects(() => conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'BadThenThrow'));
        T.ok(String(thenErr.message).includes('then getter boom'));

        /* DBusProxy.set with 'v' property uses nested v-in-v boxing cleanly; using auto-disposes */
        const { DBusProxy } = await import('gumqjs/dbus.js');
        let subHandle;
        {
          using secProxy = new DBusProxy(conn, regBus, '/com/gqjs/Sec', 'com.gqjs.Sec');
          subHandle = secProxy.onSignal('NoSuchSig', () => {});
          T.eq(subHandle.isCancelled, false);
          T.eq(await secProxy.get('AnyProp'), 7);
          await secProxy.set('AnyProp', 123, 'v');
          T.eq(await secProxy.get('AnyProp'), 123);
        }
        T.eq(subHandle.isCancelled, true);

        /* Unexport inside get then() must not crash, double-reply, or leak */
        tmpUnexpId = secId;
        const unexpErr1 = await T.rejects(() => conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'BadThenUnexportThrow'));
        T.eq(unexpErr1.dbusName, 'org.gumqjs.Error.Failed');
        T.ok(String(unexpErr1.message).includes('after unexport'));

        const secId2 = conn.exportObject('/com/gqjs/Sec', secXml, {
          'com.gqjs.Sec': {
            methods: {
              BadThenUnexportPlain() {
                return { get then() { conn.unexportObject(secId2); return undefined; } };
              },
            },
          },
        });
        const unexpErr2 = await T.rejects(() => conn.call(regBus, '/com/gqjs/Sec', 'com.gqjs.Sec', 'BadThenUnexportPlain'));
        T.eq(unexpErr2.dbusName, 'org.gumqjs.Error.Marshal');
      } finally {
        conn.unexportObject(secId);
      }
    } finally {
      conn.unexportObject(regId);
      conn.unownName(regNameId);
    }
  });

  await T.run('test_dbus');
})();
