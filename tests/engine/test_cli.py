#!/usr/bin/env python3
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

GQJS = sys.argv[1]
EXAMPLE_ADDON = sys.argv[2] if len(sys.argv) > 2 else None


def run_gqjs(*args, timeout=10):
    return subprocess.run(
        [GQJS, *args],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def main():
    # 1. --help returns 0
    r = run_gqjs("--help")
    assert r.returncode == 0, r.stderr

    # 2. Missing args returns non-zero
    r = run_gqjs()
    assert r.returncode != 0

    # 3. eval sync + stdout/stderr routing
    r = run_gqjs("eval", 'console.log("OUT_1"); console.error("ERR_1"); console.warn("WARN_1");')
    assert r.returncode == 0, r.stderr
    assert "OUT_1" in r.stdout
    assert "ERR_1" in r.stderr
    assert "WARN_1" in r.stderr

    # 4. eval async Timer keepalive
    r = run_gqjs("eval", 'setTimeout(() => console.log("ASYNC_TIMER_DONE"), 25);')
    assert r.returncode == 0, r.stderr
    assert r.stdout.strip() == "ASYNC_TIMER_DONE"

    # 5. eval async Promise keepalive
    r = run_gqjs(
        "eval",
        '(async () => { const x = await Subprocess.exec(["/bin/echo", "PROMISE_CLI_OK"]); console.log(x.stdout.trim()); })();',
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout.strip() == "PROMISE_CLI_OK"

    # 6. Script.pin/unpin keepalive
    r = run_gqjs(
        "eval",
        'Script.pin(); setTimeout(() => { console.log("UNPIN_OK"); Script.unpin(); }, 20);',
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout.strip() == "UNPIN_OK"

    # 7. Fs.watch keepalive exits once cancelled
    r = run_gqjs(
        "eval",
        'const d = Fs.mkdtemp("gqjs-cli-w-XXXXXX"); '
        'const m = Fs.watch(d, () => {}); '
        'setTimeout(() => { m.cancel(); Fs.rmdir(d); console.log("WATCH_KEEPALIVE_OK"); }, 20);',
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout.strip() == "WATCH_KEEPALIVE_OK"

    # 8. Os.Unix.onSignal keepalive exits once signal handled & auto-cancelled via { once: true }
    proc_sig = subprocess.Popen(
        [
            GQJS,
            "eval",
            'Os.Unix.onSignal("SIGUSR1", sig => { console.log("USR1_OK:" + sig); }, { once: true }); '
            'console.log("SIG_ARMED");',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        ready = proc_sig.stdout.readline().strip()
        assert ready == "SIG_ARMED", f"unexpected stdout: {ready!r}"
        proc_sig.send_signal(signal.SIGUSR1)
        out, err = proc_sig.communicate(timeout=5)
        assert proc_sig.returncode == 0, f"rc={proc_sig.returncode}, err={err}"
        assert "USR1_OK:SIGUSR1" in out
    finally:
        if proc_sig.poll() is None:
            proc_sig.kill()
            proc_sig.wait()

    # 9. Sync uncaught exception -> exit code 1 + stack trace on stderr
    r = run_gqjs("eval", 'function boomFn() { throw new Error("SYNC_CLI_BOOM"); } boomFn();')
    assert r.returncode == 1
    assert "SYNC_CLI_BOOM" in r.stderr
    assert "boomFn" in r.stderr

    # 10. Non-Error throw & unhandled async Promise rejection -> exit code 1
    r = run_gqjs("eval", 'throw "RAW_STR_ERR";')
    assert r.returncode == 1
    assert "RAW_STR_ERR" in r.stderr

    r = run_gqjs("eval", '(async function asyncBoom() { await Promise.resolve(); throw new Error("ASYNC_CLI_BOOM"); })();')
    assert r.returncode == 1
    assert "ASYNC_CLI_BOOM" in r.stderr
    assert "asyncBoom" in r.stderr

    # 11. Syntax error & missing file -> exit code 1
    assert run_gqjs("eval", "function (").returncode == 1
    assert run_gqjs("run", "/nonexistent_gqjs_cli_script.js").returncode == 1

    # 12. compile + run .qjs bytecode with async timer
    with tempfile.TemporaryDirectory(prefix="gqjs_cli_") as td:
        src = os.path.join(td, "app.js")
        bc = os.path.join(td, "app.qjs")
        with open(src, "w", encoding="utf-8") as f:
            f.write('setTimeout(() => console.log("BYTECODE_CLI_OK", 6 * 7), 15);\n')

        r = run_gqjs("run", src)
        assert r.returncode == 0, r.stderr
        assert r.stdout.strip() == "BYTECODE_CLI_OK 42"

        r = run_gqjs("compile", src, "-o", bc)
        assert r.returncode == 0, r.stderr
        assert os.path.getsize(bc) > 0

        r = run_gqjs("run", bc)
        assert r.returncode == 0, r.stderr
        assert r.stdout.strip() == "BYTECODE_CLI_OK 42"

    # 13. SIGTERM cleanly terminates a long-running setInterval daemon script
    proc = subprocess.Popen(
        [GQJS, "eval", 'setInterval(() => {}, 100); console.log("DAEMON_READY");'],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        line = proc.stdout.readline().strip()
        assert line == "DAEMON_READY", f"unexpected stdout: {line!r}"
        proc.send_signal(signal.SIGTERM)
        rc = proc.wait(timeout=5)
        assert rc == 0, f"expected clean exit 0 on SIGTERM, got {rc}, stderr={proc.stderr.read()}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    # 13b. SIGINT interrupts a tight synchronous JS loop cleanly without hanging
    proc = subprocess.Popen(
        [GQJS, "eval", 'console.log("LOOP_READY"); while (true) {}'],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        line = proc.stdout.readline().strip()
        assert line == "LOOP_READY", f"unexpected stdout: {line!r}"
        proc.send_signal(signal.SIGINT)
        rc = proc.wait(timeout=5)
        assert rc == 0, f"expected clean exit 0 on SIGINT tight loop, got {rc}, stderr={proc.stderr.read()}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    # 14. --version / -V and strict -o restriction to compile mode
    r = run_gqjs("--version")
    assert r.returncode == 0 and r.stdout.strip().startswith("gqjs "), r.stdout
    r = run_gqjs("-V")
    assert r.returncode == 0 and r.stdout.strip().startswith("gqjs "), r.stdout
    r = run_gqjs("run", "-o", "/tmp/unused.qjs", "foo.js")
    assert r.returncode == 2

    # 15. eval argument forwarding via `--`
    r = run_gqjs(
        "eval",
        'console.log(JSON.stringify(Process.getArgs()));',
        "--",
        "-h",
        "--flag=42",
        "pos",
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout.strip() == '["-h","--flag=42","pos"]', r.stdout

    # 16. Process.exit(code) (uncatchable, stops timers, clean stderr) & Process.setExitCode(code)
    r = run_gqjs(
        "eval",
        'setTimeout(() => console.log("LATE_TIMER"), 50); '
        'try { Process.exit(42); } catch (e) { console.log("CAUGHT"); } '
        'console.log("AFTER_EXIT");',
    )
    assert r.returncode == 42, f"expected rc=42, got {r.returncode}, stderr={r.stderr}"
    assert r.stdout.strip() == "" and r.stderr.strip() == "", f"out={r.stdout!r}, err={r.stderr!r}"

    r = run_gqjs(
        "eval",
        'setTimeout(() => console.log("NEVER"), 200); '
        'setTimeout(() => Process.exit(7), 15);',
    )
    assert r.returncode == 7, f"expected rc=7, got {r.returncode}, stderr={r.stderr}"
    assert r.stdout.strip() == "" and r.stderr.strip() == ""

    r = run_gqjs("eval", 'Process.setExitCode(9); console.log("SET_CODE_OK");')
    assert r.returncode == 9, f"expected rc=9, got {r.returncode}, stderr={r.stderr}"
    assert r.stdout.strip() == "SET_CODE_OK"

    # 17. Direct Linux shebang execution (`#!/usr/bin/env gqjs`), standalone js/cli.js, line numbers & compile
    cli_mod = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "js", "cli.js"))
    with tempfile.TemporaryDirectory(prefix="gqjs_shebang_") as td:
        tool = os.path.join(td, "mytool.js")
        helper = os.path.join(td, "helper.js")
        bc = os.path.join(td, "mytool.qjs")
        with open(helper, "w", encoding="utf-8") as f:
            f.write('export function greet(name, n) { return `${name}:${n}`; }\n')
        with open(tool, "w", encoding="utf-8") as f:
            f.write(
                "#!/usr/bin/env gqjs\n"
                'import { greet } from "./helper.js";\n'
                f'import {{ Cli }} from "{cli_mod}";\n'
                "const parsed = Cli.parse({\n"
                '  name: "mytool",\n'
                '  version: "0.9.0",\n'
                "  options: {\n"
                '    count: { short: "n", type: "integer", default: 1 },\n'
                '    boom: { type: "boolean" },\n'
                "  },\n"
                '  positionals: [{ name: "target", required: true }],\n'
                "});\n"
                'if (parsed.values.boom) throw new Error("LINE_CHECK");\n'
                'console.log(greet(parsed.namedPositionals.target, parsed.values.count), '
                'Path.basename(Process.getScriptPath()), import.meta.dirname);\n'
            )
        os.chmod(tool, 0o755)

        env = os.environ.copy()
        env["PATH"] = os.path.dirname(GQJS) + os.pathsep + env.get("PATH", "")

        # Direct kernel shebang invocation with flags that gqjs itself must NOT eat
        r = subprocess.run([tool, "-n", "3", "linux"], capture_output=True, text=True, env=env, timeout=10)
        assert r.returncode == 0, r.stderr
        assert r.stdout.strip() == f"linux:3 mytool.js {os.path.realpath(td)}", r.stdout

        # Script's own --help and --version (must NOT trigger gqjs's --help)
        r = subprocess.run([tool, "--help"], capture_output=True, text=True, env=env, timeout=10)
        assert r.returncode == 0 and "Usage: mytool" in r.stdout, r.stdout
        r = subprocess.run([tool, "--version"], capture_output=True, text=True, env=env, timeout=10)
        assert r.returncode == 0 and r.stdout.strip() == "mytool 0.9.0", r.stdout

        # Invalid option -> Cli.parse prints error to stderr & exits 2
        r = subprocess.run([tool, "--no-such-opt", "x"], capture_output=True, text=True, env=env, timeout=10)
        assert r.returncode == 2 and "unknown option" in r.stderr, r.stderr

        # Shebang line-number preservation (throw is on line 13)
        r = subprocess.run([tool, "--boom", "x"], capture_output=True, text=True, env=env, timeout=10)
        assert r.returncode == 1 and "LINE_CHECK" in r.stderr and ":13" in r.stderr, r.stderr

        # Shebang script with gqjs compile
        shebang_plain = os.path.join(td, "plain.js")
        with open(shebang_plain, "w", encoding="utf-8") as f:
            f.write('#!/usr/bin/env gqjs\nconsole.log("SHEBANG_BC:" + Process.getArgs().join(","));\n')
        r = run_gqjs("compile", shebang_plain, "-o", bc)
        assert r.returncode == 0, r.stderr
        r = run_gqjs("run", bc, "x", "y")
        assert r.returncode == 0 and r.stdout.strip() == "SHEBANG_BC:x,y", r.stdout

    # 18. Unix pipeline stdin -> stdout using Process.getStdin()/getStdout() + TextEncoder/TextDecoder
    pipe_script = (
        "(async () => {\n"
        "  const dec = new TextDecoder();\n"
        "  const enc = new TextEncoder();\n"
        "  const stdin = Process.getStdin();\n"
        "  let text = '';\n"
        "  while (true) {\n"
        "    const buf = await stdin.read(64);\n"
        "    if (buf.byteLength === 0) break;\n"
        "    text += dec.decode(buf, { stream: true });\n"
        "  }\n"
        "  text += dec.decode();\n"
        "  await Process.getStdout().writeAll(enc.encode(text.toUpperCase()));\n"
        "})();\n"
    )
    r = subprocess.run(
        [GQJS, "eval", pipe_script],
        input="hello unix pipe\n",
        capture_output=True,
        text=True,
        timeout=10,
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout == "HELLO UNIX PIPE\n", repr(r.stdout)

    # 19. Console pretty-prints objects/arrays & console.assert writes to stderr
    r = run_gqjs(
        "eval",
        "console.log({ a: 1, b: [2, 'x'] }); console.assert(false, 'BAD_STATE');",
    )
    assert r.returncode == 0, r.stderr
    assert "{ a: 1, b: [ 2, 'x' ] }" in r.stdout, repr(r.stdout)
    assert "Assertion failed: BAD_STATE" in r.stderr, repr(r.stderr)

    # 20. AbortSignal.timeout(60000) must NOT stall process exit once unused or op completes
    t0 = time.monotonic()
    r = run_gqjs(
        "eval",
        "(async () => {"
        "  const unused = AbortSignal.timeout(60000);"
        "  const used = AbortSignal.timeout(60000);"
        "  const anySig = AbortSignal.any([new AbortController().signal, AbortSignal.timeout(60000)]);"
        "  await sleep(5, { signal: used });"
        "  await sleep(5, { signal: anySig });"
        "  console.log('FAST_EXIT_OK', unused.aborted);"
        "})();",
        timeout=5,
    )
    elapsed = time.monotonic() - t0
    assert r.returncode == 0 and "FAST_EXIT_OK false" in r.stdout, (r.stdout, r.stderr)
    assert elapsed < 2.0, f"AbortSignal.timeout kept event loop alive ({elapsed:.2f}s)"

    # 21. Synthetic eval import.meta.url & regex-literal ESM auto-detection
    r = run_gqjs("eval", "console.log(import.meta.url, import.meta.dirname);")
    assert r.returncode == 0 and r.stdout.strip() == "<eval> .", (r.stdout, r.stderr)
    r = run_gqjs("eval", "const re = /['\"]/; export const ok = re.test(\"'\"); console.log('RE_ESM', ok);")
    assert r.returncode == 0 and r.stdout.strip() == "RE_ESM true", (r.stdout, r.stderr)

    # 22. Throwing / rejecting Symbol and null-prototype objects exits non-zero (never exits 0)
    r = run_gqjs("eval", "throw Symbol('sym_boom');")
    assert r.returncode == 1 and "Symbol(sym_boom)" in r.stderr, (r.returncode, r.stderr)
    r = run_gqjs("eval", "Promise.reject(Symbol('async_sym'));")
    assert r.returncode == 1 and "Symbol(async_sym)" in r.stderr, (r.returncode, r.stderr)
    r = run_gqjs("eval", "Promise.reject(Object.create(null));")
    assert r.returncode == 1 and r.stderr.strip() != "", (r.returncode, r.stderr)
    r = run_gqjs("eval", "throw Object.create(null);")
    assert r.returncode == 1 and r.stderr.strip() != "", (r.returncode, r.stderr)

    # 23. Top-level await auto-detection, single-report ESM throw, caught dynamic import throw
    r = run_gqjs("eval", 'const out = await Subprocess.exec(["/bin/echo", "TLA_CLI_OK"]); console.log(out.stdout.trim());')
    assert r.returncode == 0 and r.stdout.strip() == "TLA_CLI_OK", (r.returncode, r.stdout, r.stderr)
    r = run_gqjs("eval", 'export const x = 1; throw new Error("ESM_ONCE");')
    assert r.returncode == 1 and r.stderr.count("ESM_ONCE") == 1, (r.returncode, r.stderr)

    with tempfile.TemporaryDirectory(prefix="gqjs_esm_bc_") as td:
        dep = os.path.join(td, "dep.js")
        entry = os.path.join(td, "entry.js")
        out_qjs = os.path.join(td, "entry.qjs")
        throw_mod = os.path.join(td, "throw_mod.js")
        with open(dep, "w", encoding="utf-8") as f:
            f.write("export const answer = 88;\n")
        with open(entry, "w", encoding="utf-8") as f:
            f.write(
                'import { answer } from "./dep.js";\n'
                "await sleep(10);\n"
                'console.log("ESM_BC", answer, import.meta.dirname);\n'
            )
        with open(throw_mod, "w", encoding="utf-8") as f:
            f.write('throw new Error("IMP_THROW");\n')

        r = run_gqjs("compile", entry, "-o", out_qjs)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([GQJS, "run", out_qjs], cwd="/tmp", capture_output=True, text=True, timeout=10)
        assert r.returncode == 0 and r.stdout.strip() == f"ESM_BC 88 {os.path.realpath(td)}", (r.returncode, r.stdout, r.stderr)

        r = run_gqjs("eval", f'(async () => {{ try {{ await import({throw_mod!r}); }} catch (e) {{ console.log("CAUGHT", e.message); }} }})();')
        assert r.returncode == 0 and r.stdout.strip() == "CAUGHT IMP_THROW" and r.stderr == "", (r.returncode, r.stdout, r.stderr)

    # 24. Bare `gumqjs/cli.js` import & path traversal rejection
    r = run_gqjs("eval", 'import { Cli } from "gumqjs/cli.js"; console.log(typeof Cli.parse);')
    assert r.returncode == 0 and r.stdout.strip() == "function", (r.returncode, r.stdout, r.stderr)
    r = run_gqjs("eval", 'import { sdNotify } from "gumqjs/systemd.js"; console.log(typeof sdNotify);')
    assert r.returncode == 0 and r.stdout.strip() == "function", (r.returncode, r.stdout, r.stderr)
    r = run_gqjs("eval", 'import "gumqjs/../README.md";')
    assert r.returncode != 0

    # 25. Node.js-style SIGTERM coordination: yields to Os.Unix.onSignal, resumes default once cancelled
    proc_grace = subprocess.Popen(
        [
            GQJS,
            "eval",
            'Os.Unix.onSignal("SIGTERM", () => {'
            '  console.log("GRACE_START");'
            '  setTimeout(() => { console.log("GRACE_DONE"); Process.exit(0); }, 30);'
            '}, { once: true });'
            'console.log("GRACE_READY");',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        assert proc_grace.stdout.readline().strip() == "GRACE_READY"
        proc_grace.send_signal(signal.SIGTERM)
        out, err = proc_grace.communicate(timeout=5)
        assert proc_grace.returncode == 0 and "GRACE_START" in out and "GRACE_DONE" in out, (proc_grace.returncode, out, err)
    finally:
        if proc_grace.poll() is None:
            proc_grace.kill()
            proc_grace.wait()

    proc_second = subprocess.Popen(
        [
            GQJS,
            "eval",
            'setInterval(() => {}, 100);'
            'Os.Unix.onSignal("SIGTERM", () => { console.log("ONE_SHOT"); }, { once: true });'
            'console.log("SECOND_READY");',
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        assert proc_second.stdout.readline().strip() == "SECOND_READY"
        proc_second.send_signal(signal.SIGTERM)
        assert proc_second.stdout.readline().strip() == "ONE_SHOT"
        proc_second.send_signal(signal.SIGTERM)
        out, err = proc_second.communicate(timeout=5)
        assert proc_second.returncode == 0, (proc_second.returncode, out, err)
    finally:
        if proc_second.poll() is None:
            proc_second.kill()
            proc_second.wait()

    # 26. Python-style SOABI CLI flags, JS Script.soabi/extSuffix & multi-arch .qjs bytecode import
    r_soabi = run_gqjs("--soabi")
    assert r_soabi.returncode == 0, r_soabi.stderr
    soabi = r_soabi.stdout.strip()
    assert soabi.startswith("gqjs-abi1-") and "/" not in soabi, repr(soabi)

    r_ext = run_gqjs("--ext-suffix")
    assert r_ext.returncode == 0, r_ext.stderr
    ext_suffix = r_ext.stdout.strip()
    assert ext_suffix == f".{soabi}.so", repr(ext_suffix)

    # Script.soabi / Script.extSuffix match CLI and --soabi after -- is forwarded to script
    r = run_gqjs(
        "eval",
        "console.log(JSON.stringify({ soabi: Script.soabi, ext: Script.extSuffix, args: Process.getArgs() }));",
        "--",
        "--soabi",
        "--ext-suffix",
    )
    assert r.returncode == 0, r.stderr
    assert f'"soabi":"{soabi}"' in r.stdout, r.stdout
    assert f'"ext":"{ext_suffix}"' in r.stdout, r.stdout
    assert '["--soabi","--ext-suffix"]' in r.stdout, r.stdout

    if EXAMPLE_ADDON and os.path.isfile(EXAMPLE_ADDON):
        assert EXAMPLE_ADDON.endswith(ext_suffix), f"{EXAMPLE_ADDON} does not end with {ext_suffix}"
        with tempfile.TemporaryDirectory(prefix="gqjs_soabi_cli_") as td:
            shutil.copy2(EXAMPLE_ADDON, os.path.join(td, f"my_addon{ext_suffix}"))
            with open(os.path.join(td, "my_addon.gqjs-abi1-foreignarch-linux-gnu.so"), "wb") as f:
                f.write(b"NOT_AN_ELF")
            entry = os.path.join(td, "entry.js")
            out_qjs = os.path.join(td, "entry.qjs")
            with open(entry, "w", encoding="utf-8") as f:
                f.write(
                    'import a, { add } from "./my_addon";\n'
                    'import b from "./my_addon.so";\n'
                    'console.log("SOABI_BC", a === b, add(19, 23));\n'
                )
            r = run_gqjs("run", entry)
            assert r.returncode == 0 and r.stdout.strip() == "SOABI_BC true 42", (r.stdout, r.stderr)

            r = run_gqjs("compile", entry, "-o", out_qjs)
            assert r.returncode == 0, r.stderr
            r = subprocess.run([GQJS, "run", out_qjs], cwd="/tmp", capture_output=True, text=True, timeout=10)
            assert r.returncode == 0 and r.stdout.strip() == "SOABI_BC true 42", (r.stdout, r.stderr)

    # 27. --disallow-code-generation-from-strings blocks eval()/Function() with EvalError
    r = run_gqjs(
        "eval",
        "--disallow-code-generation-from-strings",
        "const AsyncFn = (async () => {}).constructor;"
        "const GenFn = (function* () {}).constructor;"
        "const AsyncGenFn = (async function* () {}).constructor;"
        "const cases = ["
        "  () => eval('1+1'),"
        "  () => (0, eval)('1+1'),"
        "  () => new Function('return 1'),"
        "  () => new AsyncFn('return 1'),"
        "  () => new GenFn('yield 1'),"
        "  () => new AsyncGenFn('yield 1'),"
        "];"
        "for (const fn of cases) {"
        "  let caught = null;"
        "  try { fn(); } catch (e) { caught = e; }"
        "  if (!(caught instanceof EvalError)) throw new Error('expected EvalError, got ' + caught);"
        "}"
        "if (eval(42) !== 42) throw new Error('non-string eval failed');"
        "console.log('NO_EVAL_OK');",
    )
    assert r.returncode == 0 and r.stdout.strip() == "NO_EVAL_OK", (r.returncode, r.stdout, r.stderr)
    r = run_gqjs("compile", "--disallow-code-generation-from-strings", "a.js", "-o", "/tmp/unused.qjs")
    assert r.returncode == 2, (r.returncode, r.stderr)

    # 28. Import attributes (`with { type: 'json' }`), JSON modules & compile roundtrip
    with tempfile.TemporaryDirectory(prefix="gqjs_json_mod_") as td:
        cfg_json = os.path.join(td, "cfg.json")
        bad_json = os.path.join(td, "bad.json")
        plain_js = os.path.join(td, "plain.js")
        entry = os.path.join(td, "entry.js")
        out_qjs = os.path.join(td, "entry.qjs")
        with open(cfg_json, "w", encoding="utf-8") as f:
            f.write('{"name":"gqjs","n":42}\n')
        with open(bad_json, "w", encoding="utf-8") as f:
            f.write("{not valid json")
        with open(plain_js, "w", encoding="utf-8") as f:
            f.write("export const x = 1;\n")
        with open(entry, "w", encoding="utf-8") as f:
            f.write(
                'import cfg from "./cfg.json" with { type: "json" };\n'
                'const dyn = (await import("./cfg.json", { with: { type: "json" } })).default;\n'
                'let missingAttr = null;\n'
                'try { await import("./cfg.json"); } catch (e) { missingAttr = e; }\n'
                'let badAttr = null;\n'
                'try { await import("./cfg.json", { with: { foo: "1" } }); } catch (e) { badAttr = e; }\n'
                'let badType = null;\n'
                'try { await import("./cfg.json", { with: { type: "css" } }); } catch (e) { badType = e; }\n'
                'let badSyntax = null;\n'
                'try { await import("./bad.json", { with: { type: "json" } }); } catch (e) { badSyntax = e; }\n'
                'let jsAsJson = null;\n'
                'try { await import("./plain.js", { with: { type: "json" } }); } catch (e) { jsAsJson = e; }\n'
                'console.log(JSON.stringify({\n'
                '  name: cfg.name, n: cfg.n, same: cfg === dyn,\n'
                '  miss: missingAttr instanceof TypeError,\n'
                '  attr: badAttr instanceof TypeError,\n'
                '  type: badType instanceof TypeError,\n'
                '  syn: badSyntax instanceof SyntaxError,\n'
                '  jsj: jsAsJson instanceof SyntaxError,\n'
                '}));\n'
            )

        r = run_gqjs("run", entry)
        assert r.returncode == 0, (r.stdout, r.stderr)
        assert r.stdout.strip() == '{"name":"gqjs","n":42,"same":true,"miss":true,"attr":true,"type":true,"syn":true,"jsj":true}', r.stdout

        # QuickJS-NG v0.19 JS_WriteObject drops static req_module_entries.attributes:
        # gqjs compile rejects static import attributes cleanly, while dynamic import() works.
        r = run_gqjs("compile", entry, "-o", out_qjs)
        assert r.returncode != 0 and "bytecode" in r.stderr, (r.returncode, r.stderr)

        dyn_entry = os.path.join(td, "dyn_entry.js")
        with open(dyn_entry, "w", encoding="utf-8") as f:
            f.write(
                'const cfg = (await import("./cfg.json", { with: { type: "json" } })).default;\n'
                'console.log(JSON.stringify(cfg));\n'
            )
        r = run_gqjs("compile", dyn_entry, "-o", out_qjs)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([GQJS, "run", out_qjs], cwd="/tmp", capture_output=True, text=True, timeout=10)
        assert r.returncode == 0 and r.stdout.strip() == '{"name":"gqjs","n":42}', (r.stdout, r.stderr)

        # Static unknown attribute fails at compile and runtime; compiling .json directly is rejected
        bad_entry = os.path.join(td, "bad_attr.js")
        with open(bad_entry, "w", encoding="utf-8") as f:
            f.write('import x from "./cfg.json" with { type: "css" };\n')
        assert run_gqjs("run", bad_entry).returncode != 0
        assert run_gqjs("compile", bad_entry, "-o", out_qjs).returncode != 0
        assert run_gqjs("compile", cfg_json, "-o", out_qjs).returncode == 2

    print("PASS [test_cli] 28/28 CLI end-to-end tests")


if __name__ == "__main__":
    main()
