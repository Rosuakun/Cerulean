#pragma once

// Android's app process can already map system libraries over the desktop guest range.
#ifdef __ANDROID__
#define GUEST_ADDRESS(desktop) ((desktop) - 0x5000000000ull)
#else
#define GUEST_ADDRESS(desktop) (desktop)
#endif
