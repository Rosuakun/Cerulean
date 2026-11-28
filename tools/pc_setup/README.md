# Cerulean PC setup

Makes the game package the Android app needs from your own dump of Let's Go, Pikachu! or Let's Go, Eevee! (v1.0.0 is
the tested build), on a Windows PC:

    <out>\pikachu\   (or eevee\)
        exefs\          the game's code files
        romfs.bin       the game's data
        lasgame.so      the game code, recompiled for Android arm64
        lasgame.so.id   the library's id (the app loads only a library built for it)

## What you need

- **Python 3.11 or newer** (python.org; the `py` launcher). No extra Python modules are needed.
- **Android NDK** (free, from Google). Install it with Android Studio's SDK Manager (SDK Tools, "NDK (Side by side)"),
  or unpack the Windows zip from https://developer.android.com/ndk/downloads. The tool looks in `ANDROID_NDK_HOME`,
  `ANDROID_NDK_ROOT` and the Android SDK's `ndk\` folder. Otherwise, pass `--ndk <folder>`. It was tested with r30.
- **Ninja**: `ninja.exe` from https://github.com/ninja-build/ninja/releases, or the SDK Manager's "CMake" package. The
  tool looks on PATH, next to this script and in the SDK's `cmake\` folder. Otherwise, pass `--ninja <path>`.
- **For an .xci or .nsp only:**
  - **hactool**: https://github.com/SciresM/hactool. The tool looks on PATH, next to this script and in the current
    folder. Otherwise, pass `--hactool <path>`.
  - **Your console's `prod.keys`**: by default `%USERPROFILE%\.switch\prod.keys`. Otherwise, pass `--keys <file or folder>`.
  - **An .nsp also needs its title key.** Most .nsp dumps carry it in their own ticket (`.tik`), and the tool uses
    that. Otherwise it must be in your console's `title.keys`, which hactool reads only from `%USERPROFILE%\.switch\`,
    or from next to `prod.keys` when that folder is named `.switch` or `switch`.
- **About 20 GB free** next to the output folder while it runs. After it finishes, the package takes about 5 GB.
- **For `--push` only**: adb (Android SDK Platform-Tools) and USB debugging on the device.

The tool downloads nothing. It hands key files to hactool by path and never prints or copies their contents.

## Use

    py -3 tools\pc_setup\cerulean_setup.py "D:\dumps\Lets Go Pikachu.xci" --out D:\cerulean
    py -3 tools\pc_setup\cerulean_setup.py D:\dumps\pikachu-extracted --out D:\cerulean

An extracted folder must contain `exefs\` (`main`, `main.npdm`, `sdk`, `subsdk0`, `subsdk1`) and a `romfs.bin` image.
They can be a few folders deep. The tool can't use a `romfs\` folder of loose files. Give it the .xci or .nsp instead.

It unpacks the dump, translates the game code to C, then compiles it with every core (`-j N` changes this). That took
5 minutes on a 16-core PC. Expect longer on fewer cores.

## Put it on the device

Open the Cerulean app once first, so that it creates its storage folder. Then do one of the following:

- add `--push` to the command line (one device connected, or `--serial <id>`). It copies the package to
  `/sdcard/Android/data/dev.lgpe.port/files/games/<pikachu|eevee>/`.
- copy the `pikachu` or `eevee` folder into `Android/data/dev.lgpe.port/files/games/` on the device yourself, with a
  USB file transfer or `adb push`.

You can also copy the folder anywhere on the device and pick it in the app as a **PC package**.

The game then shows up as installed in the app's game picker.

A library only works with the app version it was built for. After you update the app, run the tool again with the same
dump. `--keep-build` keeps `<out>\build` (about 4 GB), and a later run then only recompiles what changed.
