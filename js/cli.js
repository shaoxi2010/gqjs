/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Standalone zero-dependency CLI argument parser ES module (Cli.parse / Cli.formatHelp).
 */

class CliError extends Error {
  constructor(message, exitCode = 2) {
    super(message);
    this.name = 'CliError';
    this.exitCode = exitCode;
  }
}

function defaultProgramName() {
  const sp = ('Process' in globalThis) ? Process.getScriptPath() : null;
  if (sp && 'Path' in globalThis)
    return Path.basename(sp);
  const prg = ('Process' in globalThis) ? Process.getName() : null;
  return prg || 'script';
}

function isNegativeNumberLiteral(tok) {
  return /^-\d+(\.\d+)?([eE][+-]?\d+)?$/.test(tok);
}

function coerceValue(raw, type, label, choices) {
  let val;
  switch (type) {
    case 'string':
      val = String(raw);
      break;
    case 'integer':
      if (!/^[+-]?\d+$/.test(raw))
        throw new CliError(`invalid integer for ${label}: '${raw}'`);
      val = Number(raw);
      if (!Number.isSafeInteger(val))
        throw new CliError(`integer out of range for ${label}: '${raw}'`);
      break;
    case 'number':
      if (raw.trim() === '' || !Number.isFinite(Number(raw)))
        throw new CliError(`invalid number for ${label}: '${raw}'`);
      val = Number(raw);
      break;
    case 'boolean':
      if (raw === 'true' || raw === '1') val = true;
      else if (raw === 'false' || raw === '0') val = false;
      else throw new CliError(`invalid boolean for ${label}: '${raw}'`);
      break;
    default:
      throw new CliError(`unsupported type '${type}' for ${label}`);
  }

  if (Array.isArray(choices) && !choices.includes(val)) {
    throw new CliError(
      `invalid value '${val}' for ${label} (allowed: ${choices.join(', ')})`
    );
  }
  return val;
}

function buildOptionTables(optSpec, includeVersion) {
  const byLong = new Map();
  const byShort = new Map();

  for (const [name, rawDef] of Object.entries(optSpec || {})) {
    const def = rawDef || {};
    const type = def.type || 'boolean';
    const entry = {
      name,
      short: def.short || null,
      type,
      default: def.default,
      required: Boolean(def.required),
      multiple: Boolean(def.multiple),
      choices: def.choices || null,
      description: def.description || '',
      placeholder: def.placeholder || (type === 'string' ? 'STR' : type === 'integer' ? 'INT' : type === 'number' ? 'NUM' : null),
      negatable: type === 'boolean' && def.negatable !== false,
      builtin: false,
    };
    byLong.set(name, entry);
    if (entry.short) {
      if (entry.short.length !== 1)
        throw new CliError(`short option for '--${name}' must be a single character`);
      if (byShort.has(entry.short))
        throw new CliError(`duplicate short option '-${entry.short}'`);
      byShort.set(entry.short, entry);
    }
  }

  if (!byLong.has('help')) {
    const helpShort = byShort.has('h') ? null : 'h';
    const helpOpt = {
      name: 'help',
      short: helpShort,
      type: 'boolean',
      description: 'Show this help message and exit',
      negatable: false,
      builtin: 'help',
    };
    byLong.set('help', helpOpt);
    if (helpShort) byShort.set(helpShort, helpOpt);
  }

  if (includeVersion && !byLong.has('version')) {
    const verShort = byShort.has('V') ? null : 'V';
    const verOpt = {
      name: 'version',
      short: verShort,
      type: 'boolean',
      description: 'Show version information and exit',
      negatable: false,
      builtin: 'version',
    };
    byLong.set('version', verOpt);
    if (verShort) byShort.set(verShort, verOpt);
  }

  return { byLong, byShort };
}

function resolveCommandMap(commandsSpec) {
  const canonical = new Map();
  const aliasToName = new Map();
  if (!commandsSpec)
    return { canonical, aliasToName };

  for (const [name, def] of Object.entries(commandsSpec)) {
    canonical.set(name, def || {});
    aliasToName.set(name, name);
    if (def && Array.isArray(def.aliases)) {
      for (const a of def.aliases)
        aliasToName.set(a, name);
    }
  }
  return { canonical, aliasToName };
}

function formatHelp(spec, commandName = null) {
  const prog = (spec && spec.name) || defaultProgramName();
  const cmdDef = (commandName && spec && spec.commands) ? spec.commands[commandName] : null;
  const activeName = commandName ? `${prog} ${commandName}` : prog;
  const activeDesc = cmdDef ? cmdDef.description : (spec && spec.description);
  const activeOpts = commandName
    ? Object.assign({}, spec && spec.options, cmdDef && cmdDef.options)
    : (spec && spec.options);
  const activePos = cmdDef ? (cmdDef.positionals || []) : ((spec && spec.positionals) || []);
  const { byLong } = buildOptionTables(activeOpts, !commandName && Boolean(spec && spec.version));

  const lines = [];
  if (activeDesc) {
    lines.push(activeDesc);
    lines.push('');
  }

  let usage = (cmdDef && cmdDef.usage) || (!commandName && spec && spec.usage);
  if (!usage) {
    const parts = [activeName];
    if (byLong.size > 0) parts.push('[options]');
    if (!commandName && spec && spec.commands && Object.keys(spec.commands).length > 0)
      parts.push(spec.requireCommand ? '<command>' : '[command]');
    for (const p of activePos) {
      const token = p.multiple ? `${p.name}...` : p.name;
      parts.push(p.required ? `<${token}>` : `[${token}]`);
    }
    usage = parts.join(' ');
  }
  lines.push(`Usage: ${usage}`);

  if (!commandName && spec && spec.commands && Object.keys(spec.commands).length > 0) {
    lines.push('');
    lines.push('Commands:');
    const rows = [];
    for (const [cname, cdef] of Object.entries(spec.commands)) {
      const aliases = (cdef && cdef.aliases && cdef.aliases.length > 0)
        ? ` (${cdef.aliases.join(', ')})` : '';
      rows.push([`  ${cname}${aliases}`, (cdef && cdef.description) || '']);
    }
    const pad = Math.max(...rows.map(r => r[0].length)) + 2;
    for (const [left, right] of rows)
      lines.push(right ? left.padEnd(pad) + right : left);
  }

  if (activePos.length > 0) {
    lines.push('');
    lines.push('Arguments:');
    const rows = activePos.map(p => {
      const label = p.multiple ? `${p.name}...` : p.name;
      const meta = [];
      if (p.choices) meta.push(`choices: ${p.choices.join('|')}`);
      if (p.default !== undefined) meta.push(`default: ${p.default}`);
      const desc = [p.description || '', meta.length ? `(${meta.join(', ')})` : '']
        .filter(Boolean).join(' ');
      return [`  ${label}`, desc];
    });
    const pad = Math.max(...rows.map(r => r[0].length)) + 2;
    for (const [left, right] of rows)
      lines.push(right ? left.padEnd(pad) + right : left);
  }

  if (byLong.size > 0) {
    lines.push('');
    lines.push('Options:');
    const rows = [];
    for (const opt of byLong.values()) {
      const shortPart = opt.short ? `-${opt.short}, ` : '    ';
      const argPart = (opt.type === 'boolean' || opt.type === 'count')
        ? '' : ` <${opt.placeholder || 'VALUE'}>`;
      const left = `  ${shortPart}--${opt.name}${argPart}`;
      const meta = [];
      if (opt.required) meta.push('required');
      if (opt.choices) meta.push(`choices: ${opt.choices.join('|')}`);
      if (opt.default !== undefined) meta.push(`default: ${opt.default}`);
      const desc = [opt.description, meta.length ? `(${meta.join(', ')})` : '']
        .filter(Boolean).join(' ');
      rows.push([left, desc]);
    }
    const pad = Math.max(...rows.map(r => r[0].length)) + 2;
    for (const [left, right] of rows)
      lines.push(right ? left.padEnd(pad) + right : left);
  }

  return lines.join('\n');
}

function assignOption(values, seen, opt, val) {
  seen.add(opt.name);
  if (opt.type === 'count') {
    values[opt.name] = (values[opt.name] || 0) + 1;
  } else if (opt.multiple) {
    if (!Array.isArray(values[opt.name]))
      values[opt.name] = [];
    values[opt.name].push(val);
  } else {
    values[opt.name] = val;
  }
}

function initDefaults(values, byLong) {
  for (const opt of byLong.values()) {
    if (opt.builtin)
      continue;
    if (opt.name in values)
      continue;
    if (opt.default !== undefined) {
      values[opt.name] = opt.multiple && Array.isArray(opt.default)
        ? opt.default.slice() : opt.default;
    } else if (opt.type === 'count') {
      values[opt.name] = 0;
    } else if (opt.multiple) {
      values[opt.name] = [];
    } else if (opt.type === 'boolean') {
      values[opt.name] = false;
    }
  }
}

function parse(spec = {}, argvInput = undefined) {
  if (spec === null || spec === undefined)
    spec = {};
  if (typeof spec !== 'object')
    throw new TypeError('Cli.parse spec must be an object');

  const prog = spec.name || defaultProgramName();
  const exitOnHelp = spec.exitOnHelp !== false;
  const exitOnError = spec.exitOnError !== false;
  const argv = (argvInput !== undefined)
    ? Array.from(argvInput, String)
    : (('Process' in globalThis) ? Process.getArgs() : []);

  const hasCommands = Boolean(spec.commands && Object.keys(spec.commands).length > 0);
  const { canonical: cmdDefs, aliasToName } = resolveCommandMap(spec.commands);

  let activeCommand = null;
  let activeCmdDef = null;
  let strict = spec.strict !== false;
  let tables = buildOptionTables(spec.options, Boolean(spec.version));
  const values = Object.create(null);
  const seen = new Set();
  const rawPositionals = [];
  const rest = [];
  let preRestCount = 0;
  let seenNonOptionPositional = false;

  const handleBuiltin = opt => {
    if (opt.builtin === 'help') {
      const helpText = formatHelp(spec, activeCommand);
      if (exitOnHelp) {
        console.log(helpText);
        if ('Process' in globalThis)
          Process.exit(0);
      }
      return { command: activeCommand, values, positionals: [], namedPositionals: {}, rest: [], help: true, helpText };
    }
    if (opt.builtin === 'version') {
      const verText = `${prog} ${spec.version}`;
      if (exitOnHelp) {
        console.log(verText);
        if ('Process' in globalThis)
          Process.exit(0);
      }
      return { command: activeCommand, values, positionals: [], namedPositionals: {}, rest: [], version: true, helpText: formatHelp(spec, activeCommand) };
    }
    return null;
  };

  try {
    let i = 0;
    let afterDoubleDash = false;

    while (i < argv.length) {
      const tok = argv[i];

      if (afterDoubleDash) {
        rawPositionals.push(tok);
        rest.push(tok);
        i++;
        continue;
      }

      if (tok === '--') {
        afterDoubleDash = true;
        i++;
        continue;
      }

      /* Long option: --name, --name=value, --no-name */
      if (tok.startsWith('--') && tok.length > 2) {
        const body = tok.slice(2);
        const eqIdx = body.indexOf('=');
        const key = (eqIdx >= 0) ? body.slice(0, eqIdx) : body;
        const inlineVal = (eqIdx >= 0) ? body.slice(eqIdx + 1) : null;

        let opt = tables.byLong.get(key);
        let negated = false;
        if (!opt && key.startsWith('no-') && inlineVal === null) {
          const base = tables.byLong.get(key.slice(3));
          if (base && base.negatable) {
            opt = base;
            negated = true;
          }
        }

        if (!opt) {
          if (strict)
            throw new CliError(`unknown option '--${key}'`);
          rawPositionals.push(tok);
          preRestCount++;
          i++;
          continue;
        }

        const builtinResult = handleBuiltin(opt);
        if (builtinResult !== null)
          return builtinResult;

        if (opt.type === 'count') {
          if (inlineVal !== null)
            throw new CliError(`option '--${opt.name}' does not take a value`);
          assignOption(values, seen, opt, 1);
        } else if (opt.type === 'boolean') {
          const bval = negated
            ? false
            : (inlineVal !== null ? coerceValue(inlineVal, 'boolean', `--${opt.name}`, opt.choices) : true);
          assignOption(values, seen, opt, bval);
        } else {
          let rawVal = inlineVal;
          if (rawVal === null) {
            if (i + 1 >= argv.length)
              throw new CliError(`option '--${opt.name}' requires a value`);
            rawVal = argv[++i];
          }
          const coerced = coerceValue(rawVal, opt.type, `--${opt.name}`, opt.choices);
          assignOption(values, seen, opt, coerced);
        }

        i++;
        continue;
      }

      /* Short option(s): -v, -v=false, -vp, -p 8080, -p8080, -p=8080 */
      if (tok.startsWith('-') && tok.length > 1) {
        const firstChar = tok[1];
        if (!tables.byShort.has(firstChar) && isNegativeNumberLiteral(tok)) {
          rawPositionals.push(tok);
          preRestCount++;
          seenNonOptionPositional = true;
          i++;
          continue;
        }

        let j = 1;
        while (j < tok.length) {
          const ch = tok[j];
          const opt = tables.byShort.get(ch);
          if (!opt) {
            if (strict)
              throw new CliError(`unknown option '-${ch}'`);
            rawPositionals.push(j === 1 ? tok : '-' + tok.slice(j));
            preRestCount++;
            break;
          }

          const builtinResult = handleBuiltin(opt);
          if (builtinResult !== null)
            return builtinResult;

          if (opt.type === 'boolean') {
            if (j + 1 < tok.length && tok[j + 1] === '=') {
              const coerced = coerceValue(tok.slice(j + 2), 'boolean', `-${ch}`, opt.choices);
              assignOption(values, seen, opt, coerced);
              break;
            }
            assignOption(values, seen, opt, true);
            j++;
          } else if (opt.type === 'count') {
            assignOption(values, seen, opt, 1);
            j++;
          } else {
            let rawVal;
            if (j + 1 < tok.length) {
              rawVal = (tok[j + 1] === '=') ? tok.slice(j + 2) : tok.slice(j + 1);
            } else {
              if (i + 1 >= argv.length)
                throw new CliError(`option '-${ch}' requires a value`);
              rawVal = argv[++i];
            }
            const coerced = coerceValue(rawVal, opt.type, `-${ch}`, opt.choices);
            assignOption(values, seen, opt, coerced);
            break;
          }
        }
        i++;
        continue;
      }

      /* Subcommand dispatch before positionals */
      if (hasCommands && activeCommand === null && !seenNonOptionPositional) {
        const resolved = aliasToName.get(tok);
        if (resolved !== undefined) {
          activeCommand = resolved;
          activeCmdDef = cmdDefs.get(resolved);
          const mergedOpts = Object.assign({}, spec.options, activeCmdDef.options);
          tables = buildOptionTables(mergedOpts, false);
          if (activeCmdDef.strict !== undefined)
            strict = Boolean(activeCmdDef.strict);
          i++;
          continue;
        }
        if (!(spec.positionals && spec.positionals.length > 0))
          throw new CliError(`unknown command '${tok}'`);
      }

      rawPositionals.push(tok);
      preRestCount++;
      seenNonOptionPositional = true;
      i++;
    }

    if (hasCommands && spec.requireCommand && activeCommand === null)
      throw new CliError('missing required command');

    initDefaults(values, tables.byLong);

    for (const opt of tables.byLong.values()) {
      if (opt.required && !seen.has(opt.name))
        throw new CliError(`missing required option '--${opt.name}'`);
    }

    /* Validate & map positional arguments */
    const posSpec = activeCmdDef
      ? (activeCmdDef.positionals || [])
      : (spec.positionals || []);
    const namedPositionals = Object.create(null);
    const coercedPositionals = [];

    if (posSpec.length === 0) {
      for (const p of rawPositionals)
        coercedPositionals.push(p);
    } else {
      let idx = 0;
      for (let pi = 0; pi < posSpec.length; pi++) {
        const pdef = posSpec[pi];
        const ptype = pdef.type || 'string';

        if (pdef.multiple) {
          const collected = [];
          while (idx < rawPositionals.length) {
            const v = coerceValue(rawPositionals[idx++], ptype, `<${pdef.name}>`, pdef.choices);
            collected.push(v);
            coercedPositionals.push(v);
          }
          if (collected.length === 0 && pdef.default !== undefined) {
            namedPositionals[pdef.name] = Array.isArray(pdef.default)
              ? pdef.default.slice() : pdef.default;
          } else {
            if (pdef.required && collected.length === 0)
              throw new CliError(`missing required argument '<${pdef.name}>'`);
            namedPositionals[pdef.name] = collected;
          }
        } else if (idx < rawPositionals.length) {
          const v = coerceValue(rawPositionals[idx++], ptype, `<${pdef.name}>`, pdef.choices);
          coercedPositionals.push(v);
          namedPositionals[pdef.name] = v;
        } else if (pdef.default !== undefined) {
          namedPositionals[pdef.name] = pdef.default;
        } else if (pdef.required) {
          throw new CliError(`missing required argument '<${pdef.name}>'`);
        }
      }

      if (idx < preRestCount) {
        if (strict)
          throw new CliError(`unexpected argument '${rawPositionals[idx]}'`);
        while (idx < rawPositionals.length)
          coercedPositionals.push(rawPositionals[idx++]);
      } else if (!strict && idx < rawPositionals.length) {
        while (idx < rawPositionals.length)
          coercedPositionals.push(rawPositionals[idx++]);
      }
    }

    return {
      command: activeCommand,
      values,
      positionals: coercedPositionals,
      namedPositionals,
      rest,
      helpText: formatHelp(spec, activeCommand),
    };
  } catch (err) {
    if (err instanceof CliError && exitOnError) {
      const cmdHint = activeCommand ? `${prog} ${activeCommand}` : prog;
      console.error(`${prog}: ${err.message}`);
      console.error(`Try '${cmdHint} --help' for more information.`);
      if ('Process' in globalThis)
        Process.exit(err.exitCode);
    }
    throw err;
  }
}

export const Cli = Object.freeze({
  parse,
  formatHelp,
  CliError,
});

export default Cli;
