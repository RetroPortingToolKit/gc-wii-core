/* SPDX-License-Identifier: MIT */
#ifndef GC_WII_NATIVE_PICTURE_H
#define GC_WII_NATIVE_PICTURE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Optional gc_wii_native_picture_get_api extension for a presentation filter:
 * read the picture a RAM-backed scanout is about to show, at the size it is
 * shown, and present another picture in its place. Host presentation only.
 * EFB, XFB bytes, guest timing and peeks are never changed. All calls are made
 * on the graphics owner. Absent unless typed output is presented queued. */
#define GC_WII_NATIVE_PICTURE_ABI 2u
/* A draw with a perspective projection is part of the picture. Without this
 * flag there is no 3D in it: a menu, a movie, or bytes the CPU wrote. */
#define GC_WII_NATIVE_PICTURE_SCENE 1u
/* Borrowed until the next read or finish_read, set_capture(0) or stop. All planes are packed,
 * top row first, width by height. */
typedef struct {
    uint32_t width,height;
    uint32_t flags;
    /* 0xffRRGGBB: exactly what present() would show for these bytes, with title
     * margins and the high-resolution raster. Idle dimming is not applied.
     * The caller may change these pixels in place. */
    uint32_t* argb;
    /* Distance from the eye between the near (0) and far (1) plane, from the
     * EFB depth as it was at the display copy, before its clear. It follows
     * the projection most perspective draws of the picture used; for a
     * projection without a finite far plane it is the raw GX depth. Title
     * margins have no depth and read 0. Null without SCENE. */
    const float* depth;
    /* 0xffffffff where orthographic draws made after the last perspective draw
     * changed the picture, else 0. Null when there are none, or when they
     * changed more than half of it: a fade or a full-screen effect. */
    const uint32_t* overlay;
} GcWiiNativePicture;
typedef struct {
    uint32_t abi;
    /* Record depth and overlay with each following display copy. Off is the
     * default, costs nothing and releases the storage. */
    int (*set_capture)(uint32_t enabled);
    /* The picture for a scanout of these bytes at this console address. Waits
     * for the GPU. Bytes that match no recorded copy have no SCENE. */
    int (*read)(uint32_t xfb_address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,
                GcWiiNativePicture* picture);
    /* In place of present() for one VI field, with its aspect, dimming and
     * interpolation. 0xXXRRGGBB, any size the GPU can hold; stride in pixels.
     * The pixels are copied. A refused size has no effect. */
    int (*present)(const uint32_t* argb,uint32_t width,uint32_t height,uint32_t stride);
    /* read() in two steps, so that the caller need not wait for the GPU. The
     * picture is fixed by begin_read, which copies the bytes; presents and
     * draws may follow before finish_read. One at a time: another begin_read
     * or read gives up the one before. */
    int (*begin_read)(uint32_t xfb_address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride);
    /* 1 with the picture, 0 when it is not there yet (never with wait), and -1
     * when the renderer has failed or no read was begun. */
    int (*finish_read)(uint32_t wait,GcWiiNativePicture* picture);
} GcWiiNativePictureApi;
typedef const GcWiiNativePictureApi* (*GcWiiNativePictureGetApi)(uint32_t);
#ifdef __cplusplus
}
#endif
#endif
