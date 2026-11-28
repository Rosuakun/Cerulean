"""Cerulean PC setup: make the Android game package from your own Let's Go dump.

    py -3 tools/pc_setup/cerulean_setup.py <dump> [--out DIR] [--push]

<dump> is an .xci or .nsp (decrypted with hactool and your prod.keys), or a folder that holds exefs/ (main, main.npdm,
sdk, subsdk0, subsdk1...) and romfs.bin. The package is <out>/<pikachu|eevee>/: exefs/, romfs.bin, lasgame.so and
lasgame.so.id. --push copies it to the connected Android device with adb; otherwise copy the folder yourself (README.md).

Nothing is downloaded. Key files are only handed to hactool by path; their contents are never printed or copied.
"""

import argparse
import concurrent.futures
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools'))
import build_android_gamelib as gamelib  # noqa: E402  (the canonical compile/link/id step)

GENERATOR = REPO / 'letsgo-recomp-main/tools/gen.py'
HLE_SYMBOLS = REPO / 'letsgo-recomp-main/runtime/hle/hle_symbols.txt'
PACKAGE = 'dev.lgpe.port'
DEVICE_GAMES = f'/sdcard/Android/data/{PACKAGE}/files/games'
TITLES = {0x010003F003A34000: 'pikachu', 0x0100187003A36000: 'eevee'}  # program ids (main.npdm ACI0)
EXEFS_FILES = ('main', 'main.npdm', 'sdk', 'subsdk0', 'subsdk1')  # (what the app and the generator need)
CLANG = 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'


class SetupError(Exception):
    pass


def step(text):
    print(f'\n== {text}', flush=True)


# ------------------------------------------------------------------ finding the tools
def sdk_roots():
    roots = [os.environ.get(name) for name in ('ANDROID_HOME', 'ANDROID_SDK_ROOT')]
    if os.environ.get('LOCALAPPDATA'):
        roots.append(str(Path(os.environ['LOCALAPPDATA']) / 'Android/Sdk'))
    return [Path(r) for r in roots if r and Path(r).is_dir()]


def newest(paths):
    """The path with the highest version-like name (ndk/27.1.12297006 over ndk/26.3...)."""
    key = lambda p: [int(n) for n in re.findall(r'\d+', p.name)]  # noqa: E731
    return max(paths, key=key, default=None)


def find_ndk(given):
    candidates = [given] if given else [os.environ.get(n) for n in ('ANDROID_NDK_HOME', 'ANDROID_NDK_ROOT', 'ANDROID_NDK')]
    candidates = [Path(c) for c in candidates if c]
    if not given:
        for root in sdk_roots():
            ndk = newest([p for p in (root / 'ndk').glob('*') if (p / CLANG).is_file()])
            candidates += [ndk] if ndk else []
            candidates.append(root / 'ndk-bundle')
    for ndk in candidates:
        if (ndk / CLANG).is_file():
            return ndk
    raise SetupError(
        'The Android NDK was not found' + (f' at {given}' if given else '') + '.\n'
        'Install it (free, from Google): Android Studio > SDK Manager > SDK Tools > "NDK (Side by side)", or the '
        'Windows zip from https://developer.android.com/ndk/downloads (unpack it anywhere).\n'
        'Then pass --ndk <folder> or set ANDROID_NDK_HOME to the folder that holds toolchains/.')


def find_ninja(given):
    candidates = [Path(given)] if given else []
    if not given:
        which = shutil.which('ninja')
        candidates += [Path(which)] if which else []
        candidates.append(Path(__file__).resolve().parent / 'ninja.exe')
        for root in sdk_roots():
            cmake = newest([p for p in (root / 'cmake').glob('*') if (p / 'bin/ninja.exe').is_file()])
            candidates += [cmake / 'bin/ninja.exe'] if cmake else []
    for ninja in candidates:
        if ninja.is_file():
            return ninja
    raise SetupError(
        'Ninja was not found' + (f' at {given}' if given else '') + '.\n'
        'Get ninja-win.zip from https://github.com/ninja-build/ninja/releases (one ninja.exe), or install "CMake" in '
        'Android Studio\'s SDK Manager (it includes ninja). Put ninja.exe on PATH or next to this script, or pass '
        '--ninja <path>.')


def find_hactool(given):
    if given:
        if Path(given).is_file():
            return Path(given).resolve()  # (a bare relative name is not found by CreateProcess)
        raise SetupError(f'hactool not found at {given}')
    which = shutil.which('hactool')
    for path in ([Path(which)] if which else []) + [Path(__file__).resolve().parent / 'hactool.exe',
                                                    Path.cwd() / 'hactool.exe', REPO / 'hactool.exe']:
        if path.is_file():
            return path
    raise SetupError(
        'hactool is needed to read an .xci or .nsp. Build it from https://github.com/SciresM/hactool (ISC license) or '
        'use a release build, then put hactool.exe on PATH or next to this script, or pass --hactool <path>.\n'
        'Or extract exefs/ and romfs.bin yourself and give this tool that folder.')


def find_keys(given):
    """prod.keys, by path only (never read here)."""
    if given:
        path = Path(given)
        path = path / 'prod.keys' if path.is_dir() else path
    else:
        path = Path(os.environ.get('USERPROFILE', Path.home())) / '.switch/prod.keys'
    if not path.is_file():
        raise SetupError(f'prod.keys not found at {path}. Dump your own keys from your console (Lockpick_RCM) and '
                         'pass --keys <prod.keys or its folder>.')
    return path


def find_adb(given):
    if given:
        return Path(given)
    which = shutil.which('adb')
    if which:
        return Path(which)
    for root in sdk_roots():
        if (root / 'platform-tools/adb.exe').is_file():
            return root / 'platform-tools/adb.exe'
    raise SetupError('adb was not found. Install Android SDK Platform-Tools (https://developer.android.com/tools/'
                     'releases/platform-tools), put adb on PATH or pass --adb <path>. Or copy the package by hand.')


def check_generator():
    """The generator's own imports, before the long steps (a missing module shows here, not after extracting)."""
    result = subprocess.run([sys.executable, str(GENERATOR), '--help'], cwd=GENERATOR.parent,
                            capture_output=True, text=True)
    if result.returncode:
        last = (result.stderr.strip().splitlines() or ['(no output)'])[-1]
        raise SetupError(f'The generator ({GENERATOR.name}) does not start with {sys.executable}:\n  {last}\n'
                         'If a module is missing, install it into this Python yourself (for example '
                         '`py -3 -m pip install <module>`); this tool installs nothing.')


# ------------------------------------------------------------------ hactool (its output can hold key data: never shown)
def hactool(tool, keys, args, env=None):
    cmd = [str(tool), '-k', str(keys)]
    if suppresses_keys(tool):
        cmd.append('--suppresskeys')
    result = subprocess.run(cmd + [str(a) for a in args], capture_output=True, text=True, errors='replace', env=env)
    output = result.stdout + result.stderr
    # (hactool exits 0 on most failures: its messages say what went wrong)
    if result.returncode or re.search(r'^\s*(\[ERROR\]|Error:|Failed)', output, re.M):
        raise SetupError(f'hactool failed on {args[-1]}:\n' + safe_lines(output))
    return output


_SUPPRESS = {}


def suppresses_keys(tool):
    if tool not in _SUPPRESS:
        usage = subprocess.run([str(tool)], capture_output=True, text=True, errors='replace')
        _SUPPRESS[tool] = '--suppresskeys' in usage.stdout + usage.stderr
    return _SUPPRESS[tool]


def safe_lines(output, limit=12):
    """hactool's messages without anything that could be key material (no line with a long hex run)."""
    lines = [l.strip() for l in output.splitlines()
             if l.strip() and not re.search(r'[0-9A-Fa-f]{16}', l) and 'key' not in l.lower().split(':')[0]]
    warn = [l for l in lines if re.match(r'(\[WARN\]|\[ERROR\]|Error|Failed|Invalid|Unable)', l)]
    return '\n'.join('  ' + l for l in (warn or lines)[-limit:]) or '  (no readable message)'


def nca_info(tool, keys, nca, env, extra=()):
    """(content type, title id, whether the content key is unknown: a rights-id title without its title.keys entry)."""
    info = hactool(tool, keys, [*extra, '-i', '-t', 'nca', nca], env=env)
    content = re.search(r'^Content Type:\s*(\w+)', info, re.M)
    title = re.search(r'^Title ID:\s*([0-9A-Fa-f]{16})', info, re.M)
    no_titlekey = bool(re.search(r'^Titlekey:\s*Unknown|Unable to match rights id', info, re.M | re.I))
    return content.group(1) if content else '', int(title.group(1), 16) if title else 0, no_titlekey


def hactool_env(keys):
    """hactool reads title.keys only from %USERPROFILE%\\.switch (or <XDG_CONFIG_HOME>\\switch): when prod.keys is in
    a folder named .switch or switch, point it there for its title.keys too."""
    env = dict(os.environ)
    folder = keys.parent
    if folder.name.lower() == '.switch':
        env['HOME'] = env['USERPROFILE'] = str(folder.parent)
    elif folder.name.lower() == 'switch':
        env['XDG_CONFIG_HOME'] = str(folder.parent)
    return env


def ticket_titlekey(contents):
    """hactool's --titlekey argument from the dump's own ticket (an .nsp usually carries one): the encrypted title key
    of a common ticket, which hactool decrypts with the console's titlekek. Empty when there is not exactly one common
    ticket (title.keys is then the only source)."""
    keys = []
    for tik in contents.glob('*.tik'):
        data = tik.read_bytes()
        # (signature type 0x10004 = RSA-2048: 0x140 bytes of signature and padding, then the ticket data; title key
        # block at data +0x40, key type at data +0x141: 0 common, 1 personalized - only a common one can be used)
        if len(data) >= 0x2c0 and int.from_bytes(data[0:4], 'little') == 0x10004 and data[0x281] == 0:
            keys.append(data[0x180:0x190].hex())
    return [f'--titlekey={keys[0]}'] if len(keys) == 1 else []


def extract_dump(dump, keys, tool, work, package):
    """Program NCA of an .xci/.nsp -> package/exefs and package/romfs.bin."""
    env = hactool_env(keys)
    contents = work / 'contents'
    if contents.exists():
        shutil.rmtree(contents)
    kind = dump.suffix.lower()
    step(f'Unpacking {dump.name} (this takes a few minutes and about {dump.stat().st_size / 2**30:.0f} GB of '
         f'temporary space in {work})')
    if kind == '.xci':
        hactool(tool, keys, ['-t', 'xci', f'--securedir={contents}', dump], env=env)
    else:
        hactool(tool, keys, ['-t', 'pfs0', f'--outdir={contents}', dump], env=env)
    try:
        program, readable = None, 0
        titlekey = ticket_titlekey(contents)  # (never printed: hactool's errors show only the file name)
        for nca in sorted(contents.glob('*.nca')):
            content, title, no_titlekey = nca_info(tool, keys, nca, env, titlekey)
            readable += bool(content)
            if content.lower() == 'program' and title in TITLES:  # (the base game: an update has another id)
                program = (nca, title, no_titlekey)
        if not readable:
            raise SetupError(f'hactool could not read any content of {dump.name}: {keys} is missing keys or is not '
                             'your console\'s prod.keys (dump it again with an up-to-date Lockpick_RCM).')
        if not program:
            raise SetupError(f'No Let\'s Go, Pikachu! or Eevee! base program in {dump.name}. (Update and DLC files '
                             'alone are not enough: give the base game dump.)')
        nca, title, no_titlekey = program
        if no_titlekey:
            raise SetupError('This dump needs its title key: put your console\'s title.keys in '
                             '%USERPROFILE%\\.switch\\ (where hactool looks for it), or next to prod.keys in a folder '
                             'named .switch or switch, and run again.')
        step(f'Extracting the game files of {TITLES[title]} (exefs and romfs.bin)')
        if package.joinpath('exefs').exists():
            shutil.rmtree(package / 'exefs')
        # (an earlier run's romfs.bin can be a hard link to the user's own file: never write through it)
        (package / 'romfs.bin').unlink(missing_ok=True)
        hactool(tool, keys, [*titlekey, '-t', 'nca', f'--exefsdir={package / "exefs"}',
                             f'--romfs={package / "romfs.bin"}', nca], env=env)
    finally:
        shutil.rmtree(contents, ignore_errors=True)


# ------------------------------------------------------------------ an extracted folder
def find_extracted(folder, depth=0):
    """(exefs folder, romfs.bin) under folder, a few levels deep like the app's own setup (dump tools nest them)."""
    exefs = folder if (folder / 'main').is_file() and (folder / 'main.npdm').is_file() else None
    romfs = folder / 'romfs.bin' if (folder / 'romfs.bin').is_file() else None
    if depth < 5:
        for sub in sorted(p for p in folder.iterdir() if p.is_dir() and p.name != 'romfs'):
            if exefs and romfs:
                break
            e, r = find_extracted(sub, depth + 1)
            exefs, romfs = exefs or e, romfs or r
    return exefs, romfs


def link_or_copy(src, dst):
    dst.unlink(missing_ok=True)
    try:
        os.link(src, dst)  # (same drive: no second copy of 4 GB)
    except OSError:
        shutil.copyfile(src, dst)


def import_extracted(folder, package):
    exefs, romfs = find_extracted(folder)
    if not exefs:
        raise SetupError(f'No exefs (a folder with main and main.npdm) under {folder}.')
    if not romfs:
        hint = (' It has a romfs/ folder: this tool needs the romfs.bin image instead. Give it the .xci/.nsp, or '
                'make romfs.bin with hactool (`hactool -k prod.keys --romfs=romfs.bin <program>.nca`).'
                if any(folder.rglob('romfs')) else '')
        raise SetupError(f'No romfs.bin under {folder}.{hint}')
    step(f'Copying the game files from {exefs} and {romfs}')
    if package.joinpath('exefs').exists():
        shutil.rmtree(package / 'exefs')
    shutil.copytree(exefs, package / 'exefs')
    link_or_copy(romfs, package / 'romfs.bin')


# ------------------------------------------------------------------ checks
def program_id(npdm):
    data = npdm.read_bytes()
    if data[:4] != b'META' or len(data) < 0x80:
        return 0
    aci = struct.unpack_from('<I', data, 0x70)[0]
    if data[aci:aci + 4] != b'ACI0' or len(data) < aci + 0x18:
        return 0
    return struct.unpack_from('<Q', data, aci + 0x10)[0]


def check_package(package):
    """The title of the files in package; raises when exefs or romfs.bin can't be the game."""
    exefs = package / 'exefs'
    missing = [name for name in EXEFS_FILES if not (exefs / name).is_file()]
    if missing:
        raise SetupError(f'exefs is missing {", ".join(missing)}')
    title = TITLES.get(program_id(exefs / 'main.npdm'))
    if not title:
        raise SetupError('exefs/main.npdm is not Let\'s Go, Pikachu! or Eevee!')
    # A raw RomFS (header size 0x50), not the IVFC image some tools write (the app's check: runtime/romfs_build.c).
    romfs = package / 'romfs.bin'
    with romfs.open('rb') as f:
        header = f.read(0x50)
    size = romfs.stat().st_size
    if header[:4] == b'IVFC':
        raise SetupError('romfs.bin is an IVFC image, not a plain RomFS: extract it with hactool --romfs=<file>.')
    if len(header) < 0x50 or struct.unpack_from('<Q', header)[0] != 0x50 or struct.unpack_from('<Q', header, 0x48)[0] > size:
        raise SetupError(f'romfs.bin is not a RomFS image ({size} bytes)')
    return title


# ------------------------------------------------------------------ generate, build
def generate(exefs, generated, logs):
    """gen.py for the four modules at once (as the app's own setup runs it), at the Android bases."""
    logs.mkdir(parents=True, exist_ok=True)
    def run(module, base):
        cmd = [sys.executable, str(GENERATOR), module, str(exefs / module), f'{base:#x}', str(generated / module),
               '--simd', 'asm']
        if module == 'sdk':
            cmd += ['--hle', str(HLE_SYMBOLS)]
        log = logs / f'gen_{module}.log'
        with log.open('w', encoding='utf-8') as out:
            code = subprocess.run(cmd, cwd=GENERATOR.parent, stdout=out, stderr=subprocess.STDOUT).returncode
        return module, code, log
    with concurrent.futures.ThreadPoolExecutor(len(gamelib.MODULES)) as pool:
        results = list(pool.map(run, gamelib.MODULES, gamelib.ANDROID_BASES))
    for module, code, log in results:
        if code:
            tail = '\n'.join(log.read_text(encoding='utf-8', errors='replace').splitlines()[-8:])
            raise SetupError(f'The generator failed on {module} (exit {code}); {log}:\n{tail}')


def push(package, title, adb, serial):
    """adb push of the package to the app's games folder (the app must have been opened once: it makes files/)."""
    env = dict(os.environ, MSYS_NO_PATHCONV='1')
    if not serial:
        out = subprocess.run([str(adb), 'devices'], capture_output=True, text=True, env=env).stdout
        devices = [l.split()[0] for l in out.splitlines()[1:] if l.strip().endswith('device')]
        if len(devices) != 1:
            raise SetupError(f'{len(devices)} devices are connected and authorized; connect one, or pass --serial.\n'
                             + out.strip())
        serial = devices[0]
    dest = f'{DEVICE_GAMES}/{title}'
    def adb_run(*args):
        print('>', 'adb', *args, flush=True)
        if subprocess.run([str(adb), '-s', serial, *args], env=env).returncode:
            raise SetupError(f'adb {args[0]} failed')
    step(f'Copying the package to {serial}:{dest}')
    # The folders are made by the shell and the files pushed one by one: `adb push` of a folder fails under the app's
    # storage on Android 13 ("secure_mkdirs failed: Operation not permitted").
    adb_run('shell', f'rm -rf "{dest}/exefs" "{dest}/lasgame.so" "{dest}/lasgame.so.id" && mkdir -p "{dest}/exefs"')
    files = [f'exefs/{f.name}' for f in sorted((package / 'exefs').iterdir()) if f.is_file()]
    for name in (*files, 'romfs.bin', 'lasgame.so.id', 'lasgame.so'):  # (lasgame.so last: the picker waits for it)
        adb_run('push', str(package / name), f'{dest}/{name}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('dump', type=Path, help='.xci, .nsp, or a folder with exefs/ and romfs.bin')
    p.add_argument('--out', type=Path, default=Path.cwd() / 'cerulean-games',
                   help='output folder: the package goes in <out>/<title>, build files in <out>/build/<title> '
                        '(default: ./cerulean-games)')
    p.add_argument('--keys', help='prod.keys, or its folder (default: %%USERPROFILE%%\\.switch\\prod.keys); '
                                  '.xci/.nsp only')
    p.add_argument('--hactool', help='hactool.exe (default: PATH, next to this script, the current folder)')
    p.add_argument('--ndk', help='Android NDK folder (default: ANDROID_NDK_HOME, ANDROID_NDK_ROOT, the Android SDK\'s ndk/)')
    p.add_argument('--ninja', help='ninja.exe (default: PATH, next to this script, the Android SDK\'s cmake/)')
    p.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4, help='compile jobs (default: all cores)')
    p.add_argument('--push', action='store_true', help='copy the package to the connected Android device with adb')
    p.add_argument('--adb', help='adb.exe (default: PATH, the Android SDK\'s platform-tools/)')
    p.add_argument('--serial', help='adb device serial, when more than one is connected')
    p.add_argument('--keep-build', action='store_true', help='keep <out>/build (generated C and objects, ~4 GB): a '
                                                             'later run only rebuilds what changed')
    args = p.parse_args()
    try:
        dump = args.dump.resolve()
        if not dump.exists():
            raise SetupError(f'{dump} does not exist')
        packed = dump.is_file()
        if packed and dump.suffix.lower() not in ('.xci', '.nsp'):
            raise SetupError(f'{dump.name}: give an .xci, an .nsp or an extracted folder (.xcz/.nsz: decompress first)')
        ndk, ninja = find_ndk(args.ndk), find_ninja(args.ninja)
        keys, tool = (find_keys(args.keys), find_hactool(args.hactool)) if packed else (None, None)
        adb = find_adb(args.adb) if args.push else None
        check_generator()
        print(f'NDK {ndk}\nninja {ninja}' + (f'\nhactool {tool}\nkeys {keys}' if packed else ''))

        out = args.out.resolve()
        staging = out / 'build/incoming'
        staging.mkdir(parents=True, exist_ok=True)
        if packed:
            extract_dump(dump, keys, tool, out / 'build', staging)
        else:
            import_extracted(dump, staging)
        title = check_package(staging)
        package, build = out / title, out / 'build' / title
        if package.exists():
            shutil.rmtree(package)
        staging.rename(package)
        print(f'{title}: main build {(package / "exefs/main").read_bytes()[0x40:0x48].hex()}')

        step('Translating the game code to C (gen.py, a few minutes)')
        generate(package / 'exefs', build / 'generated', build)
        step(f'Compiling lasgame.so with {args.jobs} jobs (5-30 minutes, by the PC)')
        lib_id = gamelib.build(build / 'generated', build / 'lib', package / 'exefs', ndk / CLANG, ninja,
                               jobs=args.jobs)
        for name in ('lasgame.so', 'lasgame.so.id'):
            shutil.copyfile(build / 'lib' / name, package / name)
        if not args.keep_build:
            shutil.rmtree(build, ignore_errors=True)
            if not any((out / 'build').iterdir()):
                (out / 'build').rmdir()
        step(f'Done: {package} (library id {lib_id})')
        if args.push:
            push(package, title, adb, args.serial)
            print('Open Cerulean and pick the game.')
        else:
            print(f'Copy the {title} folder to the device\'s {DEVICE_GAMES}/ (README.md), then pick the game.')
    except (SetupError, gamelib.BuildError) as error:
        sys.exit(f'\nError: {error}')
    except KeyboardInterrupt:
        sys.exit('\nStopped.')


if __name__ == '__main__':
    main()
