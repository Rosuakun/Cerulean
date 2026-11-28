// bcdec (third_party/bcdec), configured once for the whole runtime; its code is compiled in bcn.c.
// The precise BC4/BC5 mode is on because signed RGTC (normal maps: NVN 0x4A, 0x4C) needs it, and it changes
// bcdec_bc4/bcdec_bc5 to take an isSigned argument. Include this header, never bcdec.h itself: a file without the define
// would still compile and link, and call those two with the wrong number of arguments.
#pragma once
#define BCDEC_BC4BC5_PRECISE
#include "../../third_party/bcdec/bcdec.h"
