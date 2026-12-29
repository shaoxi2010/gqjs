function safeToString(value) {
  if (typeof value === 'symbol')
    return value.toString();
  try {
    return String(value);
  } catch {
    try {
      return Object.prototype.toString.call(value);
    } catch {
      return '<unprintable error>';
    }
  }
}

const _emitErrorFn = _emitError;

_setUnhandledExceptionCallback(error => {
  const description = safeToString(error);
  let stack = null;
  let fileName = null;
  let lineNumber = 0;
  let columnNumber = 0;

  if (error instanceof Error) {
    try {
      if (error.stack !== undefined && error.stack !== null)
        stack = safeToString(error.stack);
    } catch {}
    try {
      if (error.fileName !== undefined && error.fileName !== null)
        fileName = safeToString(error.fileName);
    } catch {}
    try {
      if (typeof error.lineNumber === 'number') {
        lineNumber = error.lineNumber | 0;
        columnNumber = (typeof error.columnNumber === 'number') ? (error.columnNumber | 0) : 0;
      }
    } catch {}
  }

  _emitErrorFn(description, stack, fileName, lineNumber, columnNumber);
});

Error.prepareStackTrace = (error, stack) => {
  let firstSourcePosition = null;
  let header;
  try {
    header = Error.prototype.toString.call(error);
  } catch {
    header = safeToString(error);
  }

  /* quickjs-ng passes V8-compatible CallSite[] instead of a raw string. */
  if (Array.isArray(stack)) {
    const frames = stack.map(site => {
      const fn = site.getFunctionName() || '<anonymous>';
      const fileName = site.getFileName();
      const lineNumber = site.getLineNumber();
      const columnNumber = site.getColumnNumber();

      if (site.isNative() || !fileName) {
        return `    at ${fn} (native)`;
      }

      if (lineNumber > 0) {
        const position = {
          source: fileName,
          line: lineNumber,
          column: columnNumber > 0 ? columnNumber : 1
        };

        if (firstSourcePosition === null)
          firstSourcePosition = position;

        return `    at ${fn} (${position.source}:${position.line}:${position.column})`;
      }

      return `    at ${fn} (${fileName})`;
    });

    if (firstSourcePosition !== null) {
      try {
        error.fileName = firstSourcePosition.source;
        error.lineNumber = firstSourcePosition.line;
        error.columnNumber = firstSourcePosition.column;
      } catch {}
    }

    return frames.length > 0
      ? header + '\n' + frames.join('\n')
      : header;
  }

  return header;
};
