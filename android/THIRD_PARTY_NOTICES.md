# Third-party software in the Android app's game setup

The app carries no game files, firmware or keys. The game is set up on the device from the player's own files
(`runtime/gamesetup.c`, `SetupService.java`); these programs and libraries come with the APK for that
(`tools/android_kit.py`, `tools/clang_kit.py`, `android/CMakeLists.txt`). Their license texts are in the APK's
`assets/licenses/`.

| Component | Where | License |
| --- | --- | --- |
| [LLVM/Clang and LLD](https://llvm.org) 21.1.8, built for Android by [Termux](https://github.com/termux/termux-packages) | `liblgpe-clang.so`, `liblgpe-ld-.so`, `libLLVM.so`, `libclang-cpp.so`, `libc++_lgpecc.so` (Termux's libc++, renamed from libc++_shared.so), clang's headers and builtins in `assets/setup-kit.zip` | Apache-2.0 with LLVM exceptions (`LLVM.txt`) |
| Android NDK r30 sysroot (C headers, crt objects, libc/libm/libdl stubs, libunwind) | `assets/setup-kit.zip` (`sysroot/`) | Apache-2.0 and BSD-style (AOSP), Apache-2.0 with LLVM exceptions (`AndroidNDK.txt`) |
| [CPython](https://www.python.org) 3.15.2, the official Android package | `libpython3.15.so`; its standard library in `assets/setup-kit.zip` (`python/`); `liblgpe-python.so` is our launcher (`android/native/python_main.c`) | PSF License (`Python.txt`) |
| [hactool](https://github.com/SciresM/hactool) 1d64a83, with its bundled [mbedtls](https://github.com/Mbed-TLS/mbedtls) 2.6.1 | `liblgpe-hactool.so` (`letsgo-recomp-main/third_party/hactool`, changes in `LGPE-CHANGES.md`) | ISC (`hactool.txt`), Apache-2.0 (`mbedtls.txt`) |
| [libffi](https://github.com/libffi/libffi) 3.8.1 | `libffi.so` | MIT (`termux/libffi-copyright.txt`) |
| [zlib](https://zlib.net) 1.4 | `libz_1.so` (renamed from libz.so.1) | zlib (`termux/zlib-copyright.txt`) |
| [Zstandard](https://github.com/facebook/zstd) 1.5.7 | `libzstd_1.so` (renamed from libzstd.so.1) | BSD-3-Clause |
| [libxml2](https://gitlab.gnome.org/GNOME/libxml2) 2.15.4 | `libxml2_16.so` (renamed from libxml2.so.16) | MIT (`termux/libxml2-copyright.txt`) |
| [GNU libiconv](https://www.gnu.org/software/libiconv/) 1.19.1 | `libiconv.so` | LGPL-2.1-or-later |

The compiler's libraries are Termux's packages (`tools/clang_kit.py` pins them with their SHA-256), unchanged except
that the library names `libz.so.1`, `libzstd.so.1`, `libxml2.so.16` and `libc++_shared.so` are rewritten, where files
name them, to names of the same length: Android installs only `lib*.so` files from an app, and the app's own
`libc++_shared.so` (the NDK's) is another build.

GNU libiconv is under the LGPL: it is shipped as its own shared library, unmodified, which can be replaced. Its source
is at <https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.19.1.tar.gz>, and Termux's build recipe at
<https://github.com/termux/termux-packages/tree/master/packages/libiconv>.

`tools/clang_kit.py` is adapted from ExaltDS's `android/exalt/clang-kit.py` (Zakuroishi, MIT).
