/* Standalone global Variant (GVariant) engine test suite (no D-Bus required) */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  T.test('Variant construction, fail-fast validation, scalars & equality', () => {
    T.eq(typeof Variant, 'function');

    const vU = new Variant('u', 77);
    T.eq(vU.type, 'u');
    T.eq(vU.isContainer, false);
    T.eq(vU.length, 0);
    T.eq(vU.unpack(), 77);
    T.eq(vU.toString(), 'uint32 77');
    T.eq(vU.toString(false), '77');
    T.eq(vU.equals(new Variant('u', 77)), true);
    T.eq(vU.equals(new Variant('i', 77)), false);
    T.eq(vU.equals(77), false);

    T.throws(() => Variant('u', 1));
    T.throws(() => new Variant('', 1));
    T.throws(() => new Variant('ss', ['a', 'b']));
    T.throws(() => new Variant('(((', 1));
    T.throws(() => new Variant('a*', []));
    /* Fail-fast value validation at construction time */
    T.throws(() => new Variant('u', -1));
    T.throws(() => new Variant('y', 256));
    T.throws(() => new Variant('o', 'not/a/path'));
    T.throws(() => new Variant('g', 'not a sig'));
    T.throws(() => vU.getChild(0));
    T.throws(() => vU.children());
    T.throws(() => [...vU]);
  });

  T.test('Variant Maybe types (ms, mv, mms) and recursive Variant nesting', () => {
    const vMaybeNull = new Variant('ms', null);
    T.eq(vMaybeNull.type, 'ms');
    T.eq(vMaybeNull.isContainer, true);
    T.eq(vMaybeNull.length, 0);
    T.eq(vMaybeNull.unpack(), null);

    const vMaybeVal = new Variant('ms', 'present');
    T.eq(vMaybeVal.length, 1);
    T.eq(vMaybeVal.getChild(0).type, 's');
    T.eq(vMaybeVal.getChild(0).unpack(), 'present');

    /* Regression: Maybe wrapping Variant ('mv') and nested Maybe ('mms') */
    const vMaybeVar = new Variant('mv', new Variant('u', 42));
    T.eq(vMaybeVar.type, 'mv');
    T.eq(vMaybeVar.length, 1);
    T.eq(vMaybeVar.getChild(0).type, 'v');
    T.eq(vMaybeVar.getChild(0).getChild(0).type, 'u');
    T.eq(vMaybeVar.unpack(), 42);

    const vNestedMaybe = new Variant('mms', new Variant('s', 'hi'));
    T.eq(vNestedMaybe.type, 'mms');
    T.eq(vNestedMaybe.length, 1);
    T.eq(vNestedMaybe.getChild(0).type, 'ms');
    T.eq(vNestedMaybe.unpack(), 'hi');

    const vJustNothing = new Variant('mms', new Variant('ms', null));
    T.eq(vJustNothing.type, 'mms');
    T.eq(vJustNothing.length, 1);
    T.eq(vJustNothing.getChild(0).length, 0);
    T.eq(vJustNothing.unpack(), null);

    /* Type mismatch inside Maybe still fails cleanly */
    T.throws(() => new Variant('ms', new Variant('u', 1)), /expected GVariant type 's', got Variant\('u'\)/);
  });

  T.test('Variant containers: tuple, dict entry, a{sv} lookup & Symbol.iterator', () => {
    const vEmpty = new Variant('()', []);
    T.eq(vEmpty.type, '()');
    T.eq(vEmpty.isContainer, true);
    T.eq(vEmpty.length, 0);
    T.deepEq(vEmpty.unpack(), []);

    const vTup = new Variant('(su)', ['led', 80]);
    T.eq(vTup.type, '(su)');
    T.eq(vTup.length, 2);
    T.eq(vTup.getChild(0).type, 's');
    T.eq(vTup.getChild(1).type, 'u');
    T.eq(vTup.getChild(1).unpack(), 80);
    T.deepEq(vTup.children().map(c => c.type), ['s', 'u']);
    T.deepEq([...vTup].map(c => c.unpack()), ['led', 80]);
    T.throws(() => vTup.getChild(2));
    T.throws(() => vTup.lookup('k'));

    const vDict = new Variant('a{sv}', {
      brightness: new Variant('u', 80),
      dns: new Variant('as', ['1.1.1.1', '8.8.8.8']),
    });
    const lookedB = vDict.lookup('brightness');
    T.ok(lookedB instanceof Variant && lookedB.type === 'u' && lookedB.unpack() === 80);
    const lookedDns = vDict.lookup('dns');
    T.ok(lookedDns instanceof Variant && lookedDns.type === 'as');
    T.deepEq(lookedDns.unpack(), ['1.1.1.1', '8.8.8.8']);
    T.eq(vDict.lookup('missing'), null);

    const vEntry = vDict.getChild(0);
    T.eq(vEntry.type, '{sv}');
    T.eq(vEntry.unpack().length, 2);
    const explicitEntry = new Variant('{su}', ['k', 9]);
    T.deepEq(explicitEntry.unpack(), ['k', 9]);
  });

  T.test('Variant.from (no double-boxing), toBytes/fromBytes, parse & ES6 subclassing', () => {
    const vU = new Variant('u', 77);
    const inferred = Variant.from({ a: 1, b: new Variant('u', 2) });
    T.eq(inferred.type, 'a{sv}');
    T.eq(inferred.lookup('b').type, 'u');
    T.eq(Variant.from(vU).equals(vU), true);
    T.throws(() => Variant.from(null));

    /* Regression: Variant.from must not double-box already-'v' Variant in objects or arrays */
    const alreadyBoxed = new Variant('v', new Variant('u', 42));
    const dictFrom = Variant.from({ x: alreadyBoxed });
    T.eq(dictFrom.type, 'a{sv}');
    T.eq(dictFrom.lookup('x').type, 'u');
    T.eq(dictFrom.lookup('x').unpack(), 42);

    const arrFrom = Variant.from([alreadyBoxed]);
    T.eq(arrFrom.type, 'av');
    T.eq(arrFrom.getChild(0).type, 'v');
    T.eq(arrFrom.getChild(0).getChild(0).type, 'u');
    T.eq(arrFrom.getChild(0).getChild(0).unpack(), 42);

    const serialized = dictFrom.toBytes();
    T.ok(serialized instanceof ArrayBuffer && serialized.byteLength > 0);
    const restored = Variant.fromBytes('a{sv}', serialized);
    T.eq(restored.equals(dictFrom), true);
    T.eq(restored.lookup('x').type, 'u');

    const parsed = Variant.parse(null, "{'k': <uint32 42>}");
    T.eq(parsed.type, 'a{sv}');
    T.eq(parsed.lookup('k').type, 'u');
    T.eq(parsed.lookup('k').unpack(), 42);
    T.eq(T.throws(() => Variant.parse('u', 'not_a_number')).code, 'PARSE');

    class SubVariant extends Variant {}
    const subV = new SubVariant('q', 123);
    T.ok(subV instanceof SubVariant && subV instanceof Variant && subV.type === 'q');
  });

  await T.run('test_variant');
})();
