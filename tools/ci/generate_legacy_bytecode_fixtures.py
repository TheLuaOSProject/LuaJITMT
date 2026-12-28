#!/usr/bin/env python3
"""Generate or verify v2 bytecode fixtures using an upstream LuaJIT CLI."""
import argparse
from pathlib import Path
import subprocess

FIXTURES = Path(__file__).resolve().parents[2] / 'tests' / 'fixtures'


def big_endian(data):
    out = bytearray(data)
    out[4] ^= 1

    def uleb(pos):
        value = shift = 0
        while True:
            byte = data[pos]
            pos += 1
            value |= (byte & 127) << shift
            shift += 7
            if byte < 128:
                return value, pos

    pos = 5
    stripped = bool(data[4] & 2)
    if not stripped:
        size, pos = uleb(pos)
        pos += size
    while True:
        size, pos = uleb(pos)
        if not size:
            break
        end = pos + size
        uv = data[pos + 3]
        pos += 4
        _, pos = uleb(pos)  # GC constants.
        _, pos = uleb(pos)  # Numeric constants.
        bc, pos = uleb(pos)
        debug = lines = 0
        if not stripped:
            debug, pos = uleb(pos)
            if debug:
                _, pos = uleb(pos)
                lines, pos = uleb(pos)
        for _ in range(bc):
            out[pos:pos + 4] = data[pos:pos + 4][::-1]
            pos += 4
        for _ in range(uv):
            out[pos:pos + 2] = data[pos:pos + 2][::-1]
            pos += 2
        if debug:
            width = 1 if lines < 256 else 2 if lines < 65536 else 4
            for i in range(bc):
                slot = end - debug + i * width
                out[slot:slot + width] = data[slot:slot + width][::-1]
        pos = end
    assert pos == len(data)
    return out


def stock_dump(compiler, source, name, *, stripped=False, fr1=False, slots=None):
    # 'd' orders constant-table keys independently of the compiler's hash seed.
    mode = 'sd' if stripped else 'd'
    layout = 'tW' if fr1 else 't'
    code = f'local f = assert(load(io.read("*a"), "@{name}.lua", "{layout}"))\n'
    if slots is not None:
        code += f'assert(require("jit.util").funcinfo(f).stackslots == {slots})\n'
    code += f'io.write(string.dump(f, "{mode}"))'
    data = subprocess.check_output([compiler, '-e', code], input=source)
    flags = (0 if fr1 else 8) | (2 if stripped else 0)
    if data[:5] != b'\x1bLJ\x02' + bytes([flags]):
        raise ValueError(f'{name} requires little-endian stock v2 bytecode '
                         f'with flags {flags:#x}, got {data[:5]!r}')
    return data


def fixtures(compiler):
    def pair(stem, data):
        yield stem, data
        yield stem + '-be', big_endian(data)

    for kind, stripped in [('cells', True), ('cells', False), ('debug', False),
                           ('sharing', True), ('cell-loops', False)]:
        source = (FIXTURES / f'legacy-bytecode-{kind}.lua').read_bytes()
        name = 'stock-cell-' + kind
        data = stock_dump(compiler, source, name, stripped=stripped)
        yield from pair(kind + ('-stripped' if stripped else ''), data)

    source = (FIXTURES / 'legacy-bytecode-cells.lua').read_bytes()
    yield 'fr1', stock_dump(compiler, source, 'stock-fr1', fr1=True)

    # A valid stock frame just above the normalizer's three-scratch-slot limit.
    source = ('local x=1; local function get()return x end; '
              'local function sink(...)return ... end; return sink(' +
              ','.join(map(str, range(243))) + ')')
    yield 'wide-frame', stock_dump(compiler, source.encode(), 'wide-frame',
                                   stripped=True, slots=248)
    for count in (300, 70000):
        source = ('local function owner()\nlocal x=1\nlocal function get()return x end\n' +
                  '\n' * count + 'x=2\nreturn x+nil\nend\n' +
                  'local ok,err=pcall(owner)\n'
                  f"assert(not ok and err:match('wide%-lines.lua:{count + 5}:'))\n"
                  'return true\n')
        data = stock_dump(compiler, source.encode(), 'wide-lines')
        yield from pair(f'lines-{count}', data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stock_luajit')
    parser.add_argument('--check', action='store_true',
                        help='report stale or missing fixtures without writing files')
    args = parser.parse_args()
    # Validate every input and frame layout before writing any output.
    outputs = dict(fixtures(args.stock_luajit))
    stale = []
    for stem, data in outputs.items():
        path = FIXTURES / f'legacy-bytecode-{stem}.bc'
        if path.exists() and path.read_bytes() == data:
            continue
        if args.check:
            stale.append(path.name)
        else:
            path.write_bytes(data)
    if stale:
        raise SystemExit('Stale or missing fixtures\n' + '\n'.join(stale))


if __name__ == '__main__':
    main()
