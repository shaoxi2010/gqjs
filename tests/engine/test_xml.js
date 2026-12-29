/* Comprehensive Xml (GMarkup-based) engine test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const tmpBase = Path.getTmpDir();
  const tag = `${Process.getPid()}_${System.getMonotonicTime()}`;
  const xmlPath = `${tmpBase}/gqjs_xml_${tag}.xml`;

  T.test('Xml.parse: D-Bus introspection, whitespace stripping, entities, CDATA, UTF-8', () => {
    const dbusXml = `<?xml version="1.0" encoding="UTF-8"?>
      <!-- D-Bus sample -->
      <node name="/org/example/Demo">
        <interface name="org.example.Demo">
          <method name="Echo">
            <arg name="in" type="s" direction="in"/>
            <arg name="out" type="s" direction="out"/>
          </method>
          <description>A &amp; B &lt; C &gt; &quot;D&quot; &apos;E&apos; &#65;&#x42; 中文</description>
          <raw><![CDATA[x < 1 && y > 2]]></raw>
        </interface>
      </node>`;

    const doc = Xml.parse(dbusXml);
    T.eq(doc.name, 'node');
    T.deepEq(doc.attributes, { name: '/org/example/Demo' });
    T.eq(doc.children.length, 1);

    const iface = Xml.find(doc, 'interface');
    T.ok(iface !== null);
    T.eq(iface.attributes.name, 'org.example.Demo');

    const method = Xml.find(iface, 'method');
    T.eq(method.attributes.name, 'Echo');
    const args = Xml.findAll(method, 'arg');
    T.eq(args.length, 2);
    T.eq(args[0].attributes.direction, 'in');
    T.eq(args[1].attributes.direction, 'out');

    /* Adjacent text + entities must coalesce into a single text child */
    const desc = Xml.find(iface, 'description');
    T.eq(desc.children.length, 1);
    T.eq(desc.children[0], 'A & B < C > "D" \'E\' AB 中文');

    const raw = Xml.find(iface, 'raw');
    T.eq(raw.children.length, 1);
    T.eq(raw.children[0], 'x < 1 && y > 2');
  });

  T.test('Xml.parse: mixed content, preserveWhitespace, ignoreQualified, and maxDepth', () => {
    const mixed = Xml.parse('<p>Hello <b>world</b>!</p>');
    T.deepEq(mixed, {
      name: 'p',
      attributes: {},
      children: [
        'Hello ',
        { name: 'b', attributes: {}, children: ['world'] },
        '!',
      ],
    });
    T.eq(Xml.textOf(mixed), 'Hello world!');
    T.eq(Xml.textOf('plain'), 'plain');
    T.eq(Xml.findAll(mixed).length, 1);
    T.eq(Xml.findAll(mixed)[0].name, 'b');
    T.eq(Xml.find(mixed, 'missing'), null);

    /* preserveWhitespace keeps indentation text nodes */
    const ws = Xml.parse('<a>\n  <b/>\n</a>', { preserveWhitespace: true });
    T.eq(ws.children.length, 3);
    T.eq(ws.children[0], '\n  ');
    T.eq(ws.children[1].name, 'b');
    T.eq(ws.children[2], '\n');

    /* ignoreQualified drops ns:prefixed tags and attributes */
    const nsDoc = Xml.parse(
      '<root ok="1" ns:skip="2"><ns:hidden><inner/></ns:hidden><keep>v</keep></root>',
      { ignoreQualified: true }
    );
    T.deepEq(nsDoc.attributes, { ok: '1' });
    T.eq(nsDoc.children.length, 1);
    T.eq(nsDoc.children[0].name, 'keep');

    /* maxDepth guard */
    T.eq(Xml.parse('<a><b><c/></b></a>', { maxDepth: 3 }).name, 'a');
    T.throws(() => Xml.parse('<a><b><c/></b></a>', { maxDepth: 2 }), /depth/i);
  });

  T.test('Xml.parse: __proto__ safety and malformed input rejection', () => {
    const protoDoc = Xml.parse('<item __proto__="safe" toString="ok" id="7"/>');
    T.eq(Object.getPrototypeOf(protoDoc.attributes), Object.prototype);
    T.eq(Object.prototype.hasOwnProperty.call(protoDoc.attributes, '__proto__'), true);
    T.eq(protoDoc.attributes['__proto__'], 'safe');
    T.eq(protoDoc.attributes.toString, 'ok');
    T.eq(protoDoc.attributes.id, '7');

    T.throws(() => Xml.parse(''));
    T.throws(() => Xml.parse('   \n\t  '));
    T.throws(() => Xml.parse('<!-- only comment -->'), /no root element/i);
    T.throws(() => Xml.parse('<a/><b/>'), /multiple root/i);
    T.throws(() => Xml.parse('oops <a/>'));
    T.throws(() => Xml.parse('<a><b></a>'));
    T.throws(() => Xml.parse('<a x="1" x="2"/>'), /duplicate attribute/i);
    T.throws(() => Xml.parse('<a\x00/>'), /NUL/i);
    T.throws(() => Xml.parse(123));
    T.throws(() => Xml.parse('<a/>', 'bad-opts'));
    T.throws(() => Xml.parse('<a/>', () => {}));
    T.throws(() => Xml.parse('<a/>', { preserveWhitespace: 'yes' }));
    T.throws(() => Xml.parse('<a/>', { maxDepth: 0 }));
    T.throws(() => Xml.parse('<a/>', { maxDepth: 1.5 }));
    T.throws(() => Xml.parse('<a/>', { maxDepth: NaN }));
    T.throws(() => Xml.parse('<a/>', { maxDepth: Infinity }));
    T.throws(() => Xml.parse('<a\uD800/>'));
  });

  T.test('Xml.parseFile: reads and parses XML directly from disk', () => {
    File.writeAllText(xmlPath, '<cfg version="2"><host>localhost</host></cfg>');
    try {
      const doc = Xml.parseFile(xmlPath);
      T.eq(doc.name, 'cfg');
      T.eq(doc.attributes.version, '2');
      T.eq(Xml.textOf(Xml.find(doc, 'host')), 'localhost');
      T.throws(() => Xml.parseFile('/nonexistent/gqjs/missing.xml'));
    } finally {
      if (Fs.exists(xmlPath))
        Fs.unlink(xmlPath);
    }
  });

  T.test('Xml.parseStream: events, passthrough, text coalescing, and callback exception propagation', () => {
    const events = [];
    Xml.parseStream(
      '<?xml version="1.0"?><!-- hdr --><root k="v">a&amp;b<![CDATA[c<d]]></root>',
      {
        startElement(name, attrs) { events.push(['start', name, attrs]); },
        text(txt) { events.push(['text', txt]); },
        endElement(name) { events.push(['end', name]); },
        passthrough(raw) { events.push(['pass', raw]); },
      }
    );

    T.deepEq(events, [
      ['pass', '<?xml version="1.0"?>'],
      ['pass', '<!-- hdr -->'],
      ['start', 'root', { k: 'v' }],
      ['text', 'a&bc<d'],
      ['end', 'root'],
    ]);

    /* treatCdataAsText: false delivers CDATA to passthrough verbatim */
    const cdataPass = [];
    Xml.parseStream(
      '<r><![CDATA[<raw>]]></r>',
      { passthrough(raw) { cdataPass.push(raw); } },
      { treatCdataAsText: false }
    );
    T.deepEq(cdataPass, ['<![CDATA[<raw>]]>']);

    /* User exception in callback aborts immediately and preserves original error type */
    let seenSecond = false;
    let caught = null;
    try {
      Xml.parseStream('<root><first/><second/></root>', {
        startElement(name) {
          if (name === 'first')
            throw new RangeError('abort-on-first');
          if (name === 'second')
            seenSecond = true;
        },
      });
    } catch (e) {
      caught = e;
    }
    T.ok(caught instanceof RangeError);
    T.eq(caught.message, 'abort-on-first');
    T.eq(seenSecond, false);

    /* Exceptions thrown from text, endElement, and passthrough propagate verbatim */
    T.throws(() => Xml.parseStream('<r>hi</r>', {
      text() { throw new TypeError('abort-text'); },
    }), /abort-text/);
    T.throws(() => Xml.parseStream('<r/>', {
      endElement() { throw new TypeError('abort-end'); },
    }), /abort-end/);
    T.throws(() => Xml.parseStream('<!-- c --><r/>', {
      passthrough() { throw new TypeError('abort-pass'); },
    }), /abort-pass/);

    T.throws(() => Xml.parseStream('<a/>', null));
    T.throws(() => Xml.parseStream('<a/>', () => {}));
    T.throws(() => Xml.parseStream('<a/>', { startElement: 42 }));
    T.throws(() => Xml.parseStream('<a x="1" x="2"/>', {}), /duplicate attribute/i);
  });

  T.test('Xml.stringify & Xml.escape: formatting, declaration, round-trip, and validation', () => {
    T.eq(Xml.escape('a < b & "c" \'d\' > e'), 'a &lt; b &amp; &quot;c&quot; &apos;d&apos; &gt; e');
    T.throws(() => Xml.escape('a\x00b'), /NUL/i);
    /* Verify SWAR NO_NUL detection across all 8 byte lanes and boundary ASCII bytes 0x01/0x7f */
    for (let lane = 0; lane < 8; lane++) {
      const s = 'a'.repeat(8 + lane) + '\x00' + 'b'.repeat(8 - lane);
      T.throws(() => Xml.escape(s), /NUL/i);
    }
    /* XML 1.0 rejects illegal C0 control chars (< 0x20 except \t, \n, \r) and U+FFFE/U+FFFF */
    T.throws(() => Xml.escape('\x01'), /control/i);
    T.throws(() => Xml.escape('\x1f'), /control/i);
    T.throws(() => Xml.escape('\uFFFE'), /XML 1\.0|noncharacter|illegal/i);
    T.throws(() => Xml.escape('\uFFFF'), /XML 1\.0|noncharacter|illegal/i);
    T.ok(Xml.escape('\t\n\r\x7f'.repeat(4)).length > 0);
    /* CDATA preserved when treatCdataAsText: false */
    const cdataDoc = Xml.parse('<r><![CDATA[<raw>&]]></r>', { treatCdataAsText: false });
    T.eq(cdataDoc.children.length, 1);
    T.eq(cdataDoc.children[0].cdata, '<raw>&');

    const tree = {
      name: 'config',
      attributes: {
        ver: 1,
        enabled: true,
        skipped: undefined,
        empty: null,
        special: 'a & "b" \'c\' <d>\n\tline2',
      },
      children: [
        { name: 'host', children: ['127.0.0.1'] },
        { name: 'port', children: [8080] },
        { name: 'empty' },
        { name: 'mixed', children: ['Hi ', { name: 'b', children: ['A & B'] }, '!'] },
      ],
    };

    const compact = Xml.stringify(tree);
    T.ok(compact.startsWith('<config '));
    T.ok(compact.includes('<empty/>'));
    T.ok(!compact.includes('skipped='));
    T.ok(!compact.includes('empty='));

    const pretty = Xml.stringify(tree, { indent: 2, declaration: true });
    T.ok(pretty.startsWith('<?xml version="1.0" encoding="UTF-8"?>\n<config '));
    T.ok(pretty.includes('\n  <host>127.0.0.1</host>\n'));
    T.ok(pretty.includes('\n  <mixed>Hi <b>A &amp; B</b>!</mixed>\n'));

    const nonSelfClosing = Xml.stringify({ name: 'br' }, { selfClosing: false });
    T.eq(nonSelfClosing, '<br></br>');

    /* Full lossless round-trip including attribute newlines/tabs and entities */
    const reparsed = Xml.parse(pretty);
    T.eq(reparsed.name, 'config');
    T.eq(reparsed.attributes.ver, '1');
    T.eq(reparsed.attributes.enabled, 'true');
    T.eq(reparsed.attributes.special, 'a & "b" \'c\' <d>\n\tline2');
    T.eq(Xml.textOf(Xml.find(reparsed, 'host')), '127.0.0.1');
    T.eq(Xml.textOf(Xml.find(reparsed, 'port')), '8080');
    T.deepEq(Xml.find(reparsed, 'empty').children, []);
    T.eq(Xml.textOf(Xml.find(reparsed, 'mixed')), 'Hi A & B!');

    /* Validation and cycle guards */
    T.throws(() => Xml.stringify(null));
    T.throws(() => Xml.stringify(function foo() {}));
    T.throws(() => Xml.stringify({ name: '' }));
    T.throws(() => Xml.stringify({ name: 'bad tag' }));
    T.throws(() => Xml.stringify({ name: 'a\u3000b' }));
    T.throws(() => Xml.stringify({ name: 'a', children: ['\uD800'] }), /UTF-8/i);
    T.throws(() => Xml.stringify({ name: 'a', attributes: { k: '\uD800' } }), /UTF-8/i);
    T.throws(() => Xml.stringify({ name: 'a', attributes: { 'a\u3000b': '1' } }));
    T.throws(() => Xml.escape('\uD800'), /UTF-8/i);
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: '<evil>' }), /spaces or tabs/i);
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: '\n' }), /spaces or tabs/i);
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: -1 }));
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: 1.5 }));
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: NaN }));
    T.throws(() => Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: Infinity }));
    T.eq(Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: '\t' }), '<a>\n\t<b/>\n</a>');
    T.eq(Xml.stringify({ name: 'a', children: [{ name: 'b' }] }, { indent: 40 }),
      `<a>\n${' '.repeat(32)}<b/>\n</a>`);
    T.throws(() => Xml.stringify({ name: 'a', attributes: () => {} }));
    T.throws(() => Xml.stringify({ name: 'a', attributes: { 'bad attr': '1' } }));
    T.throws(() => Xml.stringify({ name: 'a', attributes: { 'a\x00b': '1' } }));
    T.throws(() => Xml.stringify({ name: 'a', attributes: { k: {} } }));
    T.throws(() => Xml.stringify({ name: 'a', children: 'not-array' }));
    T.throws(() => Xml.stringify({ name: 'a', children: [function bar() {}] }));
    T.throws(() => Xml.find(() => {}, 'a'));
    T.throws(() => Xml.findAll(() => {}));
    T.throws(() => Xml.textOf(() => {}));

    /* Single-pass children snapshot prevents getter TOCTOU */
    let reads = 0;
    const getterChildren = new Array(1);
    Object.defineProperty(getterChildren, 0, {
      enumerable: true,
      get() {
        reads++;
        return reads === 1 ? { name: 'item', children: ['ok'] } : 'mutated';
      },
    });
    T.eq(Xml.stringify({ name: 'box', children: getterChildren }, { indent: 2 }),
      '<box>\n  <item>ok</item>\n</box>');
    T.eq(reads, 1);

    /* Unicode tag names, scalar textOf symmetry, and NUL-safe find/findAll matching */
    const unicodeXml = Xml.stringify({ name: '配置', children: [{ name: '端口', children: [8080, true] }] });
    const parsedUni = Xml.parse(unicodeXml);
    T.eq(parsedUni.name, '配置');
    T.eq(Xml.textOf({ name: '端口', children: [8080, '-', true] }), '8080-true');
    T.eq(Xml.textOf(42), '42');
    T.eq(Xml.textOf(false), 'false');
    const nulTree = { name: 'r', children: [{ name: 'a\x00b' }] };
    T.eq(Xml.find(nulTree, 'a'), null);
    T.ok(Xml.find(nulTree, 'a\x00b') !== null);
    T.deepEq(Xml.findAll(nulTree, 'a'), []);
    T.eq(Xml.findAll(nulTree, 'a\x00b').length, 1);

    const cyclic = { name: 'loop', children: [] };
    cyclic.children.push(cyclic);
    T.throws(() => Xml.stringify(cyclic, { maxDepth: 8 }), /depth/i);
    T.throws(() => Xml.textOf(cyclic), /depth/i);

    /* Sparse array length cap, parseStream single-root & duplicate-attr checks, C0 control rejection & textOf maxDepth */
    const sparse = [];
    sparse.length = 0x7fffffff;
    T.throws(() => Xml.stringify({ name: 'r', children: sparse }), /maximum length/i);
    T.throws(() => Xml.find({ name: 'r', children: sparse }, 'a'), /maximum length/i);
    T.throws(() => Xml.findAll({ name: 'r', children: sparse }), /maximum length/i);

    T.throws(() => Xml.parseStream('<!-- comment only -->', {}));
    T.throws(() => Xml.parseStream('<a/><b/>', {}));
    T.throws(() => Xml.parseStream('<a k="1" k="2"/>', {}));

    T.throws(() => Xml.stringify({ name: 'a', children: ['bad\x01ctrl'] }));
    T.throws(() => Xml.stringify({ name: 'a', attributes: { k: 'bad\x08ctrl' } }));
    T.throws(() => Xml.textOf({ name: 'a', children: [{ name: 'b', children: [{ name: 'c', children: ['x'] }] }] }, { maxDepth: 2 }), /depth/i);
  });

  await T.run('test_xml');
})();
