"""The setup kit: what the Android app needs to set a game up on the device, with no PC.

The app's setup (letsgo-recomp-main/runtime/gamesetup.c, gamebuild.c; android/.../SetupService.java) runs the
generator (letsgo-recomp-main/tools/gen.py) with CPython and compiles its C with clang, both carried by the APK:

  <out>/jniLibs/arm64-v8a/   clang, lld and their libraries (tools/clang_kit.py), libpython3.15.so (the official CPython
                             Android package). Android runs programs only from the APK's native library folder.
  <out>/assets/setup-kit.zip unpacked once per kit version into the app's files (SetupService.unpackKit):
                               python/lib/python3.15/   the standard library (tests, IDLE, Tk, pip left out) and its
                                                        extension modules (lib-dynload: loaded from the app's files)
                               gamelib-src/             the generator's Python files and the headers the game code is
                                                        compiled against: exactly the files hashed into the game library
                                                        id (library_id), at their paths in letsgo-recomp-main/
                               clang/lib/clang/21/      clang's headers and builtins
                               sysroot/                 the NDK's C headers and the libc/libm/libdl stubs for one API level
  <out>/assets/setup-kit.version   the zip's SHA-256 (the app unpacks again only when it changes)
  <out>/assets/licenses/     the licenses of what the kit carries
  <out>/python-dev/          Python's headers and libpython3.15.so, for linking the Python launcher (android/native/)

The game library id (build_android_gamelib.library_id) is the contract between the runtime, the device's build and
the PC tools: gamelib-src/ carries exactly the files it hashes, and the runtime is built with the id and the flags
(tools/dev.py), so the device computes nothing of its own.
"""
import ast
import hashlib
import io
from pathlib import Path
import sys
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / 'letsgo-recomp-main'
sys.path.insert(0, str(ROOT / 'tools'))
import build_android_gamelib  # noqa: E402  (ID_INPUTS: the files the id hashes)
import clang_kit  # noqa: E402

# The Android API level the game library is built for (on the PC by build_android_gamelib.py --api, its default).
GAMELIB_API = 26
PYTHON_SHA256 = 'cfd4f0fdaff465ba62ebf3c3df2c8c410d0802fef3f98897082460df704cfef6'
PYTHON = 'python3.15'
PYLIB = f'prefix/lib/{PYTHON}/'
# Not needed to run the generator: tests, IDLE, Tk, pip's bundled wheels, docs, the packages of extension modules
# left out below.
STDLIB_SKIP = {'test', 'idlelib', 'tkinter', 'turtledemo', 'ensurepip', 'pydoc_data', 'sqlite3', '__phello__',
               'site-packages'}
# Extension modules left out: CPython's own tests, and those that need OpenSSL or SQLite (not shipped).
DYNLOAD_SKIP = ('_test', '_xxtestfuzz', 'xxlimited', 'xxsubtype', '_ctypes_test', '_ssl.', '_hashlib.', '_sqlite3.',
                '_remote_debugging.')
HACTOOL = UPSTREAM / 'third_party/hactool'
ZIP_DATE = (2026, 1, 1, 0, 0, 0)


def generator_files():
    """The generator's own modules (gen.py and every tools/*.py it imports, read from the source: the list follows
    the generator as it changes), the id's inputs, and the data files the generator reads when present."""
    tools = UPSTREAM / 'tools'
    seen, todo = set(), ['gen']
    while todo:
        module = todo.pop()
        path = tools / f'{module}.py'
        if module in seen or not path.is_file():
            continue
        seen.add(module)
        for node in ast.walk(ast.parse(path.read_text(encoding='utf-8'), str(path))):
            if isinstance(node, ast.Import):
                todo += [a.name.split('.')[0] for a in node.names]
            elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
                todo.append(node.module.split('.')[0])
    names = {f'tools/{m}.py' for m in seen} | set(build_android_gamelib.ID_INPUTS)
    if (tools / 'rando/patch_variants.json').is_file():
        names.add('tools/rando/patch_variants.json')
    return sorted(names)


def python_files(package):
    """{path in the kit: bytes} of the standard library, and the files for linking the launcher."""
    data = Path(package).read_bytes()
    if hashlib.sha256(data).hexdigest() != PYTHON_SHA256:
        sys.exit(f'{package}: SHA-256 does not match the pinned CPython {PYTHON} Android package')
    kit, dev = {}, {}
    with tarfile.open(fileobj=io.BytesIO(data)) as tar:
        for member in tar.getmembers():
            name = member.name.removeprefix('./')
            if not member.isfile():
                continue
            if name.startswith(f'prefix/include/{PYTHON}/') or name == f'prefix/lib/lib{PYTHON}.so':
                dev[name.removeprefix('prefix/')] = tar.extractfile(member).read()
            if not name.startswith(PYLIB):
                continue
            rel = name[len(PYLIB):]
            top = rel.split('/')[0]
            if top in STDLIB_SKIP or '/__pycache__/' in f'/{rel}' or top.startswith('config-'):
                continue
            if top == 'lib-dynload' and rel.split('/')[-1].startswith(DYNLOAD_SKIP):
                continue
            kit[f'python/lib/{PYTHON}/{rel}'] = tar.extractfile(member).read()
    return kit, dev


def write_zip(path, files):
    """Deterministic (sorted, fixed dates): the same files give the same zip and the same kit version."""
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name in sorted(files):
            info = zipfile.ZipInfo(name, ZIP_DATE)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, files[name])
    data = buffer.getvalue()
    clang_kit.write_if_changed(path, data)
    return hashlib.sha256(data).hexdigest()


def build(ndk, out, clang_cache, python_package):
    out = Path(out)
    (out / 'assets' / 'licenses').mkdir(parents=True, exist_ok=True)
    libs = out / 'jniLibs' / 'arm64-v8a'
    files, compiler_licenses = clang_kit.build(str(ndk), str(out), str(clang_cache), GAMELIB_API)
    stdlib, dev = python_files(python_package)
    files.update(stdlib)
    for name in generator_files():
        files[f'gamelib-src/{name}'] = (UPSTREAM / name).read_bytes()
    clang_kit.write_if_changed(libs / f'lib{PYTHON}.so', dev.pop(f'lib/lib{PYTHON}.so'))
    for name, data in dev.items():
        target = out / 'python-dev' / name
        target.parent.mkdir(parents=True, exist_ok=True)
        clang_kit.write_if_changed(target, data)
    (out / 'python-dev' / 'lib').mkdir(parents=True, exist_ok=True)
    clang_kit.write_if_changed(out / 'python-dev' / 'lib' / f'lib{PYTHON}.so', (libs / f'lib{PYTHON}.so').read_bytes())

    version = write_zip(out / 'assets' / 'setup-kit.zip', files)
    clang_kit.write_if_changed(out / 'assets' / 'setup-kit.version', (version + '\n').encode('ascii'))
    licenses = out / 'assets' / 'licenses'
    for name, data in compiler_licenses.items():
        (licenses / name).parent.mkdir(parents=True, exist_ok=True)
        clang_kit.write_if_changed(licenses / name, data)
    clang_kit.write_if_changed(licenses / 'Python.txt', stdlib[f'python/lib/{PYTHON}/LICENSE.txt'])
    clang_kit.write_if_changed(licenses / 'hactool.txt', (HACTOOL / 'LICENSE').read_bytes())
    clang_kit.write_if_changed(licenses / 'mbedtls.txt', (HACTOOL / 'mbedtls/apache-2.0.txt').read_bytes())
    clang_kit.write_if_changed(licenses / 'AndroidNDK.txt', (Path(ndk) / 'NOTICE').read_bytes())
    clang_kit.write_if_changed(licenses / 'NOTICES.md', (ROOT / 'android/THIRD_PARTY_NOTICES.md').read_bytes())
    size = sum(f.stat().st_size for f in libs.iterdir())
    print(f'setup kit: {len(files)} files, assets/setup-kit.zip {(out / "assets/setup-kit.zip").stat().st_size / 1048576:.0f} MB '
          f'(version {version[:12]}), {size / 1048576:.0f} MB of programs and libraries', flush=True)
