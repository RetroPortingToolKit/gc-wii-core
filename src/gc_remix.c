/* SPDX-License-Identifier: MIT
 * Optional dynamic visual remix plugin adapter for gc-wii-core (MODE_3D).
 * Loads an external runtime visual plugin via RECOMP_REMIX_LIB using the
 * versioned recomp_remix_abi.h contract. Zero overhead when inactive.
 */
#include "remix/gc_remix.h"
#include "remix/recomp_remix_abi.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HMODULE GcnRemixLib;
static GcnRemixLib gcn_remix_dlopen(const char *path) { return LoadLibraryA(path); }
static void *gcn_remix_dlsym(GcnRemixLib lib, const char *sym) { return (void *)GetProcAddress(lib, sym); }
static void gcn_remix_dlclose(GcnRemixLib lib) { if (lib) FreeLibrary(lib); }
#else
#include <dlfcn.h>
typedef void *GcnRemixLib;
static GcnRemixLib gcn_remix_dlopen(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
static void *gcn_remix_dlsym(GcnRemixLib lib, const char *sym) { return dlsym(lib, sym); }
static void gcn_remix_dlclose(GcnRemixLib lib) { if (lib) dlclose(lib); }
#endif

typedef struct {
    int init_state; /* 0 = uninitialized, -1 = inactive, 1 = active */
    GcnRemixLib lib;
    RrmxPluginV1 api;
    RrmxAbiContext *ctx;
    bool has_submit_3d;

    /* Current draw call accumulator (updated in gx_raster_draw) */
    bool draw_has_tris;
    int draw_minx, draw_miny, draw_maxx, draw_maxy;
    float draw_minz, draw_maxz;

    /* Pending draws for the in-progress EFB frame */
    RrmxAbiDrawCall3D pending_draws[RRMX_ABI_MAX_DRAWS_3D];
    size_t pending_draw_count;
    float pending_proj[16];
    float pending_p4;
    float pending_p5;
    bool pending_has_persp;

    /* Snapshotted scene from the most recent EFB->XFB copy */
    RrmxAbiDrawCall3D snap_draws[RRMX_ABI_MAX_DRAWS_3D];
    size_t snap_draw_count;
    float *snap_depth;
    size_t snap_depth_cap;
    int snap_w;
    int snap_h;
    float snap_proj[16];
    bool snap_has_proj;

    /* Resampled depth scratch when XFB output dims differ from EFB dims */
    float *scaled_depth;
    size_t scaled_depth_cap;
} GcnRemixState;

static GcnRemixState s_remix;

static uint64_t fnv1a_init(void)
{
    return UINT64_C(0xcbf29ce484222325);
}

static uint64_t fnv1a_u32(uint64_t h, uint32_t v)
{
    for (unsigned i = 0; i < 4u; ++i) {
        h ^= (uint8_t)(v >> (i * 8u));
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static uint64_t fnv1a_bytes(uint64_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static float xf_bits_to_f32(u32 bits)
{
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static void decode_gx_proj_matrix(const u32 *xf, float out[16])
{
    memset(out, 0, 16u * sizeof(float));
    if (!xf) {
        out[0] = out[5] = out[10] = out[15] = 1.0f;
        return;
    }
    const float p0 = xf_bits_to_f32(xf[0x1020]);
    const float p1 = xf_bits_to_f32(xf[0x1021]);
    const float p2 = xf_bits_to_f32(xf[0x1022]);
    const float p3 = xf_bits_to_f32(xf[0x1023]);
    const float p4 = xf_bits_to_f32(xf[0x1024]);
    const float p5 = xf_bits_to_f32(xf[0x1025]);
    const u32 ortho = xf[0x1026] & 1u;

    out[0] = p0;
    out[5] = p2;
    out[10] = p4;
    if (ortho) {
        out[3] = p1;
        out[7] = p3;
        out[11] = p5;
        out[15] = 1.0f;
    } else {
        out[2] = p1;
        out[6] = p3;
        out[11] = p5;
        out[14] = -1.0f;
    }
}

void gcn_remix_init(const char *game_id, const char *display_name)
{
    if (s_remix.init_state != 0)
        return;

    const char *lib_path = getenv("RECOMP_REMIX_LIB");
    if (!lib_path || !lib_path[0]) {
        s_remix.init_state = -1;
        return;
    }

    GcnRemixLib lib = gcn_remix_dlopen(lib_path);
    if (!lib) {
        fprintf(stderr, "[gc-remix] Failed to load plugin '%s'\n", lib_path);
        s_remix.init_state = -1;
        return;
    }

    RrmxAbiGetV1Fn get_v1 = (RrmxAbiGetV1Fn)gcn_remix_dlsym(lib, RRMX_ABI_ENTRYPOINT_NAME);
    if (!get_v1) {
        fprintf(stderr, "[gc-remix] Missing entrypoint '%s' in '%s'\n",
                RRMX_ABI_ENTRYPOINT_NAME, lib_path);
        gcn_remix_dlclose(lib);
        s_remix.init_state = -1;
        return;
    }

    RrmxPluginV1 api;
    memset(&api, 0, sizeof(api));
    api.struct_size = (uint32_t)sizeof(api);
    if (!get_v1(&api) || api.abi_version != RRMX_ABI_VERSION ||
        api.struct_size < RRMX_PLUGIN_V1_MIN_SIZE ||
        !api.create_from_env || !api.destroy || !api.on_frame_argb) {
        fprintf(stderr, "[gc-remix] Incompatible plugin ABI in '%s'\n", lib_path);
        gcn_remix_dlclose(lib);
        s_remix.init_state = -1;
        return;
    }

    const bool supports_3d = (api.supported_modes & RRMX_ABI_MODE_3D) != 0u;
    const char *env_game = getenv("GCN_REMIX_GAME_ID");
    const char *cfg_path = getenv("RECOMP_REMIX_CONFIG");

    RrmxAbiConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = (uint32_t)sizeof(cfg);
    cfg.abi_version = RRMX_ABI_VERSION;
    cfg.mode = supports_3d ? RRMX_ABI_MODE_3D : RRMX_ABI_MODE_2D;
    cfg.engine = "gc-wii-core";
    cfg.platform = "gc";
    cfg.game_id = (env_game && env_game[0]) ? env_game : (game_id && game_id[0] ? game_id : "gc-title");
    cfg.display_name = (display_name && display_name[0]) ? display_name : "Nintendo GameCube";
    cfg.config_path = (cfg_path && cfg_path[0]) ? cfg_path : NULL;
    cfg.allow_dev_control = false;

    RrmxAbiContext *ctx = api.create_from_env(&cfg);
    if (!ctx) {
        fprintf(stderr, "[gc-remix] Plugin create_from_env returned NULL\n");
        gcn_remix_dlclose(lib);
        s_remix.init_state = -1;
        return;
    }

    s_remix.lib = lib;
    s_remix.api = api;
    s_remix.ctx = ctx;
    s_remix.has_submit_3d = supports_3d &&
        api.struct_size >= (offsetof(RrmxPluginV1, submit_frame_3d) + sizeof(api.submit_frame_3d)) &&
        api.submit_frame_3d != NULL;
    s_remix.init_state = 1;
}

void gcn_remix_shutdown(void)
{
    if (s_remix.ctx && s_remix.api.destroy)
        s_remix.api.destroy(s_remix.ctx);
    gcn_remix_dlclose(s_remix.lib);
    free(s_remix.snap_depth);
    free(s_remix.scaled_depth);
    memset(&s_remix, 0, sizeof(s_remix));
    s_remix.init_state = -1;
}

bool gcn_remix_is_active(void)
{
    if (s_remix.init_state == 0)
        gcn_remix_init(NULL, NULL);
    return s_remix.init_state == 1 && s_remix.ctx != NULL;
}

void gcn_remix_draw_begin(void)
{
    s_remix.draw_has_tris = false;
    s_remix.draw_minx = 0x7fffffff;
    s_remix.draw_miny = 0x7fffffff;
    s_remix.draw_maxx = -0x7fffffff;
    s_remix.draw_maxy = -0x7fffffff;
    s_remix.draw_minz = 1.0f;
    s_remix.draw_maxz = 0.0f;
}

void gcn_remix_draw_accumulate_tri(int minx, int miny, int maxx, int maxy,
                                   float z0, float z1, float z2)
{
    if (!s_remix.draw_has_tris) {
        s_remix.draw_minx = minx;
        s_remix.draw_miny = miny;
        s_remix.draw_maxx = maxx;
        s_remix.draw_maxy = maxy;
        s_remix.draw_has_tris = true;
    } else {
        if (minx < s_remix.draw_minx) s_remix.draw_minx = minx;
        if (miny < s_remix.draw_miny) s_remix.draw_miny = miny;
        if (maxx > s_remix.draw_maxx) s_remix.draw_maxx = maxx;
        if (maxy > s_remix.draw_maxy) s_remix.draw_maxy = maxy;
    }

    const float zs[3] = { z0, z1, z2 };
    for (int i = 0; i < 3; ++i) {
        float zn = zs[i] * (1.0f / 16777215.0f);
        if (zn < 0.0f) zn = 0.0f;
        if (zn > 1.0f) zn = 1.0f;
        if (zn < s_remix.draw_minz) s_remix.draw_minz = zn;
        if (zn > s_remix.draw_maxz) s_remix.draw_maxz = zn;
    }
}

static float linearize_gx_depth(float z01, bool has_persp, float p4, float p5,
                                float near_z, float inv_log_ratio)
{
    if (z01 >= 0.99999f)
        return 1.0f;
    if (!has_persp) {
        if (z01 < 0.0f) return 0.0f;
        if (z01 > 1.0f) return 1.0f;
        return z01;
    }
    const float denom = (z01 - 1.0f) + p4;
    if (denom >= -1e-7f)
        return 1.0f;
    float dist = p5 / denom;
    if (dist <= near_z)
        return 0.0f;
    float ld = logf(dist / near_z) * inv_log_ratio;
    if (ld < 0.0f) ld = 0.0f;
    if (ld > 0.995f) ld = 0.995f;
    return ld;
}

void gcn_remix_draw_end(const GxCpState *cp, const u32 *bp, const u32 *xf,
                        u32 prim, u32 vat, const u8 *verts, u32 nverts,
                        u32 vstride)
{
    if (!s_remix.draw_has_tris || s_remix.pending_draw_count >= RRMX_ABI_MAX_DRAWS_3D)
        return;

    const int bw = s_remix.draw_maxx - s_remix.draw_minx;
    const int bh = s_remix.draw_maxy - s_remix.draw_miny;
    if (bw <= 0 || bh <= 0)
        return;

    if (xf && (xf[0x1026] & 1u) == 0u) {
        const float p4 = xf_bits_to_f32(xf[0x1024]);
        const float p5 = xf_bits_to_f32(xf[0x1025]);
        if (p4 < -1e-6f && p5 < -1e-6f) {
            decode_gx_proj_matrix(xf, s_remix.pending_proj);
            s_remix.pending_p4 = p4;
            s_remix.pending_p5 = p5;
            s_remix.pending_has_persp = true;
        }
    }

    uint64_t tex_hash = 0;
    if (bp) {
        /* Hash active texture map 0..3 image descriptors (BP 0x88..0x8B, 0x94..0x97). */
        const u32 img0 = bp[0x88];
        const u32 img3 = bp[0x94];
        if (img0 || img3) {
            tex_hash = fnv1a_init();
            tex_hash = fnv1a_u32(tex_hash, img0);
            tex_hash = fnv1a_u32(tex_hash, img3);
            tex_hash = fnv1a_u32(tex_hash, bp[0x80]); /* texmode0[0] */
            tex_hash = fnv1a_u32(tex_hash, bp[0x89]); /* teximage0[1] */
            tex_hash = fnv1a_u32(tex_hash, bp[0x95]); /* teximage3[1] */
        }
    }

    uint64_t mesh_hash = fnv1a_init();
    mesh_hash = fnv1a_u32(mesh_hash, prim);
    mesh_hash = fnv1a_u32(mesh_hash, vat);
    mesh_hash = fnv1a_u32(mesh_hash, nverts);
    mesh_hash = fnv1a_u32(mesh_hash, vstride);
    if (cp) {
        mesh_hash = fnv1a_u32(mesh_hash, cp->vtx_desc_lo);
        mesh_hash = fnv1a_u32(mesh_hash, cp->vtx_desc_hi);
    }
    if (verts && vstride > 0 && nverts > 0) {
        const size_t total = (size_t)nverts * (size_t)vstride;
        const size_t sample = total < 32u ? total : 32u;
        mesh_hash = fnv1a_bytes(mesh_hash, verts, sample);
    }

    uint32_t flags = RRMX_3D_DRAW_NONE;
    if (xf && (xf[0x1026] & 1u) != 0u)
        flags |= RRMX_3D_DRAW_HUD; /* GX_ORTHOGRAPHIC projection */
    if (bp && (bp[0x41] & 1u) != 0u)
        flags |= RRMX_3D_DRAW_TRANSLUCENT; /* EFB alpha blending */

    RrmxAbiDrawCall3D *dr = &s_remix.pending_draws[s_remix.pending_draw_count++];
    memset(dr, 0, sizeof(*dr));
    dr->struct_size = (uint32_t)sizeof(*dr);
    dr->mesh_hash64 = mesh_hash;
    dr->texture_hash64 = tex_hash;
    dr->flags = flags;
    dr->bbox_x = (int16_t)s_remix.draw_minx;
    dr->bbox_y = (int16_t)s_remix.draw_miny;
    dr->bbox_w = (int16_t)bw;
    dr->bbox_h = (int16_t)bh;
    dr->depth_min = s_remix.draw_minz;
    dr->depth_max = s_remix.draw_maxz >= s_remix.draw_minz ? s_remix.draw_maxz : s_remix.draw_minz;
    dr->world_pos[0] = (float)(s_remix.draw_minx + s_remix.draw_maxx) * 0.5f;
    dr->world_pos[1] = (float)(s_remix.draw_miny + s_remix.draw_maxy) * 0.5f;
    dr->world_pos[2] = dr->depth_min;
}

void gcn_remix_on_efb_copy(const u32 *efb_depth, u32 efb_w, u32 efb_h,
                           int left, int top, int src_w, int src_h,
                           const u32 *xf)
{
    if (!gcn_remix_is_active())
        return;

    s_remix.snap_draw_count = s_remix.pending_draw_count;
    if (s_remix.snap_draw_count > 0) {
        memcpy(s_remix.snap_draws, s_remix.pending_draws,
               s_remix.snap_draw_count * sizeof(RrmxAbiDrawCall3D));
    }
    s_remix.pending_draw_count = 0;

    if (s_remix.pending_has_persp) {
        memcpy(s_remix.snap_proj, s_remix.pending_proj, sizeof(s_remix.snap_proj));
        s_remix.snap_has_proj = true;
    } else if (xf) {
        decode_gx_proj_matrix(xf, s_remix.snap_proj);
        s_remix.snap_has_proj = true;
    } else {
        s_remix.snap_has_proj = false;
    }

    bool use_persp = false;
    float p4 = 0.0f, p5 = 0.0f, near_z = 1.0f, inv_log_ratio = 1.0f;
    if (s_remix.pending_has_persp) {
        p4 = s_remix.pending_p4;
        p5 = s_remix.pending_p5;
        if (p4 < -1e-6f && p5 < -1e-6f) {
            near_z = p5 / (p4 - 1.0f);
            float far_z = p5 / p4;
            if (near_z > 1e-5f && far_z > near_z * 1.05f) {
                inv_log_ratio = 1.0f / logf(far_z / near_z);
                use_persp = true;
            }
        }
    }
    s_remix.pending_has_persp = false;

    if (!efb_depth || src_w <= 0 || src_h <= 0 || efb_w == 0 || efb_h == 0) {
        s_remix.snap_w = 0;
        s_remix.snap_h = 0;
        return;
    }

    const size_t n = (size_t)src_w * (size_t)src_h;
    if (n > s_remix.snap_depth_cap) {
        float *nb = (float *)realloc(s_remix.snap_depth, n * sizeof(float));
        if (!nb) {
            s_remix.snap_w = 0;
            s_remix.snap_h = 0;
            return;
        }
        s_remix.snap_depth = nb;
        s_remix.snap_depth_cap = n;
    }

    const float inv_z = 1.0f / 16777215.0f;
    for (int y = 0; y < src_h; ++y) {
        int sy = top + y;
        if (sy < 0) sy = 0;
        if (sy >= (int)efb_h) sy = (int)efb_h - 1;
        const u32 *row = efb_depth + (size_t)sy * (size_t)efb_w;
        float *dst = s_remix.snap_depth + (size_t)y * (size_t)src_w;
        for (int x = 0; x < src_w; ++x) {
            int sx = left + x;
            if (sx < 0) sx = 0;
            if (sx >= (int)efb_w) sx = (int)efb_w - 1;
            float z01 = (float)(row[sx] & 0x00ffffffu) * inv_z;
            dst[x] = linearize_gx_depth(z01, use_persp, p4, p5, near_z, inv_log_ratio);
        }
    }
    if (use_persp) {
        for (size_t i = 0; i < s_remix.snap_draw_count; ++i) {
            s_remix.snap_draws[i].depth_min = linearize_gx_depth(
                s_remix.snap_draws[i].depth_min, true, p4, p5, near_z, inv_log_ratio);
            s_remix.snap_draws[i].depth_max = linearize_gx_depth(
                s_remix.snap_draws[i].depth_max, true, p4, p5, near_z, inv_log_ratio);
            s_remix.snap_draws[i].world_pos[2] = s_remix.snap_draws[i].depth_min;
        }
    }
    s_remix.snap_w = src_w;
    s_remix.snap_h = src_h;
}

bool gcn_remix_process_frame_argb(uint32_t *argb, u32 width, u32 height,
                                  const uint32_t **out_pixels,
                                  int *out_width, int *out_height,
                                  int *out_scale)
{
    if (!gcn_remix_is_active() || !argb || width == 0 || height == 0)
        return false;

    if (s_remix.api.poll) {
        bool paused = false;
        s_remix.api.poll(s_remix.ctx, &paused);
    }

    if (s_remix.has_submit_3d) {
        const float *depth_ptr = NULL;
        size_t depth_stride = 0;
        if (s_remix.snap_depth && s_remix.snap_w > 0 && s_remix.snap_h > 0) {
            if (s_remix.snap_w == (int)width && s_remix.snap_h == (int)height) {
                depth_ptr = s_remix.snap_depth;
                depth_stride = (size_t)width;
            } else {
                const size_t n = (size_t)width * (size_t)height;
                if (n > s_remix.scaled_depth_cap) {
                    float *nb = (float *)realloc(s_remix.scaled_depth, n * sizeof(float));
                    if (nb) {
                        s_remix.scaled_depth = nb;
                        s_remix.scaled_depth_cap = n;
                    }
                }
                if (s_remix.scaled_depth && s_remix.scaled_depth_cap >= n) {
                    for (u32 y = 0; y < height; ++y) {
                        int sy = (int)((uint64_t)y * (uint64_t)s_remix.snap_h / height);
                        const float *srow = s_remix.snap_depth + (size_t)sy * (size_t)s_remix.snap_w;
                        float *drow = s_remix.scaled_depth + (size_t)y * (size_t)width;
                        for (u32 x = 0; x < width; ++x) {
                            int sx = (int)((uint64_t)x * (uint64_t)s_remix.snap_w / width);
                            drow[x] = srow[sx];
                        }
                    }
                    depth_ptr = s_remix.scaled_depth;
                    depth_stride = (size_t)width;
                }
            }
        }

        RrmxAbiFrame3D frame3d;
        memset(&frame3d, 0, sizeof(frame3d));
        frame3d.struct_size = (uint32_t)sizeof(frame3d);
        frame3d.width = (int)width;
        frame3d.height = (int)height;
        frame3d.depth_01 = depth_ptr;
        frame3d.depth_stride_floats = depth_stride;
        frame3d.proj_matrix_4x4 = s_remix.snap_has_proj ? s_remix.snap_proj : NULL;
        frame3d.draws = s_remix.snap_draw_count ? s_remix.snap_draws : NULL;
        frame3d.draw_count = s_remix.snap_draw_count;
        frame3d.draw_stride_bytes = (uint32_t)sizeof(RrmxAbiDrawCall3D);
        s_remix.api.submit_frame_3d(s_remix.ctx, &frame3d);
    }

    const bool applied = s_remix.api.on_frame_argb(s_remix.ctx, argb, (size_t)width,
                                                   (int)width, (int)height);
    if (s_remix.api.get_hd_frame_argb) {
        const uint32_t *hd_pixels = NULL;
        int hd_w = 0, hd_h = 0, hd_scale = 1;
        if (s_remix.api.get_hd_frame_argb(s_remix.ctx, &hd_pixels, &hd_w, &hd_h, &hd_scale) &&
            hd_pixels && hd_w > 0 && hd_h > 0) {
            if (out_pixels) *out_pixels = hd_pixels;
            if (out_width) *out_width = hd_w;
            if (out_height) *out_height = hd_h;
            if (out_scale) *out_scale = hd_scale;
            return true;
        }
    }

    if (applied) {
        if (out_pixels) *out_pixels = argb;
        if (out_width) *out_width = (int)width;
        if (out_height) *out_height = (int)height;
        if (out_scale) *out_scale = 1;
        return true;
    }
    return false;
}
