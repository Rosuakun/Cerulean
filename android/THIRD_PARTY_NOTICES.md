# Cerulean: licenses and third-party software

Cerulean is Copyright (C) 2026 teton-dev and is licensed under the GNU General Public License, version 3 or
(at your option) any later version (`Cerulean-GPL-3.0.txt`), its changes to the projects it is built on included. It comes with no warranty. Its source: <https://github.com/teton-dev/Cerulean>.

The parts that come from other projects keep their own licenses, listed below. The app carries no game files, firmware
or keys: the game is set up on the device from the player's own files. The license texts are in the APK's
`assets/licenses/`, and the app shows them (**Licenses** on the start screen and in the sidebar).

## Built on

| Component | License |
| --- | --- |
| [Let's Go Recomp](https://github.com/raulzrrs/letsgo-recomp) by raulzrrs | MIT (`LetsGoRecomp.txt`) |
| [LAS Recomp](https://github.com/peiikai/LASRecomp) by Peiikai | MIT (`LASRecomp.txt`) |

## In the app's own libraries

| Component | License |
| --- | --- |
| [SDL](https://libsdl.org) 3.4.20 (`libSDL3.so` and its Java classes), with HIDAPI | zlib (`SDL.txt`), BSD (`SDL-hidapi.txt`) |
| [FFmpeg](https://ffmpeg.org) 7.1.5, unmodified, linked statically | LGPL-2.1-or-later (`FFmpeg.txt`, `LGPL-2.1.txt`) |
| [shaderc](https://github.com/google/shaderc), as shipped in the Android NDK r30 | Apache-2.0 (`shaderc.txt`) |
| [glslang](https://github.com/KhronosGroup/glslang) | BSD, MIT, Apache-2.0 and others (`glslang.txt`) |
| [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools), [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) | Apache-2.0 (`SPIRV-Tools.txt`), MIT (`SPIRV-Headers.txt`) |
| [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) 3.3.0 | MIT (`VulkanMemoryAllocator.txt`) |
| [volk](https://github.com/zeux/volk) | MIT (`volk.txt`) |
| [libadrenotools](https://github.com/bylaws/libadrenotools) and liblinkernsbypass | BSD-2-Clause (`libadrenotools.txt`, `linkernsbypass.txt`) |
| [Dear ImGui](https://github.com/ocornut/imgui), with its ProggyClean font by Tristan Grimmer and stb headers | MIT (`imgui.txt`) |
| [SMAA](https://github.com/iryoku/smaa) | MIT (`SMAA.txt`) |
| [bcdec](https://github.com/iOrange/bcdec) | MIT or Unlicense (`bcdec.txt`) |
| [stb](https://github.com/nothings/stb): stb_image, stb_image_write, stb_dxt | MIT or public domain (`stb.txt`) |
| AMD FidelityFX SDK headers | MIT (`FidelityFX.txt`) |

FFmpeg is linked into `liblgpe.so`. To use a changed FFmpeg: get the source of the version above from
<https://ffmpeg.org/releases/ffmpeg-7.1.5.tar.xz>, build it with `tools/build_ffmpeg.sh` and rebuild the app from
Cerulean's source.

## For setting the game up on the device

`runtime/gamesetup.c`, `SetupService.java`; put into the APK by `tools/android_kit.py`, `tools/clang_kit.py` and
`android/CMakeLists.txt`.

| Component | Where | License |
| --- | --- | --- |
| [LLVM/Clang and LLD](https://llvm.org) 21.1.8, built for Android by [Termux](https://github.com/termux/termux-packages) | `liblgpe-clang.so`, `liblgpe-ld-.so`, `libLLVM.so`, `libclang-cpp.so`, `libc++_lgpecc.so` (Termux's libc++, renamed from libc++_shared.so), clang's headers and builtins in `assets/setup-kit.zip` | Apache-2.0 with LLVM exceptions (`LLVM.txt`) |
| Android NDK r30: sysroot (C headers, crt objects, libc/libm/libdl stubs, libunwind) and `libc++_shared.so` | `assets/setup-kit.zip` (`sysroot/`), the app's libraries | Apache-2.0 and BSD-style (AOSP), Apache-2.0 with LLVM exceptions (`AndroidNDK.txt`, `LLVM.txt`) |
| [CPython](https://www.python.org) 3.15.2, the official Android package | `libpython3.15.so`; its standard library in `assets/setup-kit.zip` (`python/`); `liblgpe-python.so` is our launcher (`android/native/python_main.c`) | PSF License (`Python.txt`) |
| Inside CPython: [Expat](https://github.com/libexpat/libexpat), [bzip2](https://sourceware.org/bzip2/), [mimalloc](https://github.com/microsoft/mimalloc), [HACL*](https://github.com/hacl-star/hacl-star) | CPython's modules | MIT (`expat.txt`, `mimalloc.txt`, `HACL.txt`), bzip2 license (`bzip2.txt`) |
| [hactool](https://github.com/SciresM/hactool) 1d64a83 (changes in `letsgo-recomp-main/third_party/hactool/LGPE-CHANGES.md`) | `liblgpe-hactool.so` | ISC (`hactool.txt`) |
| In hactool: [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 2.6.1, [LZ4](https://github.com/lz4/lz4), [cJSON](https://github.com/DaveGamble/cJSON), Unicode's ConvertUTF | `liblgpe-hactool.so` | Apache-2.0 (`mbedtls.txt`), BSD-2-Clause (`lz4.txt`), MIT (`cJSON.txt`), Unicode (`ConvertUTF.txt`) |
| [libffi](https://github.com/libffi/libffi) 3.8.1 | `libffi.so` | MIT (`termux/libffi-copyright.txt`) |
| [zlib](https://zlib.net) 1.4 | `libz_1.so` (renamed from libz.so.1) | zlib (`termux/zlib-copyright.txt`) |
| [Zstandard](https://github.com/facebook/zstd) 1.5.7 | `libzstd_1.so` (renamed from libzstd.so.1) | BSD-3-Clause (`zstd.txt`) |
| [libxml2](https://gitlab.gnome.org/GNOME/libxml2) 2.15.4 | `libxml2_16.so` (renamed from libxml2.so.16) | MIT (`termux/libxml2-copyright.txt`) |
| [GNU libiconv](https://www.gnu.org/software/libiconv/) 1.19.1 | `libiconv.so` | LGPL-2.1-or-later (`LGPL-2.1.txt`) |

The compiler's libraries are Termux's packages (`tools/clang_kit.py` pins them with their SHA-256), unchanged except
that the library names `libz.so.1`, `libzstd.so.1`, `libxml2.so.16` and `libc++_shared.so` are rewritten, where files
name them, to names of the same length: Android installs only `lib*.so` files from an app, and the app's own
`libc++_shared.so` (the NDK's) is another build.

GNU libiconv is under the LGPL: it is shipped as its own shared library, unmodified, which can be replaced. Its source
is at <https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.19.1.tar.gz>, and Termux's build recipe at
<https://github.com/termux/termux-packages/tree/master/packages/libiconv>.

`tools/clang_kit.py` is adapted from ExaltDS's `android/exalt/clang-kit.py` (Zakuroishi, MIT).
