// The one compiled copy of bcdec (configuration: bcn.h). Used by the Vulkan backend's CPU decode of BC textures on GPUs
// without them (Arm Mali: runtime/nvn/vulkan/textures.c) and by the interface upscaler's PNG export (runtime/ui2x.c).
#define BCDEC_IMPLEMENTATION
#include "bcn.h"
