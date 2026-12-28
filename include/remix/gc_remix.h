/* SPDX-License-Identifier: MIT
 * Optional dynamic visual remix plugin adapter for gc-wii-core (MODE_3D).
 * Zero overhead when RECOMP_REMIX_LIB is unset.
 */
#ifndef GCN_REMIX_GC_REMIX_H
#define GCN_REMIX_GC_REMIX_H

#include "cpu/cpu.h"
#include "gx/gx_raster.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize plugin from RECOMP_REMIX_LIB. Safe to call multiple times. */
void gcn_remix_init(const char *game_id, const char *display_name);
void gcn_remix_shutdown(void);

/* Fast active check (single atomic/cached branch when inactive). */
bool gcn_remix_is_active(void);

/* Per-draw lifecycle called from gx_raster.c when active. */
void gcn_remix_draw_begin(void);
void gcn_remix_draw_accumulate_tri(int minx, int miny, int maxx, int maxy,
                                   float z0, float z1, float z2);
void gcn_remix_draw_end(const GxCpState *cp, const u32 *bp, const u32 *xf,
                        u32 prim, u32 vat, const u8 *verts, u32 nverts,
                        u32 vstride);

/* Called from gx_raster_efb_copy() right before EFB clear on copy_to_xfb.
 * Captures the hardware 24-bit EFB depth plane, XF projection matrix, and
 * accumulated GX draw calls for the upcoming presentation. */
void gcn_remix_on_efb_copy(const u32 *efb_depth, u32 efb_w, u32 efb_h,
                           int left, int top, int src_w, int src_h,
                           const u32 *xf);

/* Submit captured 3D scene metadata + ARGB8888 frame (0xFFRRGGBB) to the
 * plugin and retrieve the remixed (optionally HD-upscaled) ARGB8888 output.
 * Returns true when out_pixels points to valid remixed pixels. */
bool gcn_remix_process_frame_argb(uint32_t *argb, u32 width, u32 height,
                                  const uint32_t **out_pixels,
                                  int *out_width, int *out_height,
                                  int *out_scale);

#ifdef __cplusplus
}
#endif

#endif /* GCN_REMIX_GC_REMIX_H */
