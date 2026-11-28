/* LGPE port (letsgo-recomp-main/runtime/gamesetup.c): opening hactool's input and key files from file descriptors the
 * app hands down, so that the game package is read where the player keeps it (no copy) and the keys never touch
 * storage. See LGPE-CHANGES.md. */
#ifndef HACTOOL_LGPE_OPEN_H
#define HACTOOL_LGPE_OPEN_H

#include <stdio.h>

/* "fd:<n>" reads the inherited file descriptor n from its start (with pread: its offset stays where it is, so the
 * same descriptor serves several runs); "fd:<n>@<offset>+<size>" reads only those bytes of it, as a file of its own
 * (one NCA inside an XCI or NSP). Anything else is a path, opened with fopen. Read-only. */
FILE *lgpe_fopen(const char *name, const char *mode);

#endif
