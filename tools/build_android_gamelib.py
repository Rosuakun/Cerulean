"""Build the four locally generated LGPE modules with the Android NDK and Ninja.

The canonical Android game library build, shared by tools/dev.py and tools/pc_setup: the generated sources must come
from letsgo-recomp-main/tools/gen.py run with --simd asm at ANDROID_BASES (sdk with --hle runtime/hle/hle_symbols.txt).
"""

import argparse
import hashlib
from pathlib import Path
import subprocess


MODULES = ('main', 'sdk', 'subsdk0', 'subsdk1')
ANDROID_BASES = (0x2000000000, 0x2004000000, 0x2006000000, 0x2008000000)
CFLAGS = ('-O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label '
          '-fvisibility=hidden -fPIC')
# The released library's target flags, for both titles (they are part of the library id, and the runtime is built for
# one id). ARMv8.1 atomics inline (the RP6 and the Thor are ARMv9): the game's compare-and-swaps were calls to the
# compiler's helpers, ~2.5% of the process's CPU cycles. -O2 was tried too (2026-11-15): ~1% more.
RELEASE_CFLAGS = '-march=armv8.2-a'
# Generated files compiled at -O0, by the NSO they were generated from (module, build id hex): miscompiles found on
# device. A stem names a chunk file of the current generator's split, so it only holds for that module build.
UNOPTIMIZED = {
    ('subsdk0', '7a7ca048269ec2e6ed9a2d812a951d9f2429d099000000000000000000000000'): ('subsdk0_289',),  # Pikachu and Eevee 1.0.0
}
ID_INPUTS = (
    'tools/gen.py', 'tools/lifter.py', 'tools/analyze.py', 'tools/nso.py',
    'tools/passes.py', 'tools/patches.py', 'tools/simd_c.py', 'tools/a64interp.py',
    'tools/gamelib_entry.c', 'runtime/hle/hle_symbols.txt', 'runtime/cpu.h',
    'runtime/simd.h', 'runtime/simd_fp.h', 'runtime/gamelib.h',
    'runtime/guest_address.h',
)


class BuildError(Exception):
    """The inputs can't make a library (wrong generated sources, a bad ExeFS...), or the compile failed."""


def ninja_path(path):
    return path.as_posix().replace('$', '$$').replace(' ', '$ ').replace(':', '$:')


def compiler_flags(extra=''):
    """CFLAGS, RELEASE_CFLAGS, then extra without the RELEASE_CFLAGS it repeats (that would change only the id)."""
    release = RELEASE_CFLAGS.split()
    return ' '.join([CFLAGS, RELEASE_CFLAGS] + [flag for flag in extra.split() if flag not in release])


def library_id(cflags):
    """The id the runtime checks a library against: the generator, the headers and the compiler flags."""
    upstream = Path(__file__).resolve().parents[1] / 'letsgo-recomp-main'
    digest = hashlib.sha256()
    for name in ID_INPUTS:
        digest.update((upstream / name).read_bytes())
    digest.update((cflags + '\n').encode('ascii'))
    return digest.hexdigest()[:16] + '-base'


def nso_build_id(path):
    with path.open('rb') as nso:
        header = nso.read(0x60)
    if len(header) != 0x60 or header[:4] != b'NSO0':
        raise BuildError(f'invalid NSO header in {path}')
    return header[0x40:0x60]


def build(generated, output, exefs, clang, ninja, api=26, jobs=8, unoptimized=(), extra_cflags=''):
    """Compiles and links output/lasgame.so from the generated sources, writes lasgame.so.id; returns the id."""
    cflags = compiler_flags(extra_cflags)
    upstream = Path(__file__).resolve().parents[1] / 'letsgo-recomp-main'
    generated = Path(generated).resolve()
    output = Path(output).resolve()
    unoptimized = set(unoptimized)
    sources = []
    build_ids = []
    for module, base in zip(MODULES, ANDROID_BASES):
        directory = generated / module
        table = directory / f'{module}_table.c'
        if not table.is_file():
            raise BuildError(f'missing generated function table in {directory}')
        addresses = table.read_text(encoding='ascii').split(f'{module}_fn_addrs[] = {{\n', 1)
        first = addresses[1].split(',', 1)[0].strip().removesuffix('ull')
        if not base <= int(first, 0) < base + 0x02000000:
            raise BuildError(f'{module} was generated at the wrong base. Use {base:#x}.')
        sources.extend(sorted(directory.glob('*.c')))
        build_id = nso_build_id(Path(exefs) / module)
        build_ids.append(build_id)
        unoptimized.update(UNOPTIMIZED.get((module, build_id.hex()), ()))
    unknown = unoptimized - {source.stem for source in sources}
    if unknown:
        raise BuildError('unknown generated source stems: ' + ', '.join(sorted(unknown)))

    lib_id = library_id(cflags)
    clang = ninja_path(Path(clang).resolve())
    runtime = ninja_path(upstream / 'runtime')
    entry = ninja_path(upstream / 'tools/gamelib_entry.c')
    lines = [
        f'clang = "{clang}" --target=aarch64-linux-android{api}',
        f'flags = {cflags} -I"{runtime}"',
        'rule cc',
        '  command = $clang $flags -MMD -MF $out.d -c $in -o $out',
        '  depfile = $out.d',
        '  deps = gcc',
        '  description = CC $out',
        'rule link',
        '  command = $clang -shared -fuse-ld=lld -Wl,-soname,lasgame.so @$out.rsp -o $out',
        '  rspfile = $out.rsp',
        '  rspfile_content = $in',
        '  description = LINK $out',
        f'build obj/entry.o: cc {entry} | nso_ids.h',
        f'  flags = $flags -DGAMELIB_ID=\\"{lib_id}\\" -include nso_ids.h',
    ]
    objects = ['obj/entry.o']
    for source in sources:
        obj = f'obj/{source.stem}.o'
        objects.append(obj)
        lines.append(f'build {obj}: cc {ninja_path(source)}')
        if source.stem in unoptimized:
            lines.append('  flags = $flags -O0')
    lines.append('build lasgame.so: link ' + ' '.join(objects))

    output.mkdir(parents=True, exist_ok=True)
    (output / 'obj').mkdir(exist_ok=True)
    header = output / 'nso_ids.h'
    rows = ', '.join('{' + ', '.join(f'0x{byte:02x}' for byte in bid) + '}' for bid in build_ids)
    contents = f'#define GAMELIB_NSO_IDS {{ {rows} }}\n'
    if not header.exists() or header.read_text(encoding='ascii') != contents:
        header.write_text(contents, encoding='ascii')
    (output / 'build.ninja').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    result = subprocess.run([str(Path(ninja).resolve()), '-C', str(output), '-j', str(jobs)])
    if result.returncode:
        raise BuildError(f'ninja failed with exit code {result.returncode}')
    (output / 'lasgame.so.id').write_text(lib_id + '\n', encoding='ascii')
    return lib_id


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('generated', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--exefs', type=Path, required=True, help='ExeFS used to generate the four modules.')
    parser.add_argument('--clang', type=Path, required=True)
    parser.add_argument('--ninja', type=Path, required=True)
    parser.add_argument('--api', type=int, default=26)
    parser.add_argument('-j', '--jobs', type=int, default=8)
    parser.add_argument('--unoptimized', action='append', default=[], metavar='STEM',
                        help='Also compile the named generated source stem at -O0 (repeatable; UNOPTIMIZED applies '
                             'by itself).')
    parser.add_argument('--cflags', default='',
                        help='Extra compiler flags after CFLAGS and RELEASE_CFLAGS (part of the library id).')
    args = parser.parse_args()
    try:
        build(args.generated, args.output, args.exefs, args.clang, args.ninja, args.api, args.jobs,
              args.unoptimized, args.cflags)
    except BuildError as error:
        parser.exit(1, f'{parser.prog}: error: {error}\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
