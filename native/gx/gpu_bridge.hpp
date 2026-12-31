// SPDX-License-Identifier: MIT
#pragma once

namespace gcnllr { void draw_mouse_settings(); }
#include "async_readback.hpp"
#include <cstdint>
#include <memory>
#include <vector>
#include <gcnllr/native_presentation.h>
#include <gcnllr/native_picture.h>
namespace gxruntime::gxcore { struct EfbCopyCommand; }
namespace aurora::gfx { struct TextureRef; namespace gxcore {struct OwnedTexture;} }
struct GXTlutObj_;
namespace gcnllr::gpu_bridge {
void set_default_aspect(uint32_t width,uint32_t height);
void set_scanout_view(uint32_t x,uint32_t y,uint32_t columns,uint32_t rows,
                      uint32_t aspect_width,uint32_t aspect_height,uint32_t trim_lines);
void set_scanout_timing(uint64_t native_ns);
bool set_typed_interpolation(uint32_t hz);
uint32_t typed_interpolation_target();
uint64_t submitted_scanouts();
void set_interpolation_views(uint32_t columns,uint32_t rows,uint32_t views);
void set_artwork_bounds(float fraction);
unsigned efb_scale(const char* setting);
void initialize();
void set_idle_dimming(bool enabled);
bool set_presentation_frame(uint32_t,const GcWiiNativePresentationFrame*);
bool set_filtered_presentation_frame(uint32_t,const GcWiiNativePresentationFrame*,uint32_t);
void select_presentation_source(uint32_t);
bool presentation_matches_copy(uint32_t);
bool read_presentation(uint8_t*,uint32_t,uint32_t*,uint32_t*);
// Optional native picture extension. Capture is off by default.
void set_picture_capture(bool enabled);
bool read_picture(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,GcWiiNativePicture*);
bool begin_picture_read(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride);
// 1 with the picture, 0 when not there yet, -1 when none was begun.
int finish_picture_read(bool wait,GcWiiNativePicture*);
bool picture_fits(uint32_t width,uint32_t height);
bool present_picture(const uint32_t* argb,uint32_t width,uint32_t height,uint32_t stride);
bool settle_framebuffer();
bool set_internal_scale(uint32_t);
bool raster_size(uint32_t*,uint32_t*);
struct CopiedImage {uint32_t width{},height{};std::vector<uint8_t> yuy2;};
struct EncodedImage;
using EncodedImageHandle=std::shared_ptr<const EncodedImage>;
struct DisplayCopyFilter {
    uint32_t low{},high{};
    bool clamp_top{},clamp_bottom{};
};
void record_display_copy(const gxruntime::gxcore::EfbCopyCommand& copy,const DisplayCopyFilter& filter,
                         bool eager,uint32_t output_rows,float yscale);
std::vector<CopiedImage> take_display_copies();
// Immutable display generations. Observation submits the source packet before
// consuming real guest bytes.
std::vector<EncodedImageHandle> retain_display_copies();
// Submit any lazily recorded generations before CPU observation/PE completion.
// Segmented providers already submitted them; no live provider switch exists.
// The serial display owner retains storage until the last generation
// reference retires. Do not pool with independent readers or writers.
inline constexpr bool ordered_display_storage =
    GCNLLR_BATCHED_SUBMISSION && GCNLLR_QUEUED_PRESENT && !GCNLLR_GX_FIFO_WORKER &&
    !GCNLLR_GX_COOPERATIVE_VI && !GCNLLR_ASYNC_COPIES && !GCNLLR_GPU_FRAME_PACKETS;
void note_recorded_copy();
void submit_copies();
void validate_submission();
// Await host encoding/submission acknowledgement, without GPU execution,
// transfer or map completion. Propagate deferred encoding errors before PE.
void acknowledge_submission();
CopiedImage materialize_display_copy(const EncodedImageHandle&,uint32_t offset=0,uint32_t size=0);
#if GCNLLR_ASYNC_COPIES
aurora::gfx::AsyncReadback queue_display_readback(const EncodedImageHandle&);
#endif
bool present_display_copy(const EncodedImageHandle&,uint32_t width,uint32_t height);
struct DisplaySpan {EncodedImageHandle image;uint32_t source,destination,size;std::vector<uint8_t> cpu;};
bool present_display_spans(const std::vector<DisplaySpan>&,uint32_t width,uint32_t height);
std::vector<uint8_t> read_efb(uint32_t& width,uint32_t& height);
uint32_t read_point(bool depth,uint32_t xy);
aurora::gfx::AsyncReadback queue_depth_points(std::vector<uint32_t> points);
std::vector<uint32_t> read_depth(uint32_t& width,uint32_t& height);
#if !GCNLLR_NATIVE_DRAW_SINK
struct EfbCheckpoint {
    uint32_t width{},height{};
    std::vector<uint8_t> rgba;
    std::vector<uint32_t> native_depth;
};
bool checkpoint_efb_supported(uint32_t* width=nullptr,uint32_t* height=nullptr);
EfbCheckpoint capture_efb();
bool restore_efb(EfbCheckpoint);
#endif
// Same-process immutable GPU versions, including the independent raster grid.
// No CPU readback or loss of guest-observable EFB depth/color is involved.
struct RollbackEfb;
using RollbackEfbHandle=std::shared_ptr<const RollbackEfb>;
bool rollback_efb_supported();
RollbackEfbHandle capture_rollback_efb();
bool restore_rollback_efb(const RollbackEfbHandle&);
// True once a rollback EFB snapshot exists; its size must then stay fixed.
bool rollback_efb_captured();
void release_depth();
void clear_efb(const gxruntime::gxcore::EfbCopyCommand& copy);
// Seal earlier draws, then record a clear before subsequent native draws or
// copies in the same GPU packet. No resource/address or command is invented.
void record_efb_clear(const gxruntime::gxcore::EfbCopyCommand& copy);
void complete_frame(bool physical);
bool present(const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride);
bool peek_scanout(uint16_t x,uint16_t y,uint32_t* value);
void finish();
void release();
#if GCNLLR_GPU_OWNED_TEXTURES || GCNLLR_NATIVE_TYPED_OUTPUT
std::shared_ptr<aurora::gfx::TextureRef> reinterpret_texture(const aurora::gfx::gxcore::OwnedTexture&,
                                                           uint32_t format,uint32_t width,uint32_t height);
#endif
#if GCNLLR_GPU_OWNED_TEXTURES
std::shared_ptr<aurora::gfx::TextureRef> colorize_ci8(const std::shared_ptr<aurora::gfx::TextureRef>&,
                                                    const GXTlutObj_&);
#endif
}
