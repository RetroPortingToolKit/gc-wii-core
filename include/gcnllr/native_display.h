/* SPDX-License-Identifier: MIT */
#ifndef GC_WII_NATIVE_DISPLAY_H
#define GC_WII_NATIVE_DISPLAY_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define GC_WII_NATIVE_DISPLAY_ABI 1u
/* Owner-thread display aspect for subsequent VI presentations. This changes
 * only the host presentation viewport, never EFB/XFB storage or window bounds.
 * (0,0) restores the source image's aspect. Invalid ratios have no effects. */
typedef struct {
    uint32_t abi;
    int (*set_aspect)(uint32_t numerator,uint32_t denominator);
} GcWiiNativeDisplayApi;
typedef const GcWiiNativeDisplayApi* (*GcWiiNativeDisplayGetApi)(uint32_t);

/* Optional owner-thread gc_wii_native_gx_fit extension. Map the original
 * scene into the central fraction of the clip volume. (1,1) resets it. */
typedef int (*GcWiiNativeGxFit)(float horizontal,float vertical);

/* Optional gc_wii_native_gx_hud_anchors extension. Match a complete
 * orthographic draw inside a clip-space pane, on the named source texture
 * dimensions. Sign of the pane selects its edge. Zero rules clears it. */
typedef struct {
    uint32_t width,height;
    float left,right,bottom,top;
} GcWiiHudPane;
typedef int (*GcWiiNativeHudAnchors)(const GcWiiHudPane*,uint32_t);

/* Independent optional extension for queued, typed scanouts. All calls are
 * made on the graphics owner. A target of zero preserves native presentation.
 * native_ns is the console clock at publication, never a host deadline. */
#define GC_WII_NATIVE_INTERPOLATION_ABI 1u
typedef struct {
    uint64_t scanouts,shown,generated;
    uint32_t target_hz;
} GcWiiNativeInterpolationStats;
typedef struct {
    uint32_t abi;
    int (*set_target)(uint32_t hz);
    void (*set_time)(uint64_t native_ns);
    void (*stats)(GcWiiNativeInterpolationStats*);
} GcWiiNativeInterpolationApi;
typedef const GcWiiNativeInterpolationApi* (*GcWiiNativeInterpolationGetApi)(uint32_t);
#ifdef __cplusplus
}
#endif
#endif
