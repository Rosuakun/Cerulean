"""The on-device C compiler: LLVM/Clang 21 and LLD built for Android by Termux, laid out for the APK.

The app's setup (letsgo-recomp-main/runtime/gamebuild.c) recompiles the player's own game into lasgame.so on the device,
so the APK carries a compiler:

- <out>/jniLibs/arm64-v8a/: clang (liblgpe-clang.so), lld (liblgpe-ld-.so: lld splits its file name at dashes and takes
  the part "ld" as GNU ld; clang likewise finds "clang" in its name) and the libraries they load. Android installs only
  lib*.so files from the APK and runs programs only from there, so the programs get those names, and the libraries
  Termux names with a version (libz.so.1, libzstd.so.1, libxml2.so.16), or with a name the app already uses
  (libc++_shared.so, the runtime's own NDK copy, a different build), are renamed, in every file that names them, to a
  name of the same length.
- the compiler's resource files (clang's headers and builtins, the Android NDK's sysroot for one API level: C headers,
  crt objects, libc/libm/libdl stubs, libunwind.a) go into a folder of the setup kit (tools/android_kit.py), which the
  app unpacks into its files once per version.

The packages are pinned with their SHA-256 and kept in a cache (Termux's pool drops old versions). LLVM is Apache-2.0
with LLVM exceptions; its license goes in with the app (assets/licenses).

Adapted from ExaltDS's android/exalt/clang-kit.py (Zakuroishi, MIT).

Usage: python clang_kit.py <android NDK> <out dir> <cache dir> [--api N]
"""
import argparse
import hashlib
import io
import os
import sys
import tarfile
import urllib.request

POOL = 'https://packages.termux.dev/apt/termux-main/pool/main/'
PACKAGES = [
    ('c/clang/clang_21.1.8-3_aarch64.deb', '9fb565013b96ce10abd8f8f217aaebb48f72873f53acbf8886329bcea841a21c'),
    ('l/lld/lld_21.1.8-3_aarch64.deb', '6299c8fdff59dcff972f6b444805bcdb211c2bd797a64d2ddb3875e699f30630'),
    ('libl/libllvm/libllvm_21.1.8-3_aarch64.deb', '5056a73f2645fc9c0759e6f94a1bd6edcf36305acaef58dc685211ced9cc2a02'),
    ('libc/libc++/libc++_30_aarch64.deb', '53d0b84a7ba7459024257cb94d5b136fe13ef858567f65a8064b35950799f2ca'),
    ('libx/libxml2/libxml2_2.15.4-1_aarch64.deb', 'd315861bbcf716cfb088f53cddab9fb6a96430cc66769f79774cc69c2f53bcff'),
    ('z/zlib/zlib_1.4_aarch64.deb', 'e3027565ae50bcd8ba5113c988b589754ae192c9cc3e6afbe3e4ed7c06b2598e'),
    ('libf/libffi/libffi_3.8.1_aarch64.deb', '9e13f3b5c40625c384101992bb669a278e07d9e2baa37d286d7ed164288fab1a'),
    ('z/zstd/zstd_1.5.7-1_aarch64.deb', 'e1b4a5113648da8de189620ba1fce74c48b2d0833d9043391b9a1c91fb606fd3'),
    ('libi/libiconv/libiconv_1.19.1_aarch64.deb', 'a1c6323eff4f660e16ae6f5832356444b3269c19a4f61146355a49e7c4be5ed1'),
    ('libc/libcompiler-rt/libcompiler-rt_21.1.8-3_aarch64.deb', '89de02f642e34fa6494ad16105bd08510bd1dbdbe4fdb2b297aaa4f4e8e534b6'),
]
USR = 'data/data/com.termux/files/usr/'
CLANG_VERSION = '21'
# installed name: file in the packages. gamebuild.c names the two programs (GAMEBUILD_CLANG, GAMEBUILD_LLD).
PROGRAMS = {'liblgpe-clang.so': 'bin/clang-21', 'liblgpe-ld-.so': 'bin/lld'}
# (what the two programs load, DT_NEEDED followed: libxml2 needs libiconv)
LIBRARIES = ['libLLVM.so', 'libclang-cpp.so', 'libc++_shared.so', 'libffi.so', 'libiconv.so', 'libz.so.1', 'libzstd.so.1',
             'libxml2.so.16']
RENAMES = {b'libz.so.1': b'libz_1.so', b'libzstd.so.1': b'libzstd_1.so', b'libxml2.so.16': b'libxml2_16.so',
           b'libc++_shared.so': b'libc++_lgpecc.so'}


def fetch(cache):
    os.makedirs(cache, exist_ok=True)
    for path, sha in PACKAGES:
        file = os.path.join(cache, os.path.basename(path))
        if not os.path.isfile(file) or hashlib.sha256(open(file, 'rb').read()).hexdigest() != sha:
            print('fetching', path)
            data = urllib.request.urlopen(POOL + path, timeout=120).read()
            if hashlib.sha256(data).hexdigest() != sha:
                sys.exit(f'{path}: SHA-256 does not match the pinned one')
            open(file, 'wb').write(data)
        yield file


def unpack(debs):
    """every file of the packages' data, by its path under usr/ (symbolic links followed)"""
    files, links = {}, {}
    for deb in debs:
        data = open(deb, 'rb').read()
        assert data[:8] == b'!<arch>\n', deb
        at = 8
        while at < len(data):
            name, size = data[at:at + 16].decode().strip(), int(data[at + 48:at + 58])
            body = data[at + 60:at + 60 + size]
            at += 60 + size + (size & 1)
            if not name.startswith('data.tar'):
                continue
            with tarfile.open(fileobj=io.BytesIO(body)) as tar:
                for member in tar.getmembers():
                    if not member.name.lstrip('./').startswith(USR):
                        continue
                    path = member.name.lstrip('./')[len(USR):]
                    if member.issym():
                        links[path] = os.path.normpath(os.path.join(os.path.dirname(path), member.linkname)).replace('\\', '/')
                    elif member.isfile():
                        files[path] = tar.extractfile(member).read()
    for path, target in links.items():
        while target in links:
            target = links[target]
        if target in files:
            files[path] = files[target]
    return files


def renamed(data):
    for old, new in RENAMES.items():
        assert len(old) == len(new)
        data = data.replace(b'\0' + old + b'\0', b'\0' + new + b'\0')
    return data


def build(ndk, out, cache, api):
    """Writes the programs and libraries to <out>/jniLibs/arm64-v8a. Returns {path in the kit: bytes} (the resource
    files, under clang/ and sysroot/) and {license file name: bytes} (LLVM.txt, termux/<package>-<file>.txt)."""
    files = unpack(list(fetch(cache)))
    libs = os.path.join(out, 'jniLibs', 'arm64-v8a')
    os.makedirs(libs, exist_ok=True)
    for name, path in PROGRAMS.items():
        write_if_changed(os.path.join(libs, name), renamed(files[path]))
    for name in LIBRARIES:
        target = RENAMES.get(name.encode(), name.encode()).decode()
        write_if_changed(os.path.join(libs, target), renamed(files['lib/' + name]))

    kit = {}
    resource = f'lib/clang/{CLANG_VERSION}/'
    for path, data in files.items():
        if path.startswith(resource + 'include/') or path == resource + 'lib/linux/libclang_rt.builtins-aarch64-android.a':
            kit['clang/' + path] = data
    prebuilt = os.path.join(ndk, 'toolchains', 'llvm', 'prebuilt', 'windows-x86_64')
    sysroot, clang_lib = os.path.join(prebuilt, 'sysroot'), os.path.join(prebuilt, 'lib', 'clang')
    include = os.path.join(sysroot, 'usr', 'include')
    others = {'arm-linux-androideabi', 'i686-linux-android', 'x86_64-linux-android', 'riscv64-linux-android', 'c++'}
    for root, dirs, names in os.walk(include):
        dirs[:] = [d for d in dirs if not (root == include and d in others)]
        for name in names:
            full = os.path.join(root, name)
            kit['sysroot/usr/include/' + os.path.relpath(full, include).replace('\\', '/')] = open(full, 'rb').read()
    lib = os.path.join(sysroot, 'usr', 'lib', 'aarch64-linux-android')
    for name in ['crtbegin_so.o', 'crtend_so.o', 'libc.so', 'libm.so', 'libdl.so']:
        kit[f'sysroot/usr/lib/aarch64-linux-android/{api}/{name}'] = open(os.path.join(lib, str(api), name), 'rb').read()
    unwind = [os.path.join(clang_lib, v, 'lib', 'linux', 'aarch64', 'libunwind.a') for v in os.listdir(clang_lib)]
    kit['sysroot/usr/lib/aarch64-linux-android/libunwind.a'] = open(next(u for u in unwind if os.path.isfile(u)), 'rb').read()

    # every package's license files (share/doc/<package>/), LLVM's as LLVM.txt
    licenses = {}
    for path, data in files.items():
        parts = path.split('/')
        if len(parts) == 4 and parts[:2] == ['share', 'doc'] and parts[3].upper().startswith(('LICENSE', 'COPYING', 'COPYRIGHT')):
            licenses[f'termux/{parts[2]}-{parts[3]}.txt'] = data
    llvm = next((data for path, data in files.items()
                 if path.startswith('share/doc/') and 'llvm' in path.lower() and path.endswith('LICENSE.TXT')), None)
    licenses['LLVM.txt'] = llvm if llvm is not None else next(
        data for path, data in files.items()
        if path.startswith('share/doc/') and path.endswith(('LICENSE', 'LICENSE.TXT', 'copyright')) and 'clang' in path)
    return kit, licenses


def write_if_changed(path, data):
    """(unchanged files keep their time stamps: Gradle and the APK packager skip them)"""
    try:
        if open(path, 'rb').read() == data:
            return
    except FileNotFoundError:
        pass
    open(path, 'wb').write(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('ndk')
    ap.add_argument('out')
    ap.add_argument('cache')
    ap.add_argument('--api', type=int, default=26)
    args = ap.parse_args()
    kit, _ = build(args.ndk, args.out, args.cache, args.api)
    size = sum(len(v) for v in kit.values())
    print(f'clang kit: {len(kit)} resource files, {size / 1048576:.0f} MB')


if __name__ == '__main__':
    main()
