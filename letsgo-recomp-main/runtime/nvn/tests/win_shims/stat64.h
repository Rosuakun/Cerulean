#pragma once
// host-test shim: 64-bit stat on the MSVC runtime (romfs.bin is over 4 GB)
#include <sys/types.h>
#include <sys/stat.h>
#define stat _stat64
