/* Comprehensive SqliteDatabase & SqliteStatement test suite */

(async () => {
  const testDir = Process.getenv('GQJS_TEST_DIR') || 'tests/engine';
  const T = await Script.load('/assert.js', File.readAllText(testDir + '/assert.js'));

  const dbPath = `${Path.getTmpDir()}/gqjs_sql_${Process.getPid()}_${System.getMonotonicTime()}.db`;

  T.test('SqliteDatabase in-memory CRUD, all bind types, metadata, reset & statement errors', () => {
    T.throws(() => new SqliteDatabase());

    const db = SqliteDatabase.open(':memory:');
    db.exec(
      'CREATE TABLE items (' +
      '  id INTEGER PRIMARY KEY,' +
      '  name TEXT,' +
      '  ratio REAL,' +
      '  raw BLOB,' +
      '  note TEXT' +
      ')'
    );

    const ins = db.prepare('INSERT INTO items (id, name, ratio, raw, note) VALUES (?, ?, ?, ?, ?)');
    T.eq(ins.paramsCount, 5);

    /* Out-of-range parameter bind indices throw */
    T.throws(() => ins.bindInteger(0, 1));
    T.throws(() => ins.bindInteger(99, 1));

    const blob1 = new Uint8Array([0x00, 0x01, 0x7f, 0x80, 0xff]).buffer;
    ins.bindInteger(1, 1);
    ins.bindText(2, 'alpha-中文');
    ins.bindFloat(3, 3.25);
    ins.bindBlob(4, blob1);
    ins.bindNull(5);
    T.eq(ins.step(), null);

    ins.reset();
    ins.bindInteger(1, 2);
    ins.bindText(2, 'beta');
    ins.bindFloat(3, -0.5);
    ins.bindBlob(4, [0xde, 0xad]);
    ins.bindText(5, 'present');
    T.eq(ins.step(), null);

    const sel = db.prepare('SELECT id, name, ratio, raw, note FROM items ORDER BY id');
    T.deepEq(sel.columnNames, ['id', 'name', 'ratio', 'raw', 'note']);
    T.deepEq(sel.declaredTypes, ['INTEGER', 'TEXT', 'REAL', 'BLOB', 'TEXT']);

    const row1 = sel.step();
    T.ok(row1 !== null);
    T.eq(row1[0], 1);
    T.eq(row1[1], 'alpha-中文');
    T.approx(row1[2], 3.25);
    T.bufEq(row1[3], [0x00, 0x01, 0x7f, 0x80, 0xff]);
    T.eq(row1[4], null);
    T.deepEq(sel.columnTypes, ['integer', 'text', 'float', 'blob', 'null']);

    const row2 = sel.step();
    T.ok(row2 !== null);
    T.eq(row2[0], 2);
    T.eq(row2[1], 'beta');
    T.approx(row2[2], -0.5);
    T.bufEq(row2[3], [0xde, 0xad]);
    T.eq(row2[4], 'present');
    T.eq(sel.step(), null);

    /* Re-run prepared SELECT via reset() */
    sel.reset();
    T.eq(sel.step()[0], 1);

    db.close();
  });

  T.test('SqliteDatabase transactions (COMMIT & ROLLBACK), SQL errors & use-after-close', () => {
    const db = SqliteDatabase.open(':memory:');
    db.exec('CREATE TABLE kv (k TEXT UNIQUE NOT NULL, v INT)');

    db.exec('BEGIN');
    db.exec("INSERT INTO kv VALUES ('a', 1)");
    db.exec('COMMIT');

    db.exec('BEGIN');
    db.exec("INSERT INTO kv VALUES ('b', 2)");
    db.exec('ROLLBACK');

    const st = db.prepare('SELECT COUNT(*) FROM kv');
    T.eq(st.step()[0], 1);

    T.throws(() => db.exec("INSERT INTO kv VALUES ('a', 99)"), /UNIQUE/i);
    T.throws(() => db.exec('SELECT * FROM nonexistent_table'));
    T.throws(() => db.prepare('SELECT INVALID SYNTAX FROM'));

    db.close();
    T.throws(() => db.exec('SELECT 1'), /closed/i);
    T.throws(() => db.prepare('SELECT 1'), /closed/i);
    T.throws(() => db.dump(), /closed/i);
  });

  T.test('SqliteDatabase file persistence, readonly mode, dump() + openInline() & bad input errors', () => {
    if (Fs.exists(dbPath)) Fs.unlink(dbPath);

    const wdb = SqliteDatabase.open(dbPath, { flags: ['readwrite', 'create'] });
    wdb.exec('CREATE TABLE cfg (k TEXT, v INT)');
    wdb.exec("INSERT INTO cfg VALUES ('brightness', 80), ('volume', 45)");
    const dumped = wdb.dump();
    T.ok(typeof dumped === 'string' && dumped.length > 0);
    wdb.close();

    const rdb = SqliteDatabase.open(dbPath, { flags: ['readonly'] });
    const q = rdb.prepare("SELECT v FROM cfg WHERE k = 'brightness'");
    T.eq(q.step()[0], 80);
    T.throws(() => rdb.exec("INSERT INTO cfg VALUES ('x', 1)"), /readonly/i);
    rdb.close();

    const idb = SqliteDatabase.openInline(dumped);
    const iq = idb.prepare("SELECT v FROM cfg WHERE k = 'volume'");
    T.eq(iq.step()[0], 45);
    idb.close();

    /* Invalid flags & corrupt inline data (SQLite validates header on first statement) */
    T.throws(() => SqliteDatabase.open(':memory:', { flags: [] }));
    T.throws(() => SqliteDatabase.open(':memory:', { flags: ['readonly', 'readwrite'] }));
    T.throws(() => SqliteDatabase.open(':memory:', { flags: ['bogus'] }));
    const badDb = SqliteDatabase.openInline('not-a-valid-sqlite-image');
    T.throws(() => badDb.exec('SELECT * FROM sqlite_master'), /not a database/i);
    badDb.close();

    Fs.unlink(dbPath);
  });

  T.test('SqliteDatabase hardening regressions (empty BLOB, inline VACUUM/ORDER BY, flags)', () => {
    const mdb = SqliteDatabase.open(':memory:');
    mdb.exec('CREATE TABLE b (id INT, payload BLOB)');
    const ins = mdb.prepare('INSERT INTO b VALUES (?, ?)');
    ins.bindInteger(1, 1);
    ins.bindBlob(2, new ArrayBuffer(0));
    ins.step();

    /* 0-byte BLOB must stay BLOB (length 0), not SQL NULL */
    const chk = mdb.prepare('SELECT typeof(payload), length(payload), payload FROM b WHERE id = 1');
    const row = chk.step();
    T.eq(row[0], 'blob');
    T.eq(row[1], 0);
    T.ok(row[2] instanceof ArrayBuffer && row[2].byteLength === 0);

    /* :memory: dump() throws cleanly instead of using uninitialized memory */
    T.throws(() => mdb.dump());
    mdb.close();

    /* ['create'] alone must be rejected */
    T.throws(() => SqliteDatabase.open(':memory:', { flags: ['create'] }));

    /* P0-11 & P0-12: openInline write + temp-table ORDER BY + VACUUM (xTruncate) + dump */
    const seed = SqliteDatabase.open(dbPath, { flags: ['readwrite', 'create'] });
    seed.exec('CREATE TABLE items (id INT, label TEXT)');
    seed.exec("INSERT INTO items VALUES (3, 'c'), (1, 'a'), (2, 'b')");
    const b64 = seed.dump();
    seed.close();
    Fs.unlink(dbPath);

    const vdb = SqliteDatabase.openInline(b64);
    vdb.exec("INSERT INTO items VALUES (4, 'd')");
    vdb.exec('DELETE FROM items WHERE id = 2');
    vdb.exec('VACUUM');
    const q = vdb.prepare('SELECT id, label FROM items ORDER BY label DESC');
    const ordered = [];
    let r;
    while ((r = q.step()) !== null)
      ordered.push(r[0]);
    T.deepEq(ordered, [4, 3, 1]);
    const b64After = vdb.dump();
    vdb.close();

    const vdb2 = SqliteDatabase.openInline(b64After);
    T.eq(vdb2.prepare('SELECT COUNT(*) FROM items').step()[0], 3);
    vdb2.close();

    /* Statement after db.close() throws cleanly; db GC while stmt lives stays valid */
    const d1 = SqliteDatabase.open(':memory:');
    d1.exec('CREATE TABLE t (s TEXT)');
    const ins1 = d1.prepare('INSERT INTO t VALUES (?)');
    ins1.bindText(1, 'a\0b');
    ins1.step();
    const sel1 = d1.prepare('SELECT s FROM t');
    T.eq(sel1.step()[0], 'a\0b');
    sel1.reset();
    d1.close();
    T.throws(() => sel1.step(), /closed/i);

    let liveStmt;
    {
      const d2 = SqliteDatabase.open(':memory:');
      d2.exec('CREATE TABLE t2 (x INT); INSERT INTO t2 VALUES (99);');
      liveStmt = d2.prepare('SELECT x FROM t2');
    }
    gc();
    T.eq(liveStmt.step()[0], 99);
    liveStmt = null;
    gc();

    /* Unclosed parent + multiple statements left alive until VM teardown must
     * finalize strictly child-before-parent with zero crashes or leaks. */
    globalThis.__leakedDb = SqliteDatabase.open(':memory:');
    globalThis.__leakedDb.exec('CREATE TABLE t3 (v INT); INSERT INTO t3 VALUES (7);');
    globalThis.__leakedStmt1 = globalThis.__leakedDb.prepare('SELECT v FROM t3');
    globalThis.__leakedStmt2 = globalThis.__leakedDb.prepare('SELECT v + 1 FROM t3');
    T.eq(globalThis.__leakedStmt1.step()[0], 7);
    T.eq(globalThis.__leakedStmt2.step()[0], 8);
  });

  await T.run('test_sqlite');
})();
