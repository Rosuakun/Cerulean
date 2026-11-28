"""LGPE Port developer commands: build, install, run and drive the game on a device.

Usage (from anywhere):  py -3 <repo>/tools/dev.py <command> [options]

  kit            Build the on-device setup kit (compiler, Python, generator; tools/android_kit.py).
  runtime        kit, then configure and build liblgpe.so (and the setup's helper programs) with the NDK.
  apk            Build the APK with Gradle (debug; --release: signed with the keystore of LGPE_SIGNING).
  install        Install the debug APK on the device.
  gamelib        Build lasgame.so for a title from its generated sources.
  push-gamelib   Copy a title's lasgame.so and its id to the device.
  all            runtime + apk + install.
  launch         Start the app and pick a title.
  stop           Force-stop the app.
  press KEYS     Play a button script in the game, e.g. `press a wait:1000 ls=90:800 --shot s.png`.
  shot [FILE]    Save a screenshot (default: scratch/shot.png under work/).
  log [N]        Print the last N lines of the runtime log (default 60).

Folders: LGPE_WORK (default <repo>/work) holds the dependencies (android-deps, gradle-home, the titles' dumps and
generated sources); LGPE_OUT (default LGPE_WORK) is where builds go (runtime build tree, native libraries, kit, APKs),
so a second checkout (a git worktree) can share the dependencies and build somewhere of its own.

Tools (key: environment variable): ndk: LGPE_NDK, sdk: LGPE_SDK, adb: LGPE_ADB, ninja: LGPE_NINJA, gradle: LGPE_GRADLE,
cmake: LGPE_CMAKE, jdk: LGPE_JDK, sdl: LGPE_SDL (SDL's sources). A tool without its variable is read from
LGPE_WORK/dev-paths.json ({"ndk": "...", ...}; untracked), then from ANDROID_NDK_HOME, ANDROID_HOME, JAVA_HOME and
PATH; sdl defaults to LGPE_WORK/android-deps/SDL.

The device is the first `adb devices` entry whose model matches --model (default Retroid_Pocket_6),
or --serial / LGPE_SERIAL when given. Every adb call uses -s.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import android_kit  # noqa: E402  (the setup kit)
import build_android_gamelib  # noqa: E402  (the game library: its id, flags and -O0 files)

WORK = Path(os.environ.get('LGPE_WORK') or ROOT / 'work')
OUT = Path(os.environ.get('LGPE_OUT') or WORK)
DEPS = WORK / 'android-deps'
RUNTIME_BUILD = OUT / 'android-runtime33'
NATIVE_OUT = OUT / 'android-native'
KIT_OUT = OUT / 'android-kit'
GRADLE_BUILD = OUT / 'android-gradle'
# Release signing: a properties file (storeFile, storePassword, keyAlias, keyPassword; storeFile relative to it).
SIGNING = Path(os.environ.get('LGPE_SIGNING') or WORK / 'signing/release.properties')
# Termux's packages of the on-device compiler (tools/clang_kit.py pins them): downloaded once into this cache.
CLANG_CACHE = Path(os.environ.get('LGPE_CLANG_CACHE') or WORK / 'downloads/clang-kit-cache')
PYTHON_PACKAGE = WORK / 'downloads/python-android/python-3.15.2-aarch64-linux-android.tar.gz'
PACKAGE = 'dev.lgpe.port'
EXT = f'/sdcard/Android/data/{PACKAGE}/files'
TITLES = {'pikachu': 0, 'eevee': 1}  # picker button order
# Per-title gamelib inputs (the flags and the files compiled at -O0: build_android_gamelib.py).
GAMELIB = {
    'pikachu': {'generated': 'pikachu/generated-android-low', 'output': 'pikachu/android-arm64-low',
                'exefs': 'pikachu/exefs'},
    # (as tools/pc_setup/cerulean_setup.py --out work --keep-build lays it out)
    'eevee': {'generated': 'build/eevee/generated', 'output': 'build/eevee/lib', 'exefs': 'eevee/exefs'},
}
# A trial build beside the default one: LGPE_GAMELIB_OUT=<folder under work/<title>> and LGPE_GAMELIB_CFLAGS=<extra
# compiler flags> (set both for gamelib, push-gamelib and runtime: the runtime is built for that library's id).
if os.environ.get('LGPE_GAMELIB_OUT'):
    for _t, _g in GAMELIB.items():
        _g['output'] = f"{_t}/{os.environ['LGPE_GAMELIB_OUT']}"


def tool(key):
    """Where a tool is on this PC (the module's docstring has the order)."""
    value = os.environ.get(f'LGPE_{key.upper()}')
    config = WORK / 'dev-paths.json'
    if not value and config.is_file():
        value = json.loads(config.read_text(encoding='utf-8-sig')).get(key)
    if not value:
        usual = {'ndk': 'ANDROID_NDK_HOME', 'sdk': 'ANDROID_HOME', 'jdk': 'JAVA_HOME'}.get(key)
        value = os.environ.get(usual) if usual else shutil.which(key)
    if not value and key == 'sdl':
        value = DEPS / 'SDL'
    if not value:
        sys.exit(f'{key} not found: set LGPE_{key.upper()}, or "{key}" in {config}')
    return Path(value)


def run(cmd, **kw):
    print('>', ' '.join(str(c) for c in cmd), flush=True)
    result = subprocess.run([str(c) for c in cmd], **kw)
    if result.returncode:
        sys.exit(result.returncode)
    return result


def serial(args):
    if args.serial:
        return args.serial
    out = subprocess.run([str(tool('adb')), 'devices', '-l'], capture_output=True, text=True).stdout
    for line in out.splitlines()[1:]:
        if ' device ' in line and f'model:{args.model}' in line:
            return line.split()[0]
    sys.exit(f'No connected device with model {args.model}. adb devices:\n{out}')


def adb(args, *cmd, **kw):
    env = dict(os.environ, MSYS_NO_PATHCONV='1')
    return run([tool('adb'), '-s', serial(args), *cmd], env=env, **kw)


def gamelib_cflags():
    """The game library's compiler flags (part of its id), trial flags included."""
    return build_android_gamelib.compiler_flags(os.environ.get('LGPE_GAMELIB_CFLAGS', ''))


def gamelib_id():
    """The id the runtime loads, computed from the sources (build_android_gamelib.library_id)."""
    return build_android_gamelib.library_id(gamelib_cflags())


def gamelib_unoptimized():
    """build_android_gamelib.UNOPTIMIZED for the device's build (runtime/gamebuild.c): module:build id:stem,..."""
    return ' '.join(f'{module}:{build_id}:{",".join(stems)}'
                    for (module, build_id), stems in sorted(build_android_gamelib.UNOPTIMIZED.items()))


def cmd_kit(args):
    android_kit.build(ndk=tool('ndk'), out=KIT_OUT, clang_cache=CLANG_CACHE, python_package=PYTHON_PACKAGE)


def cmd_runtime(args):
    cmd_kit(args)
    library_id = gamelib_id()
    print(f'game library id {library_id}', flush=True)
    cmake, ninja, ndk = tool('cmake'), tool('ninja'), tool('ndk')
    if True:  # (re)configure every time: cheap, and keeps cache paths current
        run([cmake, '-S', ROOT / 'android', '-B', RUNTIME_BUILD, '-G', 'Ninja',
             f'-DCMAKE_MAKE_PROGRAM={ninja.as_posix()}',
             f'-DCMAKE_TOOLCHAIN_FILE={ndk.as_posix()}/build/cmake/android.toolchain.cmake',
             '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-33', '-DANDROID_STL=c++_shared',
             '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
             f'-DLGPE_PYTHON={sys.executable}', f'-DLGPE_SDL={tool("sdl").as_posix()}', f'-DLGPE_NATIVE_OUTPUT={NATIVE_OUT}',
             f'-DLGPE_FFMPEG={DEPS}/ffmpeg', f'-DLGPE_VMA={DEPS}/VulkanMemoryAllocator-3.3.0',
             f'-DLGPE_SHADERC_INCLUDE={DEPS}/shaderc-source/libshaderc/include',
             f'-DLGPE_SHADERC_LIBRARY={DEPS}/shaderc-obj/local/arm64-v8a/libshaderc_combined.a',
             f'-DLGPE_KIT={KIT_OUT}',
             # the game library's id, without the CPU level (gamelib_id() adds "-base"), and how the setup builds it
             f'-DLGPE_GAMELIB_ID={library_id.split("-")[0]}',
             f'-DLGPE_GAMELIB_CFLAGS={gamelib_cflags()}',
             f'-DLGPE_GAMELIB_UNOPTIMIZED={gamelib_unoptimized()}',
             f'-DLGPE_GAMELIB_API={android_kit.GAMELIB_API}'])
    run([cmake, '--build', RUNTIME_BUILD, '--target', 'lgpe', 'lgpe_python', 'lgpe_hactool', '-j', str(args.jobs)])


def runtime_gamelib_id():
    """The id the last runtime build was configured with (its CMake cache): the APK's must be the same, and the kit
    built with it carries the files it hashed, even when the sources changed since."""
    cache = RUNTIME_BUILD / 'CMakeCache.txt'
    for line in cache.read_text(encoding='utf-8').splitlines() if cache.is_file() else ():
        if line.startswith('LGPE_GAMELIB_ID:'):
            return line.split('=', 1)[1] + '-base'
    sys.exit('Build the runtime first (dev.py runtime).')


def gradle_env():
    jdk = tool('jdk')
    env = dict(os.environ, JAVA_HOME=str(jdk), ANDROID_HOME=str(tool('sdk')),
               GRADLE_USER_HOME=str(WORK / 'gradle-home'))
    env['PATH'] = f'{jdk / "bin"};{env["PATH"]}'
    return env


def release_version():
    """versionName of android/app/build.gradle. whatsnew.txt, which goes out with a release, must be for it."""
    m = re.search(r"versionName '([^']+)'", (ROOT / 'android/app/build.gradle').read_text(encoding='utf-8'))
    if not m:
        sys.exit('No versionName in android/app/build.gradle')
    notes = ROOT / 'whatsnew.txt'
    first = notes.read_text(encoding='utf-8-sig').split(chr(10), 1)[0].split() if notes.is_file() else []
    if m[1] not in first:
        sys.exit(f"Update whatsnew.txt for this release: its first line must name version {m[1]}")
    return m[1]


def cmd_apk(args):
    props = [f'-PlgpeSdl={tool("sdl").as_posix()}', f'-PlgpeNativeOutput={NATIVE_OUT.as_posix()}',
             f'-PlgpeKit={KIT_OUT.as_posix()}', f'-PlgpeBuildDir={GRADLE_BUILD.as_posix()}',
             f'-PlgpeGamelibId={runtime_gamelib_id()}']
    if runtime_gamelib_id() != gamelib_id():
        print('note: the generator or headers changed since the runtime was built; rebuild it for the current id', flush=True)
    if args.release:
        version = release_version()
        if not SIGNING.is_file():
            sys.exit(f'No signing properties at {SIGNING} (set LGPE_SIGNING): storeFile, storePassword, keyAlias, keyPassword')
        props.append(f'-PlgpeSigning={SIGNING.as_posix()}')
        props.append(f'-PlgpeNdk={tool("ndk").as_posix()}')  # (stripped native libraries: half the APK's size)
    task = ':app:assembleRelease' if args.release else ':app:assembleDebug'
    run([tool('gradle'), '-p', ROOT / 'android', task, '--console=plain', *props], env=gradle_env())
    print(apk_path(args.release))
    if args.release:
        print(f'Publish: tag v{version}, assets: the APK (as Cerulean-{version}.apk) and whatsnew.txt')


def apk_path(release=False):
    variant = 'release' if release else 'debug'
    return GRADLE_BUILD / f'outputs/apk/{variant}/app-{variant}.apk'


def cmd_install(args):
    adb(args, 'install', '-r', apk_path())


def cmd_gamelib(args):
    g = GAMELIB[args.title]
    cmd = [sys.executable, ROOT / 'tools/build_android_gamelib.py', WORK / g['generated'], WORK / g['output'],
           '--exefs', WORK / g['exefs'], '--clang', tool('ndk') / 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe',
           '--ninja', tool('ninja'), '-j', str(args.jobs), '--api', str(android_kit.GAMELIB_API)]
    if os.environ.get('LGPE_GAMELIB_CFLAGS'):
        cmd += [f'--cflags={os.environ["LGPE_GAMELIB_CFLAGS"]}']
    run(cmd)


def cmd_push_gamelib(args):
    # (the app plays a library only with its id next to it, the same as this build's: GameFolders.java)
    for name in ('lasgame.so', 'lasgame.so.id'):
        adb(args, 'push', WORK / GAMELIB[args.title]['output'] / name, f'{EXT}/games/{args.title}/{name}')


def cmd_all(args):
    cmd_runtime(args)
    cmd_apk(args)
    cmd_install(args)


def cmd_stop(args):
    adb(args, 'shell', 'am', 'force-stop', PACKAGE)


def cmd_launch(args):
    adb(args, 'shell', 'input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard')
    cmd_stop(args)
    adb(args, 'shell', 'am', 'start', '-W', '-n', f'{PACKAGE}/.GamePickerActivity')
    time.sleep(1.5)
    # The picker is split down the middle at 1920x1080 (GamePickerView): a tap selects a game, a tap on the selected one
    # starts it.
    x = str(480 + 960 * TITLES[args.title])
    adb(args, 'shell', 'input', 'tap', x, '540')
    time.sleep(0.5)
    adb(args, 'shell', 'input', 'tap', x, '540')


def script_ms(tokens):
    total = 0
    for token in tokens:
        name, _, ms = token.rpartition(':') if token.rpartition(':')[2].isdigit() else (token, '', '')
        total += int(ms or 120) + (0 if name == 'wait' else 120)
    return total


def cmd_press(args):
    """Send a button script to the running game (runtime/hle/input.c remote_tick), wait for it, optionally shoot.

    Tokens: a, a:300, zl+a:200, ls=90:800 (stick angle, 0 right / 90 up), ls=90+b:2000, wait:1000.
    """
    script = ' '.join(args.keys)
    if not re.fullmatch(r'[A-Za-z0-9:=+.\- ]+', script):
        sys.exit('script has characters outside [A-Za-z0-9:=+.- ]')
    adb(args, 'shell', f"run-as {PACKAGE} sh -c 'echo {script} > files/input.txt'")
    time.sleep(script_ms(args.keys) / 1000 + 0.4 + args.after)
    if args.shot:
        args.file = args.shot
        cmd_shot(args)


def cmd_shot(args):
    out = Path(args.file) if args.file else WORK / 'scratch/shot.png'
    out.parent.mkdir(parents=True, exist_ok=True)
    data = subprocess.run([str(tool('adb')), '-s', serial(args), 'exec-out', 'screencap', '-p'], capture_output=True).stdout
    out.write_bytes(data)
    print(out)


def cmd_log(args):
    adb(args, 'shell', f'run-as {PACKAGE} tail -n {args.lines} files/lasrecomp.log')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--serial', default=os.environ.get('LGPE_SERIAL'))
    p.add_argument('--model', default='Retroid_Pocket_6')
    p.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 8)
    p.add_argument('--title', choices=sorted(TITLES), default='pikachu')
    sub = p.add_subparsers(dest='command', required=True)
    for name in ('kit', 'runtime', 'install', 'gamelib', 'push-gamelib', 'all', 'launch', 'stop'):
        sub.add_parser(name).set_defaults(release=False)
    sub.add_parser('apk').add_argument('--release', action='store_true', help='the release build, signed')
    press = sub.add_parser('press')
    press.add_argument('keys', nargs='+')
    press.add_argument('--shot', help='screenshot path after the script finishes')
    press.add_argument('--after', type=float, default=0.5, help='seconds to wait before the screenshot')
    sub.add_parser('shot').add_argument('file', nargs='?')
    sub.add_parser('log').add_argument('lines', nargs='?', type=int, default=60)
    args = p.parse_args()
    globals()['cmd_' + args.command.replace('-', '_')](args)


if __name__ == '__main__':
    main()
