_setUnhandledExceptionCallback(error => {
  const description = '' + error;
  let stack = null;
  let fileName = null;
  let lineNumber = 0;
  let columnNumber = 0;

  if (error instanceof Error) {
    if (error.stack !== undefined && error.stack !== null)
      stack = '' + error.stack;
    if (error.fileName !== undefined && error.fileName !== null)
      fileName = '' + error.fileName;
    if (typeof error.lineNumber === 'number') {
      lineNumber = error.lineNumber | 0;
      columnNumber = (typeof error.columnNumber === 'number') ? (error.columnNumber | 0) : 0;
    }
  }

  _emitError(description, stack, fileName, lineNumber, columnNumber);
});

Error.prepareStackTrace = (error, stack) => {
  let firstSourcePosition = null;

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
        const position = mapSourcePosition({
          source: fileName,
          line: lineNumber,
          column: columnNumber > 0 ? columnNumber - 1 : 0
        });

        if (firstSourcePosition === null)
          firstSourcePosition = position;

        return `    at ${fn} (${position.source}:${position.line}:${position.column + 1})`;
      }

      return `    at ${fn} (${fileName})`;
    });

    if (firstSourcePosition !== null) {
      error.fileName = firstSourcePosition.source;
      error.lineNumber = firstSourcePosition.line;
      error.columnNumber = firstSourcePosition.column + 1;
    }

    return frames.length > 0
      ? error.toString() + '\n' + frames.join('\n')
      : error.toString();
  }

  return error.toString();
};

/*
 * Based on https://github.com/evanw/node-source-map-support
 */

const sourceMapCache = Object.create(null);

function mapSourcePosition(position) {
  let item = sourceMapCache[position.source];
  if (item === undefined) {
    item = sourceMapCache[position.source] = {
      map: Script._findSourceMap(position.source)
    };
  }

  if (item.map !== null) {
    const originalPosition = item.map.resolve(position);

    if (originalPosition !== null)
      return originalPosition;
  }

  return position;
}
