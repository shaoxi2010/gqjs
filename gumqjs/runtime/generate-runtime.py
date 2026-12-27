import subprocess
import sys
from dataclasses import dataclass
from io import StringIO
from pathlib import Path
from typing import List


@dataclass
class JSSource:
    name: str
    path: Path


def main(argv):
    output_dir, priv_dir, input_dir, quickcompile = [
        Path(d).resolve() for d in argv[1:5]
    ]
    sources = [Path(d).resolve() for d in argv[5:]]

    try:
        generate_runtime(sources, output_dir, priv_dir, input_dir, quickcompile)
    except Exception as e:
        print(e, file=sys.stderr)
        sys.exit(1)


def generate_runtime(
    sources: List[Path],
    output_dir: Path,
    priv_dir: Path,
    input_dir: Path,
    quickcompile: Path,
):
    js_sources = [
        JSSource("/".join(s.relative_to(input_dir / "runtime").parts), s)
        for s in sources
        if s.suffix == ".js"
    ]

    with OutputFile(output_dir / "gumquick-runtime.h") as out:
        out.write(
            """\
typedef struct _GumQuickRuntimeModule GumQuickRuntimeModule;

struct _GumQuickRuntimeModule
{
  const gchar * name;
  gconstpointer bytecode;
  gsize bytecode_size;
};
"""
        )

        subprocess.run(
            [quickcompile, priv_dir, input_dir]
            + [s.path.relative_to(input_dir) for s in js_sources],
            check=True,
        )

        modules = []
        for source in js_sources:
            stem = source.path.stem
            bytecode = (priv_dir / f"{stem}.qjs").read_bytes()
            ident = f"gumquick_{identifier(stem)}_bytecode"

            out.write(f"\nstatic const guint8 {ident}[{len(bytecode)}] =\n{{")
            write_bytes(bytecode, out)
            out.write("\n};\n")
            modules.append((source.name, ident, len(bytecode)))

        out.write("\nstatic const GumQuickRuntimeModule gumjs_runtime_modules[] =\n{")
        for name, ident, size in modules:
            out.write(f'\n  {{ "{name}", {ident}, {size} }},')
        out.write("\n  { NULL, NULL, 0 }\n};")


def write_bytes(data: bytes, sink: StringIO):
    sink.write("\n  ")
    line_length = 0
    for offset, b in enumerate(data):
        if offset > 0:
            sink.write(",")
            line_length += 1
        if line_length >= 70:
            sink.write("\n  ")
            line_length = 0
        token = str(b)
        sink.write(token)
        line_length += len(token)


def identifier(filename: str) -> str:
    return "".join(c.lower() if c.isalnum() else "_" for c in filename)


class OutputFile:
    def __init__(self, output_path: Path):
        self._output_path = output_path
        self._io = StringIO()

    def __enter__(self):
        return self._io

    def __exit__(self, *exc):
        result = self._io.getvalue()
        if self._output_path.exists():
            if self._output_path.read_text(encoding="utf-8") == result:
                return False
        self._output_path.write_text(result, encoding="utf-8")
        return False


if __name__ == "__main__":
    main(sys.argv)
