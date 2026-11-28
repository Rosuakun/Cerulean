#!/bin/sh
# Builds the FFmpeg the app links statically (android/CMakeLists.txt): FFmpeg 7.1.5, unmodified, LGPL-2.1-or-later,
# with only what the game's movies need. Anyone can change FFmpeg, run this again and relink the app (README).
#
#   sh tools/build_ffmpeg.sh <ffmpeg-7.1.5.tar.xz> <Android NDK r30> [folder, default work/android-deps]
#
# On Windows, run from Git Bash (the NDK's own make is used). Source: https://ffmpeg.org/releases/ffmpeg-7.1.5.tar.xz
set -eu
[ $# -ge 2 ] || { sed -n '2,7p' "$0"; exit 1; }
abspath() { (cd "$(dirname "$1")" && printf '%s/%s\n' "$(pwd -W 2>/dev/null || pwd)" "$(basename "$1")"); }
tarball=$(abspath "$1")
ndk=$(abspath "$2")
out=${3:-$(dirname "$0")/../work/android-deps}
mkdir -p "$out"
out=$(abspath "$out")

echo "de668509caf9e35e3cd162473441fdb29538c6d96ed080292b3cf9e6fc5d558f  $tarball" | sha256sum -c -

case $(uname -s) in
    MINGW*|MSYS*) host=windows-x86_64; exe=.exe; make="$ndk/prebuilt/windows-x86_64/bin/make.exe" ;;
    Darwin)       host=darwin-x86_64;  exe=;     make=make ;;
    *)            host=linux-x86_64;   exe=;     make=make ;;
esac
bin=$ndk/toolchains/llvm/prebuilt/$host/bin
cc="$bin/clang$exe --target=aarch64-linux-android26"

[ -d "$out/ffmpeg-7.1.5" ] || tar -xJf - -C "$out" < "$tarball"  # (stdin: tar reads "S:" as a host name)
mkdir -p "$out/ffmpeg-build"
cd "$out/ffmpeg-build"
TMPDIR=$PWD; export TMPDIR  # (a Windows TEMP with backslashes breaks configure)
../ffmpeg-7.1.5/configure --prefix="$out/ffmpeg" --host-cc="$cc" --target-os=android --arch=aarch64 \
    --enable-cross-compile --cc="$cc" --ar="$bin/llvm-ar$exe" --nm="$bin/llvm-nm$exe" \
    --ranlib="$bin/llvm-ranlib$exe" --strip="$bin/llvm-strip$exe" \
    --disable-autodetect --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-network \
    --disable-everything --enable-protocol=file --enable-demuxer=matroska \
    --enable-decoder=vp8,vp9,h264,opus,vorbis,aac --enable-pic
if [ "$exe" ]; then  # Windows: configure writes Git Bash's paths, which the NDK's make cannot read
    msys=$(cd ../ffmpeg-7.1.5 && pwd)
    sed -i "s|$msys|$out/ffmpeg-7.1.5|g" Makefile ffbuild/config.mak
fi
"$make" -j"${JOBS:-8}"
"$make" install
