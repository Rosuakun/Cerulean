// Output resolution (runtime/nvn/output_scale.c), shared by the Metal and Vulkan backends.
#pragma once
#include <stdbool.h>

typedef struct {
    double sx, sy;             // render-target scale (relative to the game's 1920x1080 sizes)
    double shape;              // window aspect / 16:9 when the camera is widened, else 1
    double vx, vy, vw, vh;     // where the image is drawn in the window (pixels)
} OutScale;

// dw x dh: the window's drawable size in pixels; now: seconds; gpu_ms: GPU time of the last frame (< 0: unknown);
// content: the share of the game's 1080 lines its image shows (the window crop: 720 / 1080 when the game runs handheld,
// drawing 1280 x 720 into its 1920 x 1080 targets; 1 without a crop). The resolution choices are in lines of that image.
void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, double content, OutScale *o);
double output_scale_dynamic_factor(void);
void output_scale_last(double *sx, double *sy);  // the last image's render scale (x 1920, x 1080 = its size, crop included)
