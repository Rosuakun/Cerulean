# hactool in the LGPE port

[SciresM/hactool](https://github.com/SciresM/hactool) at commit `1d64a83450e025622f3468c28fc4164dad2c5ef6`
(ISC, `LICENSE`), with its bundled mbedtls 2.6.1 (Apache-2.0, `mbedtls/LICENSE`, `mbedtls/apache-2.0.txt`). Only the
sources hactool builds from are kept: mbedtls's `include/` and `library/` (its tests, programs and docs are left out).

The Android app builds it as `liblgpe-hactool.so` (`android/CMakeLists.txt`, target `lgpe_hactool`) and runs it during
setup (`runtime/gamesetup.c`) to take the ExeFS and the RomFS image out of the player's own XCI or NSP, on the device.

Changes (ours, ISC like hactool):

- `lgpe_open.c`, `lgpe_open.h` (new): `lgpe_fopen` opens `fd:<n>` (an inherited file descriptor, read with `pread`
  from its start) and `fd:<n>@<offset>+<size>` (a byte range of one, as a file: one NCA inside an XCI or NSP).
  The game package is read where the player keeps it, through the descriptor the system's document picker gave
  (no copy of several GB), and the keys come from an in-memory file (never written to storage).
- `main.c` (`LGPE-CHANGES.patch`): the input file and the `-k` key file are opened with `lgpe_fopen` (not on
  Windows), and a `--titlekeys=<file>` option takes the title keys from that file instead of `~/.switch/title.keys`.
  `--basefake`'s `base_file++` (pointer arithmetic on `FILE *`, an incomplete type in Android's libc) is written as
  the same address plus one through `uintptr_t`.

The setup always runs hactool with `--disablekeywarns --suppresskeys`, and keeps hactool's output out of the logs a
player can export except for lines with no long hexadecimal runs in them.

Earlier Windows patches to hactool were looked at: the mbedtls x86-64
asm clobbers patch does not apply to arm64 (mbedtls 2.6.1 has no AArch64 multiply asm), the Windows manifest is
Windows-only, and the update (BKTR) changes are for merging updates, which this setup does not do.
