#!/usr/bin/env gqjs
/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 07: Standalone executable Linux CLI script (`#!/usr/bin/env gqjs`)
 *
 * Showcases gqjs's built-in scripting ergonomics (zero external dependencies):
 *  - Native `#!` shebang execution (`./examples/07_cli_tool.js --help`)
 *  - Standalone ES module `Cli.parse()` (`../js/cli.js`) with subcommands, typed options, choices & auto `--help`/`--version`
 *  - `Process.getArgs()`, `Process.getScriptPath()`, `Process.isTty()`, `Process.exit()`
 *  - `TextEncoder` / `TextDecoder`, `Process.getStdin()` / `Process.getStdout()`
 *  - `Subprocess.exec(argv, { cwd, env, stdin })` and `sleep(ms)`
 *
 * Run:
 *   ./examples/07_cli_tool.js info --json
 *   ./examples/07_cli_tool.js hash --algo sha256 examples/07_cli_tool.js
 *   echo "hello gqjs" | ./examples/07_cli_tool.js pipe --upper
 */

import { Cli } from '../js/cli.js';

const cli = Cli.parse({
  name: 'gqjs-cli-demo',
  version: '0.2.0',
  description: 'Standalone executable Linux CLI tool written in gqjs',
  options: {
    json: { short: 'j', type: 'boolean', description: 'Format output as JSON' },
  },
  commands: {
    info: {
      description: 'Show host & script runtime information',
      options: {
        delay: { short: 'd', type: 'integer', default: 0, description: 'Optional async delay (ms)' },
      },
    },
    hash: {
      description: 'Compute cryptographic digest of a file',
      options: {
        algo: {
          short: 'a',
          type: 'string',
          default: 'sha256',
          choices: ['md5', 'sha1', 'sha256', 'sha384', 'sha512'],
          description: 'Hash algorithm',
        },
      },
      positionals: [{ name: 'file', required: true, description: 'Input file path' }],
    },
    pipe: {
      description: 'Transform UTF-8 text from stdin (or --text) to stdout',
      options: {
        upper: { short: 'u', type: 'boolean', description: 'Convert text to uppercase' },
        text: { short: 't', type: 'string', description: 'Inline text instead of reading stdin' },
      },
    },
  },
  requireCommand: true,
});

(async () => {
  if (cli.command === 'info') {
    if (cli.values.delay > 0)
      await sleep(cli.values.delay);

    const report = {
      script: Path.basename(Process.getScriptPath() || 'eval'),
      pid: Process.getPid(),
      host: System.getHostName(),
      cpus: System.getCpuCount(),
      stdinTty: Process.isTty(0),
      stdoutTty: Process.isTty(1),
    };
    if (cli.values.json)
      console.log(JSON.stringify(report));
    else
      console.log(`[07_cli_tool] OK | script=${report.script} | host=${report.host} | cpus=${report.cpus}`);
    return;
  }

  if (cli.command === 'hash') {
    const filePath = cli.namedPositionals.file;
    if (!Fs.exists(filePath)) {
      console.error(`file not found: ${filePath}`);
      Process.exit(1);
    }
    const digest = Crypto.hash(cli.values.algo, File.readAllBytes(filePath));
    if (cli.values.json)
      console.log(JSON.stringify({ file: filePath, algo: cli.values.algo, digest }));
    else
      console.log(`${digest}  ${filePath}`);
    return;
  }

  if (cli.command === 'pipe') {
    let input = cli.values.text;
    if (input === undefined) {
      const dec = new TextDecoder();
      const stdin = Process.getStdin();
      let bufText = '';
      while (true) {
        const chunk = await stdin.read(4096);
        if (chunk.byteLength === 0) break;
        bufText += dec.decode(chunk, { stream: true });
      }
      input = bufText + dec.decode();
    }

    const res = await Subprocess.exec(
      ['tr', 'a-z', cli.values.upper ? 'A-Z' : 'a-z'],
      { stdin: input }
    );
    if (res.status !== 0) {
      console.error(res.stderr);
      Process.exit(res.status);
    }
    await Process.getStdout().writeAll(new TextEncoder().encode(res.stdout));
  }
})();
