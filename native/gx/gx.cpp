// SPDX-License-Identifier: MIT
#include <gcnllr/native_resolution.h>
#include <gc_wii/exclusive_file.h>
#include <cmath>
static uint32_t internal_scale=1;
#include "gcnllr/native_gx.h"
#include "gamecube_input.hpp"
#include "gamecube_outputs.hpp"
#include "keyboard_mouse_input.hpp"
#include "memory.hpp"
#include "texture_encode.hpp"
#include "owned_texture.hpp"
#include "raster_viewport.hpp"
#include "pointer.hpp"
#include "gpu_bridge.hpp"
#include <deque>
#include "efb_geometry.hpp"
#include "wide_target.hpp"
#include "native_scene.hpp"
#include "native_gui.hpp"
#include "native_gui_effects.hpp"
#include "native_gui_program.hpp"
#include "gcnllr/native_frame.h"
#include "gcnllr/native_output.h"
#include "gcnllr/native_presentation.h"
#include "gcnllr/native_video.h"
#if GC_WII_NATIVE_J3D
#include "native_j3d.hpp"
#endif
#include "present_trace.hpp"
#include "hitch_sink.hpp"
#include "gx_counters.hpp"
#include <gcnllr/worker_clock.hpp>
#include "render_path.hpp"
#include "gfx/pipeline_cache.hpp"
#include <gcnllr/native_render_path.h>
#include <unordered_map>
#include "fifo_worker.hpp"
#include "ordered_effects.hpp"
#include "gxcore_draw.hpp"
#include "gfx/texture.hpp"
#include "gfx/thread_cpu.hpp"
#include "webgpu/gpu.hpp"
#include "window.hpp"
#include <imgui.h>
#include <gcnllr/native_session.h>
#include <gcnllr/native_display.h>
#include "display_aspect.hpp"
#if GCNLLR_NATIVE_DRAW_SINK
#include "native_draw_sink.hpp"
#endif
#if GCNLLR_RETAIL_PIPELINE
#include <gxruntime/gx_recomp.h>
#include "native_retail.hpp"
#include "retail_texture_identity.hpp"
#include "retail_copy.hpp"
#include "gx/recomp.hpp"
#include "gx/gx.hpp"
extern "C" void gcnllr_aurora_retail_reset();
extern "C" void gcnllr_aurora_retail_fit(float,float);
extern "C" void gcnllr_aurora_retail_center_layout(bool,uint32_t,float);
static GcWiiHudPane hud_panes[32];
static uint32_t hud_count;
extern "C" int gcnllr_retail_hud_edge(uint32_t w,uint32_t h,float l,float r,float b,float t) {
    for(uint32_t i=0;i<hud_count;++i) {
        const auto& p=hud_panes[i];
        if(p.width==w && p.height==h && l>=p.left && r<=p.right && b>=p.bottom && t<=p.top)
            return p.right<=0.f ? -1 : 1;
    }
    return 0;
}
extern "C" void gcnllr_aurora_retail_frame_projection(float,float);
extern "C" void gcnllr_aurora_retail_overlay(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,float);
extern "C" void gcnllr_aurora_retail_overlay_split(float,float);
extern "C" void gcnllr_aurora_retail_view_framing(float,float,float);
extern "C" void gcnllr_aurora_retail_ui_transform(float,float,float,float);
#else
#include <gxruntime/aurora_recomp/retail_gx_frontend.hpp>
#include <gxruntime/gxcore/gxcore.hpp>
#endif
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <dolphin/gx.h>
#include <dolphin/vi.h>
#include <SDL3/SDL.h>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace aurora::webgpu {
void set_fixed_present_aspect(uint32_t width, uint32_t height) noexcept;
}


namespace aurora::gfx::gxcore {
bool submit_draw_plan(const gxruntime::gxcore::DrawPlan&);
void copy_efb_to_texture(const gxruntime::gxcore::EfbCopyCommand&);
std::vector<uint8_t> read_efb_copy(const gxruntime::gxcore::EfbCopyCommand&);
void reset_texture_cache();
void note_frame_presented();
void publish_efb_copy_memory(uint32_t,const void*,uint32_t,uint32_t,uint32_t,uint32_t);
void efb_copy_memory_stats(uint64_t*,uint64_t*);
}
namespace aurora::gx::fifo { void drain(); }
// Defined in the adapted Aurora device source (gcnllr_native_gx_request_rollback).
extern "C" bool gcnllr_gx_rollback_copies;
namespace {
constexpr uint32_t guest_gpu_address_mask=GC_WII_GX_WII ? 0x00ffffffu:0x001fffffu;
using Clock = std::chrono::steady_clock;
#if GCNLLR_RETAIL_PIPELINE
using RetailGxFrontend=gcnllr::NativeRetailFrontend;
bool retail_active{};
gcnllr::RetailTextureIdentity retail_texture_ids;
#else
using gxruntime::aurora_recomp::RetailGxFrontend;
#endif
#if !GCNLLR_RETAIL_PIPELINE
#if GCNLLR_NATIVE_DRAW_SINK
using GxCoreSink=gcnllr::NativeDrawSink;
#else
using gxruntime::gxcore::GxCoreSink;
#endif
#endif
void flush_display_copies();
GcnllrNativeGxConfig config{};
GcnllrNativeGxStatus state{};
GcWiiNativeFrameStatus native_frame_state{};
std::atomic<bool> failed{};
std::atomic<uint64_t> readback_ns{};
// Texture-copy provider path counts and host sub-times (status, exit report).
std::atomic<uint64_t> eager_texture_copies{},owned_texture_copies{};
std::atomic<uint64_t> copy_resolve_ns{},copy_write_ns{},owned_copy_capture_ns{};
std::atomic<uint64_t> resident_textures{},resident_texture_hits{},resident_texture_materializations{},resident_texture_incompatible{};
std::unique_ptr<gcnllr::FifoWorker> fifo_worker;
// Adapted donor recording ownership: a frame transition cannot close Aurora's
// packet beneath the translator. Queue waits always occur outside this lock.
std::mutex recording_mutex;
thread_local std::unique_lock<std::mutex>* worker_recording{};
struct RecordingBatch {
    std::unique_lock<std::mutex> lock{recording_mutex,std::defer_lock};
    RecordingBatch() {
        if(GCNLLR_GX_COOPERATIVE_VI)lock.lock();
        worker_recording=&lock;
    }
    ~RecordingBatch() {worker_recording=nullptr;}
};
void machine_effect(std::function<void()> effect);
void ordered_bp_effect(uint32_t reg,uint32_t value);
void retire_streams(bool wait);
uint64_t efb_generation=1;
uint64_t rollback_session{};
struct PointBatch {
    std::vector<uint32_t> records;
    aurora::gfx::AsyncReadback ticket;
};
std::deque<PointBatch> depth_batches;
std::unique_ptr<RetailGxFrontend> frontend;
#if GCNLLR_RETAIL_PIPELINE
// Aurora owns all command/state/vertex work. The machine retains only the BP
// registers needed for caller-visible copies and completion notifications.
class MachineSink {
public:
    std::array<uint32_t,256> bp{};
    std::array<bool,256> bp_seen{};
    void memory_boundary() {}
};
#else
#include "packet_renderer.inc"
#endif
std::unique_ptr<MachineSink> sink;
void flush_geometry() {
#if GCNLLR_RETAIL_PIPELINE
    gcnllr_aurora_retail_finish();
#else
    sink->core.flush_frame();
#endif
}
bool flush_commands([[maybe_unused]] bool appended=false) {
#if GCNLLR_RETAIL_PIPELINE
    return frontend->flush(appended);
#else
    return frontend->flush(sink.get());
#endif
}
struct MemoryEpoch {uint32_t address,size;uint64_t epoch;bool valid;};
std::vector<MemoryEpoch> memory_epochs;
#if GCNLLR_RETAIL_PIPELINE
uint64_t array_read_scope{};
bool array_writers_stopped{},resource_writers_stopped{};
// The synchronous FIFO owns MEM1 until it returns or publishes an effect.
// Worker translation and deferred materialization use their regular observers.
struct StoppedArrayWriters {
    StoppedArrayWriters() {
#if GCNLLR_EXACT_GEOMETRY
        // This FIFO call owns both banks until it publishes an effect.
        // Pending copies are resolved even on a verified prefix hit.
        array_writers_stopped=true;
#else
        array_writers_stopped=!config.pending_read && !config.memory_epoch;
#endif
#if GCNLLR_GPU_RESOURCE_EPOCHS
        resource_writers_stopped=config.memory_epoch && !config.texture_epoch;
#endif
    }
    ~StoppedArrayWriters() { array_writers_stopped=resource_writers_stopped=false; }
};
#endif
void invalidate_memory_observations() {
    memory_epochs.clear();
#if GCNLLR_RETAIL_PIPELINE
    if (++array_read_scope==0) { retail_texture_ids.clear(); ++array_read_scope; }
#endif
}
bool observe_pending_memory(uint32_t address,uint32_t size) {
    if(!config.pending_read || !config.pending_read(config.user,address,size))return true;
    bool ready=false;
    machine_effect([&]{ready=config.prepare_read && config.prepare_read(config.user,address,size);});
    // Cached host pointers remain valid addresses, but their bytes may just
    // have changed. Observe before an epoch hit or actual-content hash too.
    invalidate_memory_observations();sink->memory_boundary();
    return ready;
}
bool observed_epoch(uint32_t address,uint32_t size,uint64_t* epoch) {
#if GCNLLR_GPU_RESOURCE_EPOCHS && GCNLLR_RETAIL_PIPELINE
    if(!resource_writers_stopped)
        return config.memory_epoch && config.memory_epoch(config.user,address,size,epoch);
#endif
    // The machine tracker already versions whole pages. Share the same query
    // for texture subranges on those pages during this synchronous entry.
    // A writer still ends the entry or explicitly clears this memo below.
    GcnllrNativeGxMemory memory{};
    if(size && gcnllr::gx_memory(config,address,size,memory)) {
        address=memory.physical_address;
        const uint32_t first=address&~4095u;
        const uint64_t end=(uint64_t(address)+size+4095u)&~uint64_t(4095u);
        if(end<=uint64_t(UINT32_MAX)+1u) {address=first;size=uint32_t(end-first);}
    }
    for (const auto& entry:memory_epochs) if (entry.address==address && entry.size==size) {
        ++state.epoch_cached;*epoch=entry.epoch;return entry.valid;
    }
    uint64_t value{};++state.epoch_queries;
    const bool valid=config.memory_epoch && config.memory_epoch(config.user,address,size,&value);
    if (memory_epochs.size()<64) memory_epochs.push_back({address,size,value,valid});
    *epoch=value;return valid;
}
bool memory_epoch(uint32_t address,uint32_t size,uint64_t* epoch) {
    if(!observe_pending_memory(address,size))throw std::runtime_error("GPU memory observation failed");
    return observed_epoch(address,size,epoch);
}
DolGuestAddressResolver resolver{};
bool texture_epoch(uint32_t address,uint32_t size,uint64_t* epoch) {
    if(!config.texture_epoch)return memory_epoch(address,size,epoch);
    if(!observe_pending_memory(address,size))throw std::runtime_error("GPU texture observation failed");
    // Flush/device generations can change while the native CPU runs. Do not
    // carry a stopped-writer memo across repeated bindings in a worker batch.
    ++state.epoch_queries;
    return config.texture_epoch(config.user,address,size,epoch)!=0;
}
bool initialized{}, frame_open{};
bool retain_next_host{}, retained_host{};
gcnllr::NativeScene native_scene;
#if GC_WII_NATIVE_J3D
gcnllr::NativeJ3D native_j3d;
#endif
std::array<uint8_t,64> fifo_tail{};
std::vector<uint8_t> xfb;
Clock::time_point last_events{};
gcnllr::gamecube_input::ControllerPorts gamecube_pads;
gcnllr::keyboard_mouse::Input mouse_controls;
FILE* frame_times{};
std::atomic<uint64_t> completion_service_ns{};
uint64_t last_completion_service_ns{};
std::array<char,4u*1024u*1024u> frame_times_buffer;
bool profile{};
bool gpu_trace{};
// Diagnostic-only, bounded distinct layouts; FIFO translation owns the set.
// This identifies why actual copied textures still require materialization.
std::array<std::array<uint32_t,10>,128> incompatible_views{};
size_t incompatible_view_count{};
struct Cost {uint64_t calls{},wall_ns{},cpu_cycles{};};
Cost fifo_cost,draw_cost,copy_cost,present_cost,status_cost,owner_effect_cost;
Clock::time_point last_profile{};
struct Measure {
    Cost& cost;Clock::time_point start;uint64_t cycles{};
    explicit Measure(Cost& value):cost(value) {
        if (!profile) return;
        start=Clock::now();
#ifdef _WIN32
        QueryThreadCycleTime(GetCurrentThread(),&cycles);
#endif
    }
    ~Measure() {
        if (!profile) return;
        ++cost.calls;cost.wall_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
#ifdef _WIN32
        uint64_t end{};QueryThreadCycleTime(GetCurrentThread(),&end);cost.cpu_cycles+=end-cycles;
#endif
    }
};
void machine_effect(std::function<void()> effect) {
    Measure measurement(owner_effect_cost);
    if(worker_recording && worker_recording->owns_lock())
        fifo_worker->on_owner(std::move(effect),*worker_recording);
    else if(worker_recording)fifo_worker->on_owner(std::move(effect));
    else effect();
}
void profile_report(bool force=false) {
    if(!profile || (!force && Clock::now()-last_profile<std::chrono::seconds(5)))return;
    last_profile=Clock::now();
    const Cost* costs[]={&fifo_cost,&draw_cost,&copy_cost,&present_cost,&status_cost,&owner_effect_cost};
    const char* names[]={"fifo-inclusive","draw","copy","present","status","owner-effect"};
    std::fprintf(stderr,"[native-gx-costs] time_ns=%llu",(unsigned long long)
        std::chrono::duration_cast<std::chrono::nanoseconds>(last_profile.time_since_epoch()).count());
    for(unsigned i=0;i<6;i++)std::fprintf(stderr," %s=%llu/%.3f",names[i],
        (unsigned long long)costs[i]->calls,double(costs[i]->wall_ns)/1e6);
    std::fprintf(stderr,"\n");
}

void fail(const char* message) {
    std::fprintf(stderr,"gcnllr native GX: %s\n",message);
    failed.store(true);
}
void log_message(AuroraLogLevel level,const char* module,const char* message,unsigned length) {
    if (level==LOG_INFO && !std::strcmp(module,"aurora::gfx") && length>=17 &&
        !std::strncmp(message,"Segmenting frame ",17)) return;
    std::fprintf(stderr,"[native-gx:%s] %.*s\n",module,int(length),message);
    if (level==LOG_FATAL) failed.store(true);
}
void place_playtest_window(SDL_Window* window) {
#ifdef _WIN32
    // Use the decorated frame and the selected monitor's work area. A taskbar
    // can occupy any edge; desktop (0,0) is not a valid launch policy.
    const auto hwnd=static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
        SDL_PROP_WINDOW_WIN32_HWND_POINTER,nullptr));
    RECT frame{};MONITORINFO monitor{sizeof(MONITORINFO)};
    if(!hwnd || !GetWindowRect(hwnd,&frame) ||
       !GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor))return;
    constexpr LONG margin=12;
    const LONG left=monitor.rcWork.left+margin,top=monitor.rcWork.top+margin;
    const LONG right=std::max(left,monitor.rcWork.right-margin-(frame.right-frame.left));
    const LONG bottom=std::max(top,monitor.rcWork.bottom-margin-(frame.bottom-frame.top));
    const LONG x=std::clamp(frame.left,left,right),y=std::clamp(frame.top,top,bottom);
    if(x!=frame.left || y!=frame.top)
        SetWindowPos(hwnd,nullptr,x,y,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
#else
    // Let the window manager place a normal decorated window on other hosts.
    (void)window;
#endif
}
bool resolve(void*,uint32_t address,uint32_t size,DolGuestAddressSpace space,
             DolGuestResourceKind resource,DolGuestResolvedRange* out) {
    GcnllrNativeGxMemory memory{};
    if(!gcnllr::gx_memory(config,address,size,memory))return false;
    // Texture/copy-destination resolution supplies only pointer and layout.
    // Actual RAM consumers still observe in the texture decoder, while a
    // qualified live GPU producer can be sampled without downloading it.
    if(resource!=DOL_GUEST_RESOURCE_TEXTURE && resource!=DOL_GUEST_RESOURCE_COPY_DESTINATION &&
       !observe_pending_memory(memory.physical_address,size))return false;
    *out={memory.bytes,address,size,memory.available,space,resource};
    return true;
}
// Widescreen host target (wide_target.hpp). Enabled only when the player
// selected widescreen (the same selection that gives the guest its pixel
// aspect). Off never calls Aurora's aspect override, so the EFB keeps its
// whole-number 4:3 target. Guest coordinates and copy sizes never change.
struct WideTarget {
    bool enabled{};
    bool latch{};                       // rollback builds: freeze at the first snapshot
    uint32_t scale{1},fixed_width{},fixed_height{},max_dimension{};
    gcnllr::wide_target::Settler settler;
};
WideTarget wide_host_target;
bool wide_override_set{};               // survives a retained-host restart
void update_wide_target() {
    auto& w=wide_host_target;
    // A rollback snapshot restores only into an EFB of its own size.
    if(!w.enabled || (w.latch && gcnllr::gpu_bridge::rollback_efb_captured()))return;
    uint32_t aspect_width=w.fixed_width,aspect_height=w.fixed_height;
    if(!aspect_width || !aspect_height) {
        int pw=0,ph=0;
        auto* window=aurora::window::get_sdl_window();
        if(!window || !SDL_GetWindowSizeInPixels(window,&pw,&ph) || pw<=0 || ph<=0)return;
        const auto viewport=aurora::webgpu::calculate_present_viewport(pw,ph,pw,ph);
        aspect_width=uint32_t(viewport.width);aspect_height=uint32_t(viewport.height);
        if(!aspect_width || !aspect_height)return;
    }
    const auto size=gcnllr::wide_target::target(gcnllr::efb_width,gcnllr::efb_height,w.scale,
        aspect_width,aspect_height,w.max_dimension);
    const auto now=uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
    // A window drag settles for 250 ms before the EFB is reallocated.
    const bool first=!w.settler.started;
    if(!w.settler.sample(size,now,250))return;
    const bool wide=gcnllr::wide_target::wide(size,gcnllr::efb_width,gcnllr::efb_height,w.scale);
    std::fprintf(stderr,"[native-gx] widescreen EFB target %ux%u\n",size.width,size.height);
    if(first) {
        // Start: settle_framebuffer opens the first real frame on the new target.
        aurora::window::set_frame_buffer_aspect_override(wide ? gcnllr::wide_target::aurora_aspect(size) : 0.f);
        wide_override_set=wide;
        return;
    }
    // A live change replaces the EFB, depth and resolve attachments. Nothing
    // recorded against the old attachments may share a command list with the
    // new ones (D3D12 device loss, 2026-12-18). Forced pumps run after
    // present_impl drained or serviced the FIFO (and may hold the recording
    // lock), so submit the open frame, resize synchronously, then continue.
    if(!frame_open)return;
    try {
        gcnllr::gpu_bridge::finish();
        aurora::window::set_frame_buffer_aspect_override(wide ? gcnllr::wide_target::aurora_aspect(size) : 0.f);
        wide_override_set=wide;
        const auto window=aurora::window::get_window_size();
        aurora::webgpu::resize_swapchain(window.fb_width,window.fb_height,window.native_fb_width,window.native_fb_height);
        ++efb_generation;
        frame_open=aurora::gfx::begin_frame(true);
        if(!frame_open)throw std::runtime_error("Widescreen EFB continuation failed");
    } catch(const std::exception& e) {fail(e.what());}
}
void pump(bool force=false) {
    if (!initialized || (!force && Clock::now()-last_events<std::chrono::milliseconds(4))) return;
    gcnllr::hitch::Span events(GCN_HITCH_EVENT_PUMP,force ? 1u : 0u);
    last_events=Clock::now();
    // Forced pumps run at start and after each present: the EFB is only
    // reallocated at a frame boundary, never inside a guest frame.
    if (force) update_wide_target();
    for (const auto* event=aurora_update();event && event->type!=AURORA_NONE;++event) {
        if (event->type==AURORA_EXIT) state.quit=1;
        if (event->type!=AURORA_SDL_EVENT)continue;
        ++events.key;
        // Keep the coalesced window flags and the last SDL event type.
        events.detail=(events.detail&0xffu)|(uint32_t(event->sdl.type)<<8);
        switch(event->sdl.type) {
        case SDL_EVENT_WINDOW_MOVED:events.detail|=2u;break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:events.detail|=4u;break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:events.detail|=8u;break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:events.detail|=16u;break;
        case SDL_EVENT_WINDOW_MINIMIZED:events.detail|=32u;break;
        case SDL_EVENT_WINDOW_RESTORED:events.detail|=64u;break;
        default:break;
        }
    }
    auto& pad=state.pad;
    state.pointer={};
    auto* window=aurora::window::get_sdl_window();
    // A hidden Wii session may later show its window for interactive
    // review. The Wii launcher owns its controllers but uses our pointer.
    if (config.hidden) {
        pad={};pad.stick_x=pad.stick_y=pad.substick_x=pad.substick_y=128;
        if (!GC_WII_GX_WII || !window || (SDL_GetWindowFlags(window)&SDL_WINDOW_HIDDEN))return;
    }
    if(window && SDL_GetMouseFocus()==window && SDL_GetKeyboardFocus()==window) {
        float x,y;const auto buttons=SDL_GetMouseState(&x,&y);
        const auto size=aurora::window::get_window_size();
        uint32_t pointer_width=size.fb_width,pointer_height=size.fb_height;
        gcnllr::display_aspect::pointer_dimensions(pointer_width,pointer_height);
        state.pointer=gcnllr::image_pointer(x,y,
            ((buttons&SDL_BUTTON_LMASK)?1u:0u)|((buttons&SDL_BUTTON_RMASK)?2u:0u)|
            ((buttons&SDL_BUTTON_MMASK)?4u:0u),size.width,size.height,
            size.native_fb_width,size.native_fb_height,pointer_width,pointer_height);
    }
    if (config.hidden)return;
    // Saved launcher profiles and the built-in direct-run mapping both go
    // through the shared input policy (gamecube_input.hpp).
    const bool* keys=SDL_GetKeyboardState(nullptr);
    const bool* focused_keys = window && SDL_GetKeyboardFocus() == window ? keys : nullptr;
    gamecube_pads.poll(focused_keys);
    if (const int port = gamecube_pads.keyboard_port(); port >= 0 && gamecube_pads.enabled())
        mouse_controls.poll(window, focused_keys, gamecube_pads.port_input(port));
    pad = gamecube_pads.input().ports[0];
}
#if !GCNLLR_RETAIL_PIPELINE
#include "packet_draw.inc"
#endif
struct PendingDisplay {uint32_t destination,width,height,stride;float yscale;};
std::vector<PendingDisplay> pending_displays;
#if GCNLLR_ASYNC_COPIES
struct StreamedBytes {
    aurora::gfx::AsyncReadback ticket;
    aurora::gfx::AsyncReadback completion;
    gcnllr::gpu_bridge::EncodedImageHandle image;
    aurora::gfx::gxcore::OwnedTexture texture;
    std::mutex mutex;
    std::vector<uint8_t> bytes;
    std::exception_ptr error;
    bool completed{};
    const std::vector<uint8_t>& materialize() {
        std::lock_guard lock(mutex);
        if(!completed) {
            try {
                // Composed generations remain GPU-only until an actual
                // memory observer demands their immutable bytes. The source
                // is recorded before ownership publication. The batched
                // owner-thread provider submits it here before observation;
                // no call back to a waiting FIFO worker is required.
                if(!ticket)ticket=image ? gcnllr::gpu_bridge::queue_display_readback(image) :
                    aurora::gfx::queue_texture_readback(texture.texture);
                if(!aurora::gfx::async_readback_ready(ticket))aurora::gfx::poll_async_readbacks(true);
                gcnllr::gpu_bridge::validate_submission();
                bytes=aurora::gfx::take_async_readback(ticket);
                if(texture.texture)bytes=gcnllr::encode_native_copy(texture.format,texture.width,texture.height,
                    bytes,texture.texture->size.width,texture.texture->size.height);
            }catch(...){error=std::current_exception();}
            completed=true;
        }
        if(error)std::rethrow_exception(error);
        return bytes;
    }
};
gcnllr::OrderedEffects streamed_effects;
std::atomic<size_t> streamed_pending{};
size_t streamed_readbacks{};
size_t streamed_guest_effects{};
uint64_t streamed_retired{},streamed_polls{},streamed_barriers{};
void queue_stream(uint64_t token,uint32_t address,const std::shared_ptr<StreamedBytes>& stream) {
    const auto completion=stream->completion ? stream->completion:stream->ticket;
    // Recorded immutable generations have already captured their inputs. Queue
    // order supplies GPU consumers; RAM/EFB observers still materialize and wait.
    // Eager transfers retain the physical completion provider in either build.
    const bool owned=GCNLLR_OWNED_COMPLETION && GCNLLR_COMPOSED_SCANOUT &&
        !stream->ticket && (stream->image || stream->texture.texture);
    streamed_effects.push([completion,owned]{return owned || aurora::gfx::async_readback_ready(completion);},[token,address,stream,completion,owned] {
        // Preserve physical-ticket errors for eager/physical providers and
        // terminal submission errors even after the guest overwrites a token.
        // Owned completion does not claim the host GPU has finished executing.
        if(!owned)aurora::gfx::validate_async_readback(completion);
        gcnllr::gpu_bridge::validate_submission();
#if !GCNLLR_COMPOSED_SCANOUT
        machine_effect([token]{
            if(!config.retire_copy(config.user,token))throw std::runtime_error("Machine rejected ordered GPU completion");
        });
        // GX cache state is FIFO-thread-owned. Never update it from an early
        // CPU materialization racing translation. The owner handoff above
        // completes RAM publication before this optional matching-image hash.
        {std::lock_guard lock(stream->mutex);
         if(stream->completed && !stream->error && stream->texture.texture)
             aurora::gfx::gxcore::publish_owned_copy_memory(stream->texture,address,stream->bytes);}
#endif
        // GPU completion need not publish MEM1 in the composed group. Keep
        // the immutable generation for actual RAM observers. Completion
        // has no dependency on a transfer or mapping in this provider group.
        // A matching-RAM texture hash cannot be published before those stores.
        --streamed_readbacks;++streamed_retired;
        streamed_pending.fetch_sub(1,std::memory_order_release);
    });
    ++streamed_readbacks;streamed_pending.fetch_add(1,std::memory_order_release);
}
#endif
void retire_streams(bool wait) {
#if GCNLLR_ASYNC_COPIES
    if(!streamed_effects.size())return;
    const auto start=Clock::now();
    gcnllr::gpu_bridge::submit_copies();
    // A retained GPU generation permits asynchronous GPU execution, but not
    // successful PE retirement ahead of a failed host encoding operation.
    if(GCNLLR_OWNED_COMPLETION)gcnllr::gpu_bridge::acknowledge_submission();
    if(wait)++streamed_barriers;else ++streamed_polls;
    streamed_effects.drain(wait,[](bool block){aurora::gfx::poll_async_readbacks(block);});
    invalidate_memory_observations();sink->memory_boundary();
    completion_service_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count(),std::memory_order_relaxed);
#else
    (void)wait;
#endif
}
void service_streams() {
#if GCNLLR_COMPOSED_SCANOUT
    // Publication already submitted an immutable resource. CPU/DMA readers
    // can obtain its bytes independently, and native VI uses GPU queue order.
    // A small FIFO/device quantum is therefore not itself a host GPU fence.
    // Join only when an earned PE notification needs ordered retirement.
    // Explicit drain, shutdown and bounded-copy backpressure still join all.
    if(streamed_guest_effects)retire_streams(true);
#else
    retire_streams(true);
#endif
}
void ordered_bp_effect(uint32_t reg,uint32_t value) {
#if GCNLLR_ASYNC_COPIES
    streamed_effects.push({},[reg,value]{
        machine_effect([reg,value]{config.bp_write(config.user,reg,value);});
        --streamed_guest_effects;
        streamed_pending.fetch_sub(1,std::memory_order_release);
    });
    ++streamed_guest_effects;
    streamed_pending.fetch_add(1,std::memory_order_release);
#else
    machine_effect([reg,value]{config.bp_write(config.user,reg,value);});
#endif
}
struct RetainedCopy {
    GcnllrNativeGxCopy copy;
    gcnllr::gpu_bridge::EncodedImageHandle image;
    aurora::gfx::gxcore::OwnedTexture texture;
    // Private staging only. The resident memory owner decides when (and
    // which slices of) this generation become visible in guest memory.
    std::vector<uint8_t> staged_tile{};
    aurora::gfx::TextureTransfer transfer{};
#if GCNLLR_GPU_OWNED_TEXTURES || GCNLLR_NATIVE_TYPED_OUTPUT
    struct TextureView {
        uint32_t format,width,height;
        std::shared_ptr<aurora::gfx::TextureRef> texture;
    };
    std::vector<TextureView> views{};
#endif
#if GCNLLR_GPU_OWNED_TEXTURES
    struct PaletteKey {
        const void* data{};
        uint32_t object{}, version{};
        GXTlutFmt format{};
        uint32_t entries{};
        bool operator==(const PaletteKey&) const = default;
    };
    PaletteKey palette_key{};
    std::shared_ptr<aurora::gfx::TextureRef> palette_view;
#endif
#if GCNLLR_ASYNC_COPIES
    std::shared_ptr<StreamedBytes> stream;
#endif
    // For overlapping tile rows the machine owns one contiguous span.
    // Keep the original layout for observers of the packed guest bytes.
    // True for a full-width EFB capture, including a half-scale copy.
    bool scene_capture{};
    uint32_t overlap_pitch{};
    uint32_t overlap_row_bytes{};
};
std::mutex retained_mutex;
std::unordered_map<uint64_t,RetainedCopy> retained_copies;
std::unordered_map<uint32_t,uint64_t> texture_producers;
uint64_t next_copy_token;
// Single-owner packets only. One real observation predicts at most one
// subsequent small copy. A prediction never publishes bytes to the guest.
static constexpr bool stage_observed=GCNLLR_GPU_FRAME_PACKETS && GCNLLR_BATCHED_SUBMISSION &&
    !GCNLLR_GX_FIFO_WORKER && !GCNLLR_ASYNC_COPIES;
static GcnllrNativeGxCopy observed_texture{};
static uint64_t staged_count{},staged_hits{};
// Keep older handles for byte observers. A partially overwritten producer
// can no longer provide a decoded view of the complete guest texture.
void invalidate_overlapping_texture_producers(const GcnllrNativeGxCopy& copy) {
    const auto end=[](const GcnllrNativeGxCopy& region) {
        return uint64_t(region.address)+(region.rows-1)*uint64_t(region.stride)+region.row_bytes;
    };
    const auto copy_end=end(copy);
    std::erase_if(texture_producers,[&](const auto& producer) {
        const auto& older=retained_copies.at(producer.second).copy;
        return older.address<copy_end && copy.address<end(older);
    });
}
RetainedCopy retained_copy(uint64_t token) {
    std::lock_guard lock(retained_mutex);
    const auto found=retained_copies.find(token);
    return found==retained_copies.end()?RetainedCopy{}:found->second;
}
void release_copy(uint64_t token) {
    std::lock_guard lock(retained_mutex);
    const auto found=retained_copies.find(token);
    if(found==retained_copies.end())return;
    const auto current=texture_producers.find(found->second.copy.address);
    if(current!=texture_producers.end() && current->second==token)texture_producers.erase(current);
    retained_copies.erase(found);
}
// The caller holds retained_mutex. Only the newest writer of the exact guest
// base can supply a decoded or reinterpreted view.
auto find_texture_producer(uint32_t address) {
    const auto current = texture_producers.find(address & 0x1fffffffu);
    return current == texture_producers.end() ? retained_copies.end() : retained_copies.find(current->second);
}
bool is_intensity8_copy(uint32_t format) {
    // The converter replicates this single stored channel across RGBA.
    // Each format uses the same 8x4, one-byte-per-texel guest tile.
    switch (format) {
    case 1: case 0x11: case 0x27: case 0x28: case 0x29: case 0x2A: case 0x39: case 0x3A:
        return true;
    default:
        return false;
    }
}
bool dense_texture_copy(const RetainedCopy& retained, uint32_t size, uint32_t width, uint32_t height) {
    const auto& t = retained.texture;
    const auto& c = retained.copy;
    return t.texture && t.width == width && t.height == height &&
        c.stride == c.row_bytes && uint64_t(c.row_bytes) * c.rows == size;
}
std::shared_ptr<aurora::gfx::TextureRef> owned_texture(uint32_t address,uint32_t size,
    uint32_t format,uint32_t width,uint32_t height) {
    std::lock_guard lock(retained_mutex);
    const auto found=find_texture_producer(address);
    if(found==retained_copies.end())return {};
    auto& retained=found->second;
    const auto& c=retained.copy;const auto& t=retained.texture;
    const bool dense=dense_texture_copy(retained,size,width,height);
    const bool scalar_alias=format==1u && t.format!=format && is_intensity8_copy(t.format);
#if GCNLLR_GPU_OWNED_TEXTURES || GCNLLR_NATIVE_TYPED_OUTPUT
    // Viewing a copy-typed scalar as I8 replaces the guest byte decoder.
    // Keep its logical texel spacing when the producer retained subpixels.
    const bool logical_scalar=scalar_alias && dense &&
        (t.texture->size.width!=width || t.texture->size.height!=height);
#else
    constexpr bool logical_scalar=false;
#endif
    // Direct bindings preserve the converter's packed-byte decode. I4
    // keeps both nibbles, and Z16's [Zmid,Zhi] bytes decode as IA8.
    const bool compatible_format=
        ((format==0u || format==1u || format==4u || format==6u) && t.format==format) ||
        (scalar_alias && !logical_scalar) ||
        (format==3u && t.format==0x13u);
    if(compatible_format && dense) {
        resident_texture_hits.fetch_add(1,std::memory_order_relaxed);
        return t.texture;
    }
#if GCNLLR_GPU_OWNED_TEXTURES || GCNLLR_NATIVE_TYPED_OUTPUT
    // Typed Wii output also retains immutable EFB generations. Use the
    // same byte-addressed view as the queued display path. A later CPU
    // observation still materializes the original copy, never this view.
    const bool padded_rgb565=gcnllr::rgb565_tile_view(t.format,t.width,t.height,
                                                       format,width,height);
    // The producer holds unquantized RGBA. RGB5A3 needs a decoded view,
    // never a direct binding, even when its dimensions already match.
    const bool rgb5a3=dense && format==5u && t.format==format;
    const bool tiled_view=(format==0u || format==3u) && format!=t.format;
    // Views address the original dense tile payload, including its edge
    // padding. Stride gaps and interior bases remain explicit observers.
    if(t.texture && (padded_rgb565 || tiled_view || logical_scalar || rgb5a3) &&
       c.stride==c.row_bytes && uint64_t(c.row_bytes)*c.rows==size) {
        const auto cached=std::find_if(retained.views.begin(),retained.views.end(),[&](const auto& view) {
            return view.format==format && view.width==width && view.height==height;
        });
        if(cached!=retained.views.end()) {
            resident_texture_hits.fetch_add(1,std::memory_order_relaxed);
            return cached->texture;
        }
        const auto view_start=gcnllr::gx_counters::now_ns();
        if(auto view=gcnllr::gpu_bridge::reinterpret_texture(t,format,width,height)) {
            gcnllr::gx_counters::add(gcnllr::gx_counters::counters.reinterpret_count);
            gcnllr::gx_counters::add(gcnllr::gx_counters::counters.reinterpret_ns,
                                     gcnllr::gx_counters::now_ns()-view_start);
            retained.views.push_back({format,width,height,view});
            resident_texture_hits.fetch_add(1,std::memory_order_relaxed);
            return view;
        }
    }
#endif
    resident_texture_incompatible.fetch_add(1,std::memory_order_relaxed);
    {   // At most one line per distinct shape, bounded by the table.
        const std::array<uint32_t,10> key{format,width,height,size,t.format,t.width,t.height,c.row_bytes,c.rows,c.stride};
        const auto end=incompatible_views.begin()+incompatible_view_count;
        if(incompatible_view_count<incompatible_views.size() && std::find(incompatible_views.begin(),end,key)==end) {
            incompatible_views[incompatible_view_count++]=key;
            std::fprintf(stderr,"[native-owned-incompatible] request=%u/%ux%u/%u copy=%u/%ux%u rows=%u/%u/%u texture=%u\n",
                format,width,height,size,t.format,t.width,t.height,c.row_bytes,c.rows,c.stride,unsigned(bool(t.texture)));
        }
    }
    return {};
}
// A depth query can consist of many one-tile copies. They are distinct
// immutable resolves, but need only one submission and one mapped buffer.
// The synchronous producer can defer its submission until observation.
static constexpr bool group_tiles=GCNLLR_GPU_OWNED_TEXTURES && GCNLLR_BATCHED_SUBMISSION &&
                                  !GCNLLR_GX_FIFO_WORKER && !GCNLLR_ASYNC_COPIES;
static bool single_tile(const GcnllrNativeGxCopy& c) {
    return !c.flags && c.rows==1 && c.row_bytes<=64;
}
#if GCNLLR_GPU_OWNED_TEXTURES
static std::vector<uint8_t> read_tiles(const RetainedCopy& first) {
    const auto& t=first.texture;
    std::vector<uint64_t> tokens{first.copy.token};
    std::vector<aurora::gfx::TextureHandle> images{t.texture};
    {
        std::lock_guard lock(retained_mutex);
        for(const auto& [token,r]:retained_copies) {
            if(token==first.copy.token || !single_tile(r.copy) || !r.staged_tile.empty())continue;
            const auto& other=r.texture;
            if(!other.texture || other.format!=t.format || other.width!=t.width || other.height!=t.height ||
               other.texture->size.width!=t.texture->size.width || other.texture->size.height!=t.texture->size.height ||
               other.texture->format!=t.texture->format)continue;
            tokens.push_back(token);
            images.push_back(other.texture);
            if(images.size()==64)break;
        }
    }
    const auto pixels=aurora::gfx::read_matching_textures_rgba8(images);
    const auto w=t.texture->size.width,h=t.texture->size.height;
    const size_t layer=size_t(w)*h*4;
    if(!layer || pixels.size()!=layer*images.size())throw std::runtime_error("GPU tile readback failed");
    const auto encode=[&](size_t i) {
        return gcnllr::encode_native_copy(t.format,t.width,t.height,
                std::span<const uint8_t>(pixels).subspan(i*layer,layer),w,h);
    };
    if(images.size()>1) {
        std::lock_guard lock(retained_mutex);
        for(size_t i=1;i<images.size();++i) {
            auto it=retained_copies.find(tokens[i]);
            if(it!=retained_copies.end() && it->second.texture.texture==images[i])
                it->second.staged_tile=encode(i);
        }
    }
    return encode(0);
}
#endif
int materialize_copy(uint64_t token) {
    if(!initialized || failed.load())return 0;
    const auto retained=retained_copy(token);
    if(!retained.image && !retained.texture.texture)return 0;
    const auto begin=Clock::now();
    try {
        const auto& c=retained.copy;
        const bool display=(c.flags&GCNLLR_NATIVE_GX_COPY_DISPLAY)!=0;
        std::vector<uint8_t> bytes;
#if GCNLLR_ASYNC_COPIES
        if(retained.stream)bytes=retained.stream->materialize();
        else
#endif
        if(display) {
            const auto image=gcnllr::gpu_bridge::materialize_display_copy(retained.image);
            if(image.width*2!=c.row_bytes || image.height!=c.rows)
                throw std::runtime_error("Resident XFB geometry changed");
            bytes=image.yuy2;
        } else {
            if(stage_observed && !single_tile(c) && uint64_t(c.row_bytes)*c.rows<=4096 && !retained.overlap_pitch)
                observed_texture=c;
            if(retained.transfer.valid()) {
                gcnllr::hitch::Span wait(GCN_HITCH_READBACK);
                const auto& t=retained.texture;
                const auto& rgba=retained.transfer.get();
                if(rgba.empty())throw std::runtime_error("Observed texture readback failed");
                bytes=gcnllr::encode_native_copy(t.format,t.width,t.height,rgba,
                    t.texture->size.width,t.texture->size.height);
                ++staged_hits;
            } else if(!retained.staged_tile.empty())bytes=retained.staged_tile;
            else {
                if(GCNLLR_GPU_FRAME_PACKETS || (group_tiles && single_tile(c)))
                    gcnllr::gpu_bridge::submit_copies();
#if GCNLLR_GPU_OWNED_TEXTURES
                if(group_tiles && single_tile(c))bytes=read_tiles(retained);
                else
#endif
                    bytes=aurora::gfx::gxcore::materialize_owned_texture(retained.texture);
            }
        }
        if(retained.overlap_pitch) {
            const auto pitch=retained.overlap_pitch;
            const auto width=retained.overlap_row_bytes;
            const size_t rows=1+(c.row_bytes-width)/pitch;
            if(bytes.size()!=rows*width)
                throw std::runtime_error("Overlapping texture geometry changed");
            // Later rows overwrite the previous tails. Each earlier row
            // contributes only its prefix and the last survives in full.
            for(size_t row=1;row<rows;++row)
                std::memmove(bytes.data()+row*pitch,bytes.data()+row*width,
                             row+1==rows ? width : pitch);
            bytes.resize(c.row_bytes);
        }
        if(bytes.size()!=size_t(c.row_bytes)*c.rows)
            throw std::runtime_error("Resident copy byte geometry changed");
        // Called by the machine owner. No FIFO wait or owner round-trip is
        // allowed here: a publisher can be waiting for this materialization.
        const uint32_t flags=c.flags|GCNLLR_NATIVE_GX_COPY_MATERIALIZING;
        if(c.stride==c.row_bytes) {
            if(!config.write_copy(config.user,c.address,bytes.data(),uint32_t(bytes.size()),flags,
                    display ? c.row_bytes/2:0,display ? c.rows:0,display ? c.stride:0))
                throw std::runtime_error("Machine rejected observed GPU bytes");
        } else {
            for(uint32_t row=0;row<c.rows;row++)
                if(!config.write_copy(config.user,c.address+row*c.stride,
                        bytes.data()+size_t(row)*c.row_bytes,c.row_bytes,flags,
                        display ? c.row_bytes/2:0,display ? 1:0,display ? c.row_bytes:0))
                    throw std::runtime_error("Machine rejected observed GPU row");
        }
        ++state.resident_materializations;
        if(!display)resident_texture_materializations.fetch_add(1,std::memory_order_relaxed);
        readback_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count(),std::memory_order_relaxed);
        return 1;
    } catch(const std::exception& e) {fail(e.what());return 0;}
}
int materialize_copy_range(uint64_t token,uint32_t offset,uint32_t size) {
    if(!initialized || failed.load())return -1;
    const auto retained=retained_copy(token);
    const auto& copy=retained.copy;
    if(!retained.image || !size || copy.stride!=copy.row_bytes)return 0;
    const auto begin=Clock::now();
    try {
        const auto image=gcnllr::gpu_bridge::materialize_display_copy(retained.image,offset,size);
        if(!config.write_copy(config.user,copy.address+offset,image.yuy2.data(),size,
                GCNLLR_NATIVE_GX_COPY_MATERIALIZING,0,0,0))
            throw std::runtime_error("Machine rejected observed GPU byte range");
        ++state.resident_materializations;
        readback_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count(),std::memory_order_relaxed);
        return 1;
    } catch(const std::exception& e) {fail(e.what());return -1;}
}
void display_readback(const gxruntime::gxcore::EfbCopyCommand& copy,uint32_t destination,
                      uint32_t stride,float yscale,const gcnllr::gpu_bridge::DisplayCopyFilter& filter) {
    if (pending_displays.size()>=16) flush_display_copies();
    const uint32_t h=uint32_t(float(copy.height)*yscale),w=copy.width;
    if (!w || !h || (w&1) || w>640 || h>576 || (stride && stride<w*2) || stride>2048)
        throw std::runtime_error("Invalid guest XFB dimensions/stride at "+std::to_string(destination)+
            " source="+std::to_string(copy.src_x)+","+std::to_string(copy.src_y)+
            " "+std::to_string(w)+"x"+std::to_string(copy.height)+" rows="+std::to_string(h)+
            " stride="+std::to_string(stride)+" yscale="+std::to_string(yscale));
    // With zero pitch only the final row survives. Keep that row in the
    // ordinary GPU ownership path. Its filter may still use both neighbors
    // and the clear must cover the complete original source rectangle.
    if (!stride) {
        const uint32_t last=std::min(uint32_t(copy.height-1),uint32_t(float(h-1)/yscale+0.5f));
        auto row=copy;
        row.src_y+=last;
        row.height=1;
        row.clear=false;
        auto taps=filter;
        if(last)taps.clamp_top=false;
        if(last+1<copy.height)taps.clamp_bottom=false;
        gcnllr::gpu_bridge::record_display_copy(row,taps,!config.own_copy,1,1.f);
        if(copy.clear)gcnllr::gpu_bridge::record_efb_clear(copy);
        pending_displays.push_back({destination,w,1,w*2,1.f});
        ++state.display_copies;
        return;
    }
    // Snapshot the live BP filter/clamp state with this immutable copy.
    // A programmed (or reset) all-zero filter is black, not identity.
    gcnllr::gpu_bridge::record_display_copy(copy,filter,!config.own_copy,h,yscale);
    pending_displays.push_back({destination,w,h,stride,yscale});
    ++state.display_copies;
}
void display_readback(const gxruntime::gxcore::EfbCopyCommand& copy) {
    const auto& bp=sink->bp;
    const uint32_t scale=bp[0x4E]&0xFFFFu;
    const bool invert=(bp[0x52]&(1u<<10))!=0;
    const float yscale=invert ? (scale ? 256.f/float(scale) : 1.f) : float(scale)/256.f;
    display_readback(copy,(bp[0x4B]&guest_gpu_address_mask)<<5,(bp[0x4D]&0x3FFu)<<5,yscale,
        {bp[0x53],bp[0x54],(bp[0x52]&1u)!=0,(bp[0x52]&2u)!=0});
}
void flush_display_copies() {
    if (pending_displays.empty()) return;
    const bool resident=config.own_copy && (GCNLLR_GPU_OWNED_DISPLAY ||
        std::all_of(pending_displays.begin(),pending_displays.end(),
            [](const PendingDisplay& copy){return copy.yscale==1.f;}));
    if(resident) {
        auto images=gcnllr::gpu_bridge::retain_display_copies();
        if(images.size()!=pending_displays.size())throw std::runtime_error("Resident copy fence mismatch");
        for(size_t i=0;i<images.size();i++) {
            const auto& copy=pending_displays[i];
#if GCNLLR_ASYNC_COPIES
            if(streamed_readbacks>=16)retire_streams(true);
            auto stream=std::make_shared<StreamedBytes>();
#if GCNLLR_COMPOSED_SCANOUT
            stream->image=images[i];
            if(!GCNLLR_OWNED_COMPLETION)stream->completion=aurora::gfx::queue_gpu_completion();
#else
            stream->ticket=gcnllr::gpu_bridge::queue_display_readback(images[i]);
#endif
#endif
            if(next_copy_token==UINT64_MAX)throw std::runtime_error("GPU copy identity exhausted");
            const GcnllrNativeGxCopy descriptor{++next_copy_token,copy.destination,copy.width*2,copy.height,copy.stride,GCNLLR_NATIVE_GX_COPY_DISPLAY};
            {
                std::lock_guard lock(retained_mutex);
                invalidate_overlapping_texture_producers(descriptor);
                retained_copies.emplace(descriptor.token,RetainedCopy{descriptor,std::move(images[i]),{}});
#if GCNLLR_ASYNC_COPIES
                retained_copies.at(descriptor.token).stream=stream;
#endif
            }
            try {
                machine_effect([&]{
                    if(!config.own_copy(config.user,&descriptor))
                        throw std::runtime_error("Machine rejected GPU copy ownership");
                });
            } catch(...) {release_copy(descriptor.token);throw;}
#if GCNLLR_ASYNC_COPIES
            queue_stream(descriptor.token,descriptor.address,stream);
#endif
            ++state.resident_copies;
        }
        pending_displays.clear();invalidate_memory_observations();sink->memory_boundary();
        return;
    }
    retire_streams(true); // Unsupported resident row scaling uses eager floor.
    const auto start=Clock::now();
    auto images=gcnllr::gpu_bridge::take_display_copies();
    readback_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count(),std::memory_order_relaxed);
    if (images.size()!=pending_displays.size()) throw std::runtime_error("GPU display-copy fence mismatch");
    for (size_t i=0;i<images.size();i++) {
        const auto& image=images[i];const auto& copy=pending_displays[i];
        const auto w=copy.width,h=copy.height,stride=copy.stride;
        if (image.width!=w || !image.height || image.yuy2.size()!=size_t(w)*image.height*2)
            throw std::runtime_error("GPU display-copy byte geometry mismatch");
        xfb.resize(size_t(stride)*h);
        for (uint32_t y=0;y<h;y++) {
          const size_t sy=std::min(size_t(image.height-1),size_t(float(y)/copy.yscale+0.5f));
          std::memcpy(xfb.data()+size_t(y)*stride,image.yuy2.data()+sy*w*2,w*2);
        }
        machine_effect([&]{
            if (!config.write_copy(config.user,copy.destination,xfb.data(),uint32_t(xfb.size()),1,w,h,stride))
                throw std::runtime_error("Machine rejected completed GPU XFB write");
        });
        invalidate_memory_observations();
        sink->memory_boundary();
    }
    pending_displays.clear();
}
void texture_copy(const gxruntime::gxcore::EfbCopyCommand& command,uint32_t stride) {
    flush_display_copies();
    const auto tile=gcnllr::native_copy_layout(command.format);
    if(!tile.bytes || !command.destination_width || !command.destination_height)
        throw std::runtime_error("Native texture-copy format/size is unsupported");
    const uint32_t row_bytes=((command.destination_width+tile.width-1)/tile.width)*tile.bytes;
    const uint32_t rows=(command.destination_height+tile.height-1)/tile.height;
    const uint64_t extent=uint64_t(rows-1)*stride+row_bytes;
    GcnllrNativeGxMemory destination{};
    if (!stride || extent>UINT32_MAX ||
        !gcnllr::gx_memory(config,command.dest_address,uint32_t(extent),destination))
        throw std::runtime_error("Invalid native texture-copy memory layout at "+std::to_string(command.dest_address)+
            " stride="+std::to_string(stride)+" rows="+std::to_string(rows)+" row_bytes="+std::to_string(row_bytes));
    if((!GCNLLR_GPU_OWNED_DISPLAY || GCNLLR_GPU_OWNED_TEXTURES) && config.own_copy) {
#if GCNLLR_ASYNC_COPIES
        if(streamed_readbacks>=16)retire_streams(true);
#endif
        const auto capture_begin=Clock::now();
        const bool defer=GCNLLR_GPU_FRAME_PACKETS || (group_tiles && rows==1 && row_bytes<=64);
        auto texture=aurora::gfx::gxcore::capture_owned_efb_copy(command,!defer);
        owned_copy_capture_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-capture_begin).count(),std::memory_order_relaxed);
        if(defer)gcnllr::gpu_bridge::note_recorded_copy();
#if GCNLLR_ASYNC_COPIES
        auto stream=std::make_shared<StreamedBytes>();stream->texture=texture;
#if GCNLLR_COMPOSED_SCANOUT
        if(!GCNLLR_OWNED_COMPLETION)stream->completion=aurora::gfx::queue_gpu_completion();
#else
        stream->ticket=aurora::gfx::queue_texture_readback(texture.texture);
#endif
#endif
        if(next_copy_token==UINT64_MAX)throw std::runtime_error("GPU copy identity exhausted");
        GcnllrNativeGxCopy descriptor{++next_copy_token,command.dest_address,row_bytes,rows,stride,0};
        if(stride<row_bytes) {
            descriptor.stride=descriptor.row_bytes=uint32_t(extent);
            descriptor.rows=1;
        }
        aurora::gfx::TextureTransfer transfer;
        if(stage_observed && observed_texture.token && observed_texture.address==descriptor.address) {
            const auto prior=observed_texture;
            observed_texture={};
            if(prior.row_bytes==row_bytes && prior.rows==rows && prior.stride==stride &&
               descriptor.token>prior.token && descriptor.token-prior.token<=64 &&
               uint64_t(texture.texture->size.width)*texture.texture->size.height<=65536) {
                // Order this immutable handle after its recording and before
                // later presentation. A superseding write just drops the ticket.
                gcnllr::gpu_bridge::submit_copies();
                transfer=aurora::gfx::stage_texture_rgba8(texture.texture);
                staged_count+=transfer.valid();
            }
        }
        {
            std::lock_guard lock(retained_mutex);
            invalidate_overlapping_texture_producers(descriptor);
            auto& inserted=retained_copies.emplace(descriptor.token,RetainedCopy{descriptor,{},std::move(texture)}).first->second;
            inserted.scene_capture=command.width>=600 && command.width<=640 && command.src_x<=640-command.width &&
                command.height>=400 && command.height<=528;
            inserted.transfer=std::move(transfer);
            if(stride<row_bytes && rows>1) {
                // No decoded GPU view represents this aliased layout.
                auto& retained=retained_copies.at(descriptor.token);
                retained.overlap_pitch=stride;
                retained.overlap_row_bytes=row_bytes;
            } else texture_producers[descriptor.address]=descriptor.token;
#if GCNLLR_ASYNC_COPIES
            retained_copies.at(descriptor.token).stream=stream;
#endif
        }
        try {
            machine_effect([&]{
                if(!config.own_copy(config.user,&descriptor))
                    throw std::runtime_error("Machine rejected GPU texture ownership");
            });
        } catch(...) {release_copy(descriptor.token);throw;}
#if GCNLLR_ASYNC_COPIES
        queue_stream(descriptor.token,descriptor.address,stream);
#endif
        resident_textures.fetch_add(1,std::memory_order_relaxed);
        owned_texture_copies.fetch_add(1,std::memory_order_relaxed);
        ++state.texture_copies;
        invalidate_memory_observations();sink->memory_boundary();
        return;
    }
    retire_streams(true);
    const auto resolve_begin=Clock::now();
    aurora::gfx::gxcore::copy_efb_to_texture(command);
    const auto readback_begin=Clock::now();
    const auto bytes=aurora::gfx::gxcore::read_efb_copy(command);
    const auto write_begin=Clock::now();
    const auto elapsed=[](Clock::time_point a,Clock::time_point b) {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b-a).count());
    };
    copy_resolve_ns.fetch_add(elapsed(resolve_begin,readback_begin),std::memory_order_relaxed);
    // The eager GPU round trip (segment, wait, encode) is a readback too.
    readback_ns.fetch_add(elapsed(readback_begin,write_begin),std::memory_order_relaxed);
    if (bytes.size()!=size_t(row_bytes)*rows)
        throw std::runtime_error("Native texture-copy CPU materialization is unsupported");
    machine_effect([&]{
        for (uint32_t row=0;row<rows;row++)
            if (!config.write_copy(config.user,command.dest_address+row*stride,bytes.data()+size_t(row)*row_bytes,
                                   row_bytes,0,0,0,0))
                throw std::runtime_error("Machine rejected GPU texture-copy write");
    });
    copy_write_ns.fetch_add(elapsed(write_begin,Clock::now()),std::memory_order_relaxed);
    eager_texture_copies.fetch_add(1,std::memory_order_relaxed);
    if(stride==row_bytes)
        aurora::gfx::gxcore::publish_efb_copy_memory(command.dest_address,bytes.data(),uint32_t(bytes.size()),
            command.destination_width,command.destination_height,command.format);
    invalidate_memory_observations();
    sink->memory_boundary();
    ++state.texture_copies;
}
/* A title-set presentation map from the guest's texture-copy x coordinates
 * to EFB columns (x' = ax*x + bx), for 2D effects a title draws in a
 * horizontally widened space whose copies must stay aligned with their
 * redraws. The destination keeps its size; the source span is resampled.
 * Identity unless a title scope is open. Display copies are never mapped. */
float copy_view_ax=1.f,copy_view_bx=0.f;
gxruntime::gxcore::EfbCopyCommand mapped_copy(const gxruntime::gxcore::EfbCopyCommand& command) {
    auto mapped=command;
    const float x0=copy_view_ax*float(command.src_x)+copy_view_bx;
    const float x1=copy_view_ax*float(command.src_x+command.width)+copy_view_bx;
    const long left=std::clamp(std::lround(x0),0L,1023L);
    const long right=std::clamp(std::lround(x1),left+1L,1024L);
    mapped.src_x=uint32_t(left);mapped.width=uint32_t(right-left);
    return mapped;
}
void copy(const gxruntime::gxcore::EfbCopyCommand& command,void*) {
    Measure measurement(copy_cost);
    if (command.clear) ++efb_generation;
    if (command.format==0xFu) { display_readback(command); return; }
    if (copy_view_ax!=1.f || copy_view_bx!=0.f)
        texture_copy(mapped_copy(command),(sink->bp[0x4D]&0x3FFu)<<5);
    else
        texture_copy(command,(sink->bp[0x4D]&0x3FFu)<<5);
}
/* Host render identity, settled when the renderer starts (both the new and
 * the retained-host path) and read by any thread through this lock. */
std::mutex render_identity_mutex;
std::string render_adapter;
GcnllrNativeGxRenderProfile render_profile{};
int render_path_mode() {
#if GCNLLR_RETAIL_PIPELINE
    return GCNLLR_GPU_FRAME_PACKETS ? 1 : 2;
#else
    return 0;
#endif
}
void settle_render_identity() {
    namespace webgpu=aurora::webgpu;
    const auto text=[](const wgpu::StringView& view) {
        if(!view.data)return std::string();
        return std::string(view.data,view.length==WGPU_STRLEN ? std::strlen(view.data):view.length);
    };
    const auto& info=webgpu::g_adapterInfo;
    std::string line=text(info.vendor)+" | "+text(info.device)+" | "+text(info.description)+" | backend="+
        std::to_string(static_cast<unsigned>(info.backendType))+" id="+std::to_string(info.vendorID)+":"+
        std::to_string(info.deviceID);
    for(char& c:line)if(c=='\n' || c=='\r')c=' ';
    GcnllrNativeGxRenderProfile profile{};
    profile.abi=GCNLLR_GX_RENDER_PROFILE_ABI;profile.size=sizeof profile;
    profile.capabilities=(webgpu::g_dualSourceBlendingSupported ? GCNLLR_GX_CAP_DUAL_SOURCE_BLENDING:0u)|
        (webgpu::g_bcTexturesSupported ? GCNLLR_GX_CAP_BC_TEXTURES:0u)|
        (webgpu::g_astcTexturesSupported ? GCNLLR_GX_CAP_ASTC_TEXTURES:0u)|
        (webgpu::g_textureComponentSwizzleSupported ? GCNLLR_GX_CAP_TEXTURE_SWIZZLE:0u)|
        (webgpu::g_hasCoreFeatures ? GCNLLR_GX_CAP_CORE_FEATURES:0u)|
        (webgpu::g_deviceLock ? GCNLLR_GX_CAP_DEVICE_LOCK:0u);
    profile.msaa_samples=std::max(1u,webgpu::g_graphicsConfig.msaaSamples);
    profile.texture_anisotropy=webgpu::g_graphicsConfig.textureAnisotropy;
    profile.depth_format=static_cast<uint32_t>(webgpu::g_graphicsConfig.depthFormat);
    profile.ubershader=uint32_t(aurora::gfx::ubershader_mode());
    profile.backend=static_cast<uint32_t>(info.backendType);
    profile.vendor_id=info.vendorID;profile.device_id=info.deviceID;
    profile.render_path=uint32_t(render_path_mode());
    std::lock_guard lock(render_identity_mutex);
    render_adapter=std::move(line);render_profile=profile;
}
void forget_render_identity() {
    std::lock_guard lock(render_identity_mutex);
    render_adapter.clear();render_profile={};
}
void stop() {
    const bool retain_host=retain_next_host;
    retain_next_host=false;
    if(fifo_worker) {
        try {fifo_worker->wait(true);}catch(const std::exception& e){fail(e.what());}
        fifo_worker->stop();
        const auto stats=fifo_worker->stats();
        std::fprintf(stderr,"[native-gx-worker] batches=%llu bytes=%llu barriers=%llu owner_calls=%llu cpu_us=%llu\n",
            (unsigned long long)stats.batches,(unsigned long long)stats.bytes,
            (unsigned long long)stats.barriers,(unsigned long long)stats.owner_calls,
            (unsigned long long)aurora::gfx::thread_cpu::cpu_us(aurora::gfx::thread_cpu::Role::GxWorker));
        fifo_worker.reset();
    }
    if (initialized) {try {flush_display_copies();retire_streams(true);} catch (const std::exception& e) {fail(e.what());}}
    if (initialized && profile) {
        profile_report(true);
        const Cost* costs[]={&fifo_cost,&draw_cost,&copy_cost,&present_cost,&status_cost,&owner_effect_cost};
        const char* names[]={"fifo-inclusive","draw","copy","present","status","owner-effect"};
        for (unsigned i=0;i<6;i++) std::fprintf(stderr,"[native-gx-cost] %s calls=%llu wall_ms=%.3f cpu_cycles=%llu\n",
            names[i],(unsigned long long)costs[i]->calls,double(costs[i]->wall_ns)/1e6,
            (unsigned long long)costs[i]->cpu_cycles);
    }
    if (initialized) std::fprintf(stderr,"[native-gx-summary] draws=%llu copies=%llu presents=%llu readback_ms=%.3f\n",
        (unsigned long long)state.draws,(unsigned long long)state.display_copies,
        (unsigned long long)state.presents,double(readback_ns.load(std::memory_order_relaxed))/1e6);
    if (initialized) {
        // Effective texture-copy provider: the build selection plus whether
        // the machine accepted GPU ownership (config.own_copy).
        const bool owned_provider=(!GCNLLR_GPU_OWNED_DISPLAY || GCNLLR_GPU_OWNED_TEXTURES) && config.own_copy;
        const auto load=[](const std::atomic<uint64_t>& v){return (unsigned long long)v.load(std::memory_order_relaxed);};
        std::fprintf(stderr,"[native-texture-copies] provider=%s gpu_owned_textures=%d gpu_owned_display=%d "
            "texture_copies=%llu owned=%llu eager=%llu resident_textures=%llu resident_texture_hits=%llu "
            "resident_texture_materializations=%llu resident_texture_incompatible=%llu incompatible_shapes=%zu "
            "owned_capture_ms=%.3f eager_resolve_ms=%.3f eager_segment_ms=%.3f eager_wait_ms=%.3f eager_encode_ms=%.3f eager_write_ms=%.3f\n",
            owned_provider ? "gpu-owned":"eager",int(GCNLLR_GPU_OWNED_TEXTURES),int(GCNLLR_GPU_OWNED_DISPLAY),
            (unsigned long long)state.texture_copies,load(owned_texture_copies),load(eager_texture_copies),
            load(resident_textures),load(resident_texture_hits),load(resident_texture_materializations),
            load(resident_texture_incompatible),incompatible_view_count,
            double(load(owned_copy_capture_ns))/1e6,double(load(copy_resolve_ns))/1e6,
            double(gcnllr::gx_counters::get(gcnllr::gx_counters::counters.copy_segment_ns))/1e6,
            double(gcnllr::gx_counters::get(gcnllr::gx_counters::counters.copy_wait_ns))/1e6,
            double(gcnllr::gx_counters::get(gcnllr::gx_counters::counters.copy_encode_ns))/1e6,
            double(load(copy_write_ns))/1e6);
        const auto& c=gcnllr::gx_counters::counters;
        const auto get=[](const std::atomic<uint64_t>& v){return (unsigned long long)gcnllr::gx_counters::get(v);};
        std::fprintf(stderr,"[native-texture-cache] palette hits=%llu conversions=%llu convert_ms=%.3f create_ms=%.3f uncached=%llu "
            "miss(no_identity=%llu new_object=%llu no_handle=%llu texture_data=%llu tlut_object=%llu tlut_data=%llu) "
            "static hits=%llu creates=%llu create_ms=%.3f uncached=%llu "
            "miss(no_identity=%llu new_object=%llu no_handle=%llu texture_data=%llu tlut_attached=%llu) "
            "dynamic_palette=%llu upload_mib=%.3f\n",
            get(c.palette_hits),get(c.palette_conversions),double(get(c.palette_convert_ns))/1e6,
            double(get(c.palette_create_ns))/1e6,get(c.palette_uncached),
            get(c.palette_misses[0]),get(c.palette_misses[1]),get(c.palette_misses[2]),get(c.palette_misses[3]),
            get(c.palette_misses[4]),get(c.palette_misses[5]),
            get(c.static_hits),get(c.static_creates),double(get(c.static_create_ns))/1e6,get(c.static_uncached),
            get(c.static_misses[0]),get(c.static_misses[1]),get(c.static_misses[2]),get(c.static_misses[3]),
            get(c.static_misses[4]),get(c.dynamic_palette_conversions),double(get(c.upload_bytes))/1048576.0);
    }
    if (initialized && frontend) std::fprintf(stderr,"[native-gx-fifo] bytes=%llu pending=%zu\n",
        (unsigned long long)state.fifo_bytes,frontend->pending_fifo_size());
#if GCNLLR_GX_ONE_COPY
    if(initialized && frontend)
        std::fprintf(stderr,"[native-gx-parser] borrowed=%llu copied-input=%llu\n",
            (unsigned long long)frontend->borrowed_bytes(),(unsigned long long)frontend->copied_bytes());
#elif GCNLLR_RETAIL_PIPELINE
    if(initialized && frontend)
        std::fprintf(stderr,"[native-gx-parser] incomplete-appends=%llu\n",
            (unsigned long long)frontend->partial_appends());
#endif
    if (initialized && std::getenv("GCNLLR_GPU_TRACE")) {
        std::fprintf(stderr,"[native-gx-fifo-tail] ");
        for(auto b:fifo_tail)std::fprintf(stderr,"%02X",b);
        std::fprintf(stderr,"\n");
    }
    const auto& cache=aurora::gfx::gxcore::texture_cache_stats();
    if (initialized) std::fprintf(stderr,"[native-gx-cache] generation_hits=%llu hashes=%llu epoch_queries=%llu epoch_cached=%llu\n",
        cache.generation_hits,cache.hashed_lookups,(unsigned long long)state.epoch_queries,(unsigned long long)state.epoch_cached);
    uint64_t copy_hits{},copy_misses{};aurora::gfx::gxcore::efb_copy_memory_stats(&copy_hits,&copy_misses);
    if(initialized)std::fprintf(stderr,"[native-gx-copy-cache] verified_hits=%llu invalidations=%llu\n",
        (unsigned long long)copy_hits,(unsigned long long)copy_misses);
#if !GCNLLR_RETAIL_PIPELINE
    if (initialized && sink) std::fprintf(stderr,"[native-gx-state] duplicate_draw_states=%llu duplicate_textures=%llu cache_placement_states=%llu\n",
        (unsigned long long)sink->duplicate_draw_states,(unsigned long long)sink->duplicate_textures,
        (unsigned long long)sink->cache_placement_states);
#endif
#if GCNLLR_ASYNC_COPIES
    std::fprintf(stderr,"[native-streamed-copies] retired=%llu polls=%llu barriers=%llu pending=%zu\n",
        (unsigned long long)streamed_retired,(unsigned long long)streamed_polls,
        (unsigned long long)streamed_barriers,streamed_effects.size());
    if(streamed_effects.size())fail("GPU stopped with unresolved ordered effects");
    streamed_effects={};streamed_pending.store(0);streamed_readbacks=0;streamed_guest_effects=0;
#endif
    if (initialized && frame_open) {
        try {gcnllr::gpu_bridge::finish();}
        catch(const std::exception& error) {fail(error.what());}
        catch(...) {fail("Native GPU completion failed during shutdown");}
        frame_open=false;
    }
    {
        std::lock_guard lock(retained_mutex);
        if(!retained_copies.empty())fail("GPU stopped with unresolved memory ownership");
        texture_producers.clear();retained_copies.clear();
        if(staged_count)std::fprintf(stderr,"[native-observed-copy] staged=%llu consumed=%llu\n",
            (unsigned long long)staged_count,(unsigned long long)staged_hits);
        staged_count=staged_hits=0;observed_texture={};
    }
    aurora::gfx::gxcore::set_owned_texture_lookup(nullptr);
    aurora::gfx::gxcore::set_texture_dirty_epoch_observer(nullptr);
    aurora::gfx::gxcore::set_efb_copy_epoch_observer(nullptr);
    native_scene.reset();
#if GC_WII_NATIVE_J3D
    native_j3d.reset();
#endif
    frontend.reset(); sink.reset();
#if GCNLLR_RETAIL_PIPELINE
    std::fprintf(stderr,"[native-retail-textures] queries=%llu reused=%llu stable_array_hits=%llu\n",
        (unsigned long long)retail_texture_ids.queries,(unsigned long long)retail_texture_ids.reused,
        (unsigned long long)retail_texture_ids.scope_hits);
    {
        const auto& ids=retail_texture_ids;
        const auto& c=gcnllr::gx_counters::counters;
        const auto get=[](const std::atomic<uint64_t>& v){return (unsigned long long)gcnllr::gx_counters::get(v);};
        std::fprintf(stderr,"[gpu-resources] compares=%llu compare_bytes=%llu skipped_bytes=%llu refreshes=%llu "
            "verified=%llu upload_bytes=%llu static_creates=%llu palette_conversions=%llu\n",
            (unsigned long long)ids.comparisons,(unsigned long long)ids.compared_bytes,
            (unsigned long long)ids.skipped_bytes,(unsigned long long)ids.refreshes,
            (unsigned long long)ids.verified,get(c.upload_bytes),get(c.static_creates),get(c.palette_conversions));
    }
    retail_active=false;retail_texture_ids.clear();aurora::gx::recomp::clear_guest_address_resolver();
#endif
    mouse_controls.stop();
    gamecube_pads.stop();
    if (initialized) {
        gcnllr::gpu_bridge::release();
        retained_host=retain_host && !failed.load();
        if(!retained_host)aurora_shutdown();
        initialized=false;forget_render_identity();
    } else if(retained_host && !retain_host) {
        aurora_shutdown();retained_host=false;
    }
    config={};memory_epochs.clear();
    gcnllr::present_trace::finish();
    if (frame_times) {std::fclose(frame_times);frame_times=nullptr;}
    frame_open=false;
}
int start(const GcnllrNativeGxConfig* input) {
    if (!input || input->abi!=GCNLLR_NATIVE_GX_ABI || initialized ||
        !input->bp_write || !input->write_copy || !input->data_directory || !input->cache_directory) return 0;
    if(bool(input->resolve_memory)!=bool(input->locate_memory))return 0;
    if(!input->resolve_memory && (!input->mem1 || input->mem1_size!=24u*1024u*1024u))return 0;
    const unsigned ownership=unsigned(input->own_copy!=nullptr)+unsigned(input->pending_read!=nullptr)+
        unsigned(input->prepare_read!=nullptr);
    if(ownership!=0 && ownership!=3)return 0;
#if GCNLLR_ASYNC_COPIES
    if(ownership!=3 || !input->retire_copy)return 0;
    streamed_retired=streamed_polls=streamed_barriers=0;
#endif
    config=*input;state={};native_frame_state={};failed.store(false);readback_ns.store(0);next_copy_token=0;
    if(++rollback_session==0)throw std::runtime_error("Renderer session identity exhausted");
    aurora::gfx::gxcore::reset_resident_geometry_stats();
    resident_textures.store(0);resident_texture_hits.store(0);
    resident_texture_materializations.store(0);resident_texture_incompatible.store(0);
#if GCNLLR_GX_FIFO_WORKER
    if(config.memory_epoch) {fail("Concurrent FIFO worker cannot use stopped-writer memory epochs");return 0;}
#endif
    fifo_tail.fill(0);
    ++efb_generation;depth_batches.clear();
    profile=std::getenv("GCNLLR_GX_PROFILE")!=nullptr;
    gpu_trace=std::getenv("GCNLLR_GPU_TRACE")!=nullptr;
    incompatible_view_count=0;
    fifo_cost={};draw_cost={};copy_cost={};present_cost={};status_cost={};owner_effect_cost={};last_profile=Clock::now();
    try {
        const char* controller_profile = std::getenv("GCNLLR_CONTROLLER_PROFILE");
        if (!config.hidden && controller_profile && *controller_profile &&
            !gamecube_pads.start(controller_profile))
            throw std::runtime_error("Unable to load the GameCube controller profile");
        if (!config.hidden && !gamecube_pads.enabled() && !gamecube_pads.start_default())
            throw std::runtime_error("Unable to start the GameCube controller ports");
        if (const char* encoded = std::getenv("GCNLLR_KEYBOARD_MOUSE"); gamecube_pads.enabled() && encoded) {
            std::istringstream bindings(encoded);
            if (!mouse_controls.start(bindings, std::getenv("GCNLLR_MOUSE_SENSITIVITY_FILE")))
                throw std::runtime_error("Unable to load Mouse + Keyboard bindings");
        }
        SDL_SetMainReady();
        if (std::getenv("GCNLLR_LOCAL_PAIR"))
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1");
        SDL_SetHint("GCNLLR_RENDER_HIDDEN",input->hidden ? "1" : "0");
        SDL_SetHint("GCNLLR_GX_FILL_WINDOW",
            std::getenv("GCNLLR_DISPLAY_FILL_WINDOW") || std::getenv("GCNLLR_DISPLAY_PIXEL_ASPECT") ? "1" : "0");
        uint32_t present_width=0,present_height=0;
        if (const char* fixed=std::getenv("GCNLLR_DISPLAY_ASPECT")) {
            const std::string_view ratio(fixed);
            const auto separator=ratio.find(':');
            if (separator==ratio.npos)
                throw std::runtime_error("Fixed display aspect must be WIDTH:HEIGHT");
            const char* split=ratio.data()+separator;
            const char* end=ratio.data()+ratio.size();
            const auto x=std::from_chars(ratio.data(),split,present_width);
            const auto y=std::from_chars(split+1,end,present_height);
            if (x.ec!=std::errc{} || x.ptr!=split || y.ec!=std::errc{} || y.ptr!=end ||
                !present_width || !present_height || present_width>16384u || present_height>16384u)
                throw std::runtime_error("Fixed display aspect must be WIDTH:HEIGHT");
        }
        aurora::webgpu::set_fixed_present_aspect(present_width,present_height);
        gcnllr::gpu_bridge::set_default_aspect(present_width,present_height);
        wide_host_target={};
        wide_host_target.fixed_width=present_width;wide_host_target.fixed_height=present_height;
        if(const char* selection=std::getenv("GCNLLR_WIDE_TARGET"); !selection || std::strcmp(selection,"0"))
            wide_host_target.enabled=!GCNLLR_NATIVE_TYPED_OUTPUT && !GC_WII_GX_WII &&
                (std::getenv("GCNLLR_DISPLAY_FILL_WINDOW") || std::getenv("GCNLLR_DISPLAY_PIXEL_ASPECT"));
        SDL_SetHint("GCNLLR_VALIDATE_GPU",std::getenv("GCNLLR_GPU_VALIDATE") ? "1" : "0");
#ifdef _WIN32
        HMODULE module{};char path[32768]{};
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<const char*>(&config),&module) || !GetModuleFileNameA(module,path,sizeof(path)))
            throw std::runtime_error("Native graphics runtime directory is unavailable");
        std::string runtime_path(path);
        runtime_path.resize(runtime_path.find_last_of("\\/")+1);
        SDL_SetHint("GCNLLR_NATIVE_RUNTIME_DIR",runtime_path.c_str());
        const unsigned system_length=GetSystemDirectoryA(path,sizeof(path));
        if (!system_length || system_length+2>=sizeof(path)) throw std::runtime_error("System runtime directory is unavailable");
        path[system_length]='\\';path[system_length+1]=0;
        SDL_SetHint("GCNLLR_SYSTEM_RUNTIME_DIR",path);
#endif
        AuroraConfig settings{};
        settings.appName=input->title;settings.userPath=input->data_directory;settings.cachePath=input->cache_directory;
#if defined(GCNLLR_GPU_VULKAN)
        settings.desiredBackend=BACKEND_VULKAN;
#elif defined(_WIN32)
        settings.desiredBackend=BACKEND_D3D12;
#elif defined(__APPLE__)
        settings.desiredBackend=BACKEND_METAL;
#else
        settings.desiredBackend=BACKEND_VULKAN;
#endif
        settings.windowWidth=800;settings.windowHeight=600;
        settings.windowPosX=-1;settings.windowPosY=-1;
        settings.vsync=false;settings.startFullscreen=false;settings.pauseOnFocusLost=false;
#if GCNLLR_SHADER_VALIDATION
        if(const char* sample_count=std::getenv("GCNLLR_VALIDATE_MSAA")) {
            const auto samples=std::strtoul(sample_count,nullptr,10);
            if(samples!=1 && samples!=2 && samples!=4 && samples!=8)
                throw std::runtime_error("MSAA validation requires 1, 2, 4 or 8 samples");
            settings.msaa=static_cast<uint32_t>(samples);
        }
#endif
        settings.allowJoystickBackgroundEvents=true;settings.logLevel=LOG_INFO;settings.logCallback=log_message;
        if(retained_host) {
            retained_host=false;initialized=true;
            auto* window=aurora::window::get_sdl_window();
            if(!window || !SDL_SetWindowTitle(window,input->title?input->title:"Wii"))
                throw std::runtime_error("Retained native GPU window is unavailable");
        } else {
        gcnllr::present_trace::start();
        auto info=aurora_initialize(0,nullptr,&settings);
        initialized=true;
        if (!info.window) throw std::runtime_error("Aurora did not create a native GPU window");
        if (mouse_controls.enabled())
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        if (info.backend==BACKEND_NULL) throw std::runtime_error("A real GPU backend is required");
        bool compatible=info.backend==settings.desiredBackend;
#if defined(_WIN32) && !defined(GCNLLR_GPU_VULKAN)
        // Dawn can open the hardware Vulkan adapter when D3D12 device
        // creation fails, including under Proton on Steam Deck.
        compatible=compatible || info.backend==BACKEND_VULKAN;
#endif
        if (!compatible) throw std::runtime_error("Requested native GPU backend is unavailable");
        if (input->hidden) SDL_HideWindow(info.window);
        else {
            gcnllr::outputs::place(info.window);
            place_playtest_window(info.window);
        }
        }
        gcnllr::gpu_bridge::initialize();
        settle_render_identity();
        GXInit(nullptr,0);
        GXSetCopyClear(GXColor{0,0,0,255},0xFFFFFFu);
        GXRenderModeObj mode{};mode.viTVmode=VI_TVMODE_NTSC_PROG;
        mode.fbWidth=mode.viWidth=640;mode.efbHeight=mode.xfbHeight=mode.viHeight=480;
        VIConfigure(&mode);
        if(GCNLLR_NATIVE_TYPED_OUTPUT) {aurora_set_frame_buffer_scale(1.0f);internal_scale=1;}
        else {
            wide_host_target.scale=gcnllr::gpu_bridge::efb_scale(std::getenv("GCNLLR_EFB_SCALE"));
            aurora_set_frame_buffer_scale(float(wide_host_target.scale));
            wgpu::Limits limits{};
            wide_host_target.max_dimension=aurora::webgpu::g_device.GetLimits(&limits)?limits.maxTextureDimension2D:0u;
            if(!wide_host_target.max_dimension)wide_host_target.enabled=false;
            wide_host_target.latch=gcnllr_gx_rollback_copies;
        }
        // A retained host that ran widescreen before must not carry it into Off.
        if(wide_override_set) {aurora::window::set_frame_buffer_aspect_override(0.f);wide_override_set=false;}
        /* The machine owns its physical EFB; resizing the presentation window
         * must not expand its raster grid to the host window's aspect. Only
         * a widescreen selection widens the host grid (update_wide_target);
         * guest EFB coordinates stay 640x480. */
        aurora::window::set_frame_buffer_aspect_fit(true);
        aurora_set_frame_interpolation(false);
        aurora_set_bloom(false);aurora_set_far_blur(false);aurora_set_ambient_occlusion(false);
        /* Consume the host SDK's initialization commands before retail GX
         * owns the renderer. Delaying this until end_frame overwrites the
         * guest's copy-clear with GXInit's grey default after its first copy. */
#if !GCNLLR_RETAIL_PIPELINE
        dol_guest_address_resolver_init_callback(&resolver,resolve,nullptr);
#endif
#if GCNLLR_RETAIL_PIPELINE
        frontend=std::make_unique<RetailGxFrontend>();
#else
        frontend=std::make_unique<RetailGxFrontend>(resolver);
        frontend->set_packet_drain_enabled(true);
#endif
        sink=std::make_unique<MachineSink>();
#if !GCNLLR_RETAIL_PIPELINE
        sink->core.set_guest_resolver(&resolver);sink->core.set_plan_observer(plan,nullptr);sink->core.set_copy_observer(copy,nullptr);
#endif
        aurora::gfx::gxcore::reset_texture_cache();
        invalidate_memory_observations();
        aurora::gfx::gxcore::set_texture_dirty_epoch_observer(texture_epoch);
        aurora::gfx::gxcore::set_efb_copy_epoch_observer(memory_epoch);
        aurora::gfx::gxcore::set_owned_texture_lookup(config.own_copy ? owned_texture:nullptr);
        frame_open=aurora_begin_frame();
        if (!frame_open) throw std::runtime_error("Initial native GPU frame failed");
        aurora::gx::fifo::drain();
#if GCNLLR_RETAIL_PIPELINE
        aurora::gx::recomp::set_guest_address_resolver([](void*,uint32_t address,uint32_t size,
            aurora::gx::recomp::AddressSpace space,aurora::gx::recomp::ResourceKind resource,
            const void** data,uint32_t* available) {
            DolGuestResolvedRange range{};
            if(!resolve(nullptr,address,size,static_cast<DolGuestAddressSpace>(space),
                static_cast<DolGuestResourceKind>(resource),&range))return false;
            // Resolving a texture pointer does not consume its RAM bytes.
            // The selected native resolver first considers an exact live GPU
            // view, then observes memory only if conversion really needs it.
            *data=range.data;*available=range.available;return true;
        },nullptr);
        gcnllr_aurora_retail_reset();gcnllr_aurora_retail_fit(1.f,1.f);
        gcnllr_aurora_retail_frame_projection(0.f,0.f);
        hud_count=0;
        gcnllr_aurora_retail_center_layout(false,0,1.f);
        retail_texture_ids.clear();aurora::gx::clear_static_texture_cache();
        retail_active=true;
        std::fprintf(stderr,"[native-gx-pipeline] provider=aurora-retail packet_frontend=0 gxcore_state_owner=0\n");
#endif
        if (const auto* path=std::getenv("GCNLLR_FRAME_TIMES")) {
            frame_times=gc_wii_fopen_new(path,0);
            if (!frame_times) throw std::runtime_error("Could not create new frame-time evidence");
            // Keep diagnostic disk writes out of a normal qualification run.
            // The bounded buffer holds over ten minutes and flushes on close.
            if(std::setvbuf(frame_times,frame_times_buffer.data(),_IOFBF,frame_times_buffer.size()))
                throw std::runtime_error("Could not buffer frame-time evidence");
            completion_service_ns=last_completion_service_ns=0;
            std::fprintf(frame_times,"frame,time_ns,present_call_ns,copy_readback_ns,main_cpu_cycles,completion_service_ns");
            if(profile && !GCNLLR_GX_FIFO_WORKER)
                std::fprintf(frame_times,",fifo_calls,fifo_ns,fifo_cycles,copy_cycles,status_cycles,present_cycles");
            std::fputc('\n',frame_times);
        }
        pump(true);
        if (!gcnllr::gpu_bridge::settle_framebuffer())
            throw std::runtime_error("Native framebuffer initialization did not settle");
#if GCNLLR_GX_FIFO_WORKER
        fifo_worker=std::make_unique<gcnllr::FifoWorker>([](std::span<const uint8_t> bytes,bool flush){
            static thread_local const bool registered=[] {
                aurora::gfx::thread_cpu::register_current(aurora::gfx::thread_cpu::Role::GxWorker);return true;
            }();
            (void)registered;
            RecordingBatch recording;
            Measure measurement(fifo_cost);
            invalidate_memory_observations();sink->memory_boundary();
            // The pinned donor's drain mode emits trace events at command
            // boundaries before its bounded ring fills. Keep the handoff as
            // one stream, including partial-command carry, instead of forcing
            // a parse/erase/packet handoff for every 1 KiB of guest commands.
            if(!bytes.empty() && (!frontend->write_fifo(bytes) || !flush_commands(true)))
                throw std::runtime_error(frontend->last_error() ? frontend->last_error() : "Native FIFO resource validation failed");
            if(flush) {
                if(!flush_commands())throw std::runtime_error("Native FIFO barrier failed");
                flush_geometry();flush_display_copies();
            }
#if GCNLLR_ASYNC_COPIES
            else {
                // A copy without a later PE finish must still execute. The
                // resolved copy already flushes preceding draw assembly in
                // GXCore. Encode those display copies without breaking draw
                // fusion at every unrelated CPU-to-worker handoff.
                flush_display_copies();
            }
#endif
#if GCNLLR_ASYNC_COPIES
            // Wait once for this completed batch on the worker. The next
            // earned device service joins this work before guest execution
            // continues; host latency must not extend guest PE wait time.
            retire_streams(true);
#else
            retire_streams(flush);
#endif
            if(failed.load())throw std::runtime_error("Native FIFO worker failed");
        });
#endif
        std::fprintf(stderr,"[native-gx] translation=%s vi=%s\n",fifo_worker ? "worker" : "synchronous",
            GCNLLR_GX_COOPERATIVE_VI ? "completed-scanout/recording-lock" : "full-barrier");
        return 1;
    } catch (const std::exception& e) { fail(e.what());stop();return 0; }
}
int fifo(const uint8_t* bytes,uint32_t size) {
    if (!initialized || failed.load() || (!bytes && size)) return 0;
#if GCNLLR_GPU_TRACE_CACHE
    const bool trace=gpu_trace;
#else
    const bool trace=std::getenv("GCNLLR_GPU_TRACE")!=nullptr;
#endif
    if(trace) {
        const auto count=std::min<size_t>(size,fifo_tail.size());
        std::memmove(fifo_tail.data(),fifo_tail.data()+count,fifo_tail.size()-count);
        if(count)std::memcpy(fifo_tail.data()+fifo_tail.size()-count,bytes+size-count,count);
    }
    try {
        if(fifo_worker)fifo_worker->append({bytes,size});
        else {
#if GCNLLR_RETAIL_PIPELINE
            StoppedArrayWriters stopped;
#endif
            Measure measurement(fifo_cost);
            invalidate_memory_observations();sink->memory_boundary();
            if (!frontend->write_fifo({bytes,size}) || !flush_commands(true))
                throw std::runtime_error(frontend->last_error() ? frontend->last_error() : "Native FIFO resource validation failed");
#if GCNLLR_ASYNC_COPIES
            // Owner-thread translation eliminates a condition-variable
            // round-trip for each small emulated GPU quantum. Actual GPU
            // encoding remains on Aurora's render worker. Composed ownership
            // joins for PE effects rather than every small FIFO quantum.
            flush_display_copies();service_streams();
#endif
        }
        state.fifo_bytes+=size;
        return !failed.load();
    } catch (const std::exception& e) { fail(e.what());return 0; }
}
int drain() {
    if (!initialized || failed.load()) return 0;
    try {
        gcnllr::gpu_bridge::validate_submission();
        if(fifo_worker)fifo_worker->wait(true);
        else {
            invalidate_memory_observations();sink->memory_boundary();
            if (!flush_commands())
                throw std::runtime_error(frontend->last_error() ? frontend->last_error() : "Native FIFO resource validation failed");
            flush_geometry();flush_display_copies();retire_streams(true);
        }
        return !failed.load();
    } catch (const std::exception& e) { fail(e.what());return 0; }
}
template<bool Live>
void observe(GcnllrNativeGxStatus* output,GcWiiNativePoll* live) {
    Measure measurement(status_cost);
    try {
        if(initialized)gcnllr::gpu_bridge::validate_submission();
        if(fifo_worker) {
            if(GCNLLR_GX_COOPERATIVE_VI)fifo_worker->service();
            else fifo_worker->wait();
        }
    }catch(const std::exception& e){fail(e.what());}
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI && !recording.try_lock()) {
        gcnllr::hitch::Span wait(GCN_HITCH_RECORDING_LOCK);
        recording.lock();
    }
    if (initialized) pump();
    if constexpr (Live) {
        profile_report();
        live->display_copies=state.display_copies;
        live->failed=failed.load();live->quit=state.quit;
        live->pad=state.pad;live->pointer=state.pointer;
        return;
    }
    const auto& cache=aurora::gfx::gxcore::texture_cache_stats();
    state.texture_generation_hits=cache.generation_hits;state.texture_hashes=cache.hashed_lookups;
    aurora::gfx::gxcore::efb_copy_memory_stats(&state.verified_copy_hits,&state.verified_copy_misses);
    profile_report();
    *output=state;output->failed=failed.load();output->readback_ns=readback_ns.load(std::memory_order_relaxed);
    output->resident_textures=resident_textures.load(std::memory_order_relaxed);
#if GCNLLR_RETAIL_PIPELINE
    output->resource_compares=retail_texture_ids.comparisons;
    output->resource_compare_bytes=retail_texture_ids.compared_bytes;
    output->resource_skipped_bytes=retail_texture_ids.skipped_bytes;
    output->resource_verified=retail_texture_ids.verified;
    output->resource_refreshes=retail_texture_ids.refreshes;
#endif
    output->resident_texture_hits=resident_texture_hits.load(std::memory_order_relaxed);
    output->resident_texture_materializations=resident_texture_materializations.load(std::memory_order_relaxed);
    output->resident_texture_incompatible=resident_texture_incompatible.load(std::memory_order_relaxed);
    namespace counted=gcnllr::gx_counters;
    const auto& c=counted::counters;
    static_assert(counted::MissKinds==GCNLLR_NATIVE_GX_TEXTURE_MISS_KINDS);
    output->reinterpret_count=counted::get(c.reinterpret_count);
    output->reinterpret_ns=counted::get(c.reinterpret_ns);
    using Role=aurora::gfx::thread_cpu::Role;
    output->render_cpu_ns=aurora::gfx::thread_cpu::cpu_us(Role::RenderWorker)*1000;
    output->fifo_cpu_ns=aurora::gfx::thread_cpu::cpu_us(Role::GxWorker)*1000;
    output->compile_cpu_ns=gcnllr::compilers.ns();
    output->cache_writer_cpu_ns=gcnllr::cache_writer.ns();
    output->blob_writer_cpu_ns=gcnllr::blob_writer.ns();
    output->palette_hits=counted::get(c.palette_hits);output->palette_uncached=counted::get(c.palette_uncached);
    output->palette_conversions=counted::get(c.palette_conversions);
    output->palette_convert_ns=counted::get(c.palette_convert_ns);output->palette_create_ns=counted::get(c.palette_create_ns);
    output->static_texture_hits=counted::get(c.static_hits);output->static_texture_uncached=counted::get(c.static_uncached);
    output->static_texture_creates=counted::get(c.static_creates);output->static_texture_create_ns=counted::get(c.static_create_ns);
    for(unsigned i=0;i<counted::MissKinds;++i) {
        output->palette_misses[i]=counted::get(c.palette_misses[i]);
        output->static_texture_misses[i]=counted::get(c.static_misses[i]);
    }
    output->dynamic_palette_conversions=counted::get(c.dynamic_palette_conversions);
    output->texture_upload_bytes=counted::get(c.upload_bytes);
    output->eager_texture_copies=eager_texture_copies.load(std::memory_order_relaxed);
    output->owned_texture_copies=owned_texture_copies.load(std::memory_order_relaxed);
    output->copy_resolve_ns=copy_resolve_ns.load(std::memory_order_relaxed);
    output->copy_segment_ns=counted::get(c.copy_segment_ns);output->copy_wait_ns=counted::get(c.copy_wait_ns);
    output->copy_encode_ns=counted::get(c.copy_encode_ns);
    output->copy_write_ns=copy_write_ns.load(std::memory_order_relaxed);
    output->owned_copy_capture_ns=owned_copy_capture_ns.load(std::memory_order_relaxed);
}
void status(GcnllrNativeGxStatus* output) {
    if(output)observe<false>(output,nullptr);
}
void poll_live(GcWiiNativePoll* live) {
    if(live)observe<true>(nullptr,live);
}
int service() {
    if(!initialized || failed.load())return 0;
    try {
        gcnllr::gpu_bridge::validate_submission();
        if(fifo_worker) {
            fifo_worker->service();
#if GCNLLR_ASYNC_COPIES
            // This service is an earned guest-device deadline/observation.
            // Host GPU latency may stall the host here, but must not consume
            // more guest time while the CPU spins on a late PE completion.
            // Keep the copies batched; retire the submitted batch together.
            if(fifo_worker->pending())fifo_worker->wait();
            // Defensive completion for effects produced outside a normal
            // handoff. Ordinary batches retire before their parsed marker.
            if(streamed_pending.load(std::memory_order_acquire))fifo_worker->wait(true);
#endif
        }
#if GCNLLR_ASYNC_COPIES
        else service_streams();
#elif GCNLLR_GPU_OWNED_DISPLAY
        else flush_display_copies();
#endif
        return !failed.load();
    }
    catch(const std::exception& e){fail(e.what());return 0;}
}
int peek(uint32_t depth,uint16_t x,uint16_t y,uint32_t* value) {
    if (!value || !drain()) return 0;
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
    if (depth==2) {
        try {return gcnllr::gpu_bridge::peek_scanout(x,y,value);}
        catch(const std::exception& e) {fail(e.what());return 0;}
    }
    if (x>=gcnllr::efb_width || y>=gcnllr::efb_height || depth>1) return 0;
    try {
        *value=gcnllr::gpu_bridge::read_point(depth,(uint32_t(x)<<16)|y);
#if GCNLLR_RETAIL_PIPELINE
        if(!depth && (sink->bp[0x43]&7u)!=1u)*value|=0xff000000u;
#endif
        return 1;
    } catch (const std::exception& e) {fail(e.what());return 0;}
}
int present_impl(const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,
                 const gcnllr::gpu_bridge::EncodedImageHandle& resident={},
                 const std::vector<gcnllr::gpu_bridge::DisplaySpan>& spans={},
                 const uint32_t* picture=nullptr) {
    Measure measurement(present_cost);
    if (!initialized || failed.load()) return 0;
    if(GCNLLR_GX_COOPERATIVE_VI) {
        if(!service())return 0;
    } else if(!drain())return 0;
    const auto start=Clock::now();
    try {
        std::unique_lock recording(recording_mutex,std::defer_lock);
        if(GCNLLR_GX_COOPERATIVE_VI) {
            recording.lock();
            // Preserve pending geometry before closing its recording packet.
            // Owner effects release this lock only after earlier assembly was
            // flushed for their copy/token, so this cannot re-enter a draw.
            flush_geometry();
        }
        const bool shown=
#if GCNLLR_NATIVE_TYPED_OUTPUT && GCNLLR_QUEUED_PRESENT
            picture ? gcnllr::gpu_bridge::present_picture(picture,width,height,stride) :
#endif
            !spans.empty() ? gcnllr::gpu_bridge::present_display_spans(spans,width,height) :
            resident ? gcnllr::gpu_bridge::present_display_copy(resident,width,height) :
            gcnllr::gpu_bridge::present(yuy2,width,height,stride);
        if (!shown)
            throw std::runtime_error("VI frame could not be presented");
        aurora::gfx::gxcore::note_frame_presented();
        ++state.presents;
        if(resident || !spans.empty())++state.resident_scanouts;
        ++efb_generation;
        const auto now=Clock::now();
        if (frame_times) {
            const auto completion_ns=completion_service_ns.load(std::memory_order_relaxed);
            uint64_t cycles{};
#ifdef _WIN32
            QueryThreadCycleTime(GetCurrentThread(),&cycles);
#endif
            std::fprintf(frame_times,"%llu,%llu,%llu,%llu,%llu,%llu",(unsigned long long)state.presents,
                (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count(),
                (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count(),
                (unsigned long long)readback_ns.load(std::memory_order_relaxed),(unsigned long long)cycles,
                (unsigned long long)(completion_ns-last_completion_service_ns));
            // Only read owner-thread totals. Copy work may be nested in FIFO.
            if(profile && !GCNLLR_GX_FIFO_WORKER)
                std::fprintf(frame_times,",%llu,%llu,%llu,%llu,%llu,%llu",
                    (unsigned long long)fifo_cost.calls,(unsigned long long)fifo_cost.wall_ns,
                    (unsigned long long)fifo_cost.cpu_cycles,(unsigned long long)copy_cost.cpu_cycles,
                    (unsigned long long)status_cost.cpu_cycles,(unsigned long long)present_cost.cpu_cycles);
            std::fputc('\n',frame_times);
            last_completion_service_ns=completion_ns;
        }
        pump(true);return 1;
    } catch (const std::exception& e) {fail(e.what());return 0;}
}
int present(const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride) {
    return present_impl(yuy2,width,height,stride);
}
int present_copy(uint64_t token,uint32_t width,uint32_t height,uint32_t stride) {
    if(!initialized || failed.load())return -1;
    const auto retained=retained_copy(token);
    if(!(retained.copy.flags&GCNLLR_NATIVE_GX_COPY_DISPLAY) || !retained.image ||
       width!=retained.copy.row_bytes/2 || height!=retained.copy.rows ||
       stride!=retained.copy.stride)return 0;
    return present_impl(nullptr,width,height,stride,retained.image) ? 1:-1;
}
int present_spans(const GcnllrNativeGxScanoutSpan* plan,uint32_t count,uint32_t width,uint32_t height) {
    if(!initialized || failed.load())return -1;
    if(!plan || !count || count>576 || !width || !height || width>640 || height>576)return 0;
    try {
        std::vector<gcnllr::gpu_bridge::DisplaySpan> spans;spans.reserve(count);
        uint64_t end=0,total=uint64_t(width)*height*2;
        for(uint32_t n=0;n<count;n++) {
            const auto& p=plan[n];
            if(!p.size || ((p.source_offset|p.destination_offset|p.size)&3u) ||
               p.destination_offset!=end ||
               uint64_t(p.destination_offset)+p.size>total)return 0;
            if(p.token) {
                const auto retained=retained_copy(p.token);
                if(!(retained.copy.flags&GCNLLR_NATIVE_GX_COPY_DISPLAY) || !retained.image ||
                   uint64_t(p.source_offset)+p.size>uint64_t(retained.copy.row_bytes)*retained.copy.rows)return 0;
                spans.push_back({retained.image,p.source_offset,p.destination_offset,p.size,{}});
            } else {
                GcnllrNativeGxMemory memory{};
                if(!gcnllr::gx_memory(config,p.source_offset,p.size,memory))return 0;
                if(config.pending_read && config.pending_read(config.user,p.source_offset,p.size) &&
                   (!config.prepare_read || !config.prepare_read(config.user,p.source_offset,p.size)))
                    throw std::runtime_error("CPU scanout observation failed");
                spans.push_back({{},0,p.destination_offset,p.size,
                    std::vector<uint8_t>(memory.bytes,memory.bytes+p.size)});
            }
            end+=p.size;
        }
        if(end!=total)return 0;
        return present_impl(nullptr,width,height,width*2,{},spans)?1:-1;
    } catch(const std::exception& e){fail(e.what());return -1;}
}
#if !GCNLLR_NATIVE_DRAW_SINK
#include "checkpoint.inc"
#endif
#if GCNLLR_RETAIL_PIPELINE
#include "rollback.inc"
#endif
const GcnllrNativeGxApi api={GCNLLR_NATIVE_GX_ABI,start,fifo,drain,status,peek,stop,present,service,
    GCNLLR_NATIVE_GX_RESIDENT_COPY|GCNLLR_NATIVE_GX_SLICED_TEXTURE_COPIES
        |(GCNLLR_GX_COOPERATIVE_VI ? GCNLLR_NATIVE_GX_COMPLETED_SCANOUT : 0u)
        |(GCNLLR_ASYNC_COPIES ? GCNLLR_NATIVE_GX_STREAMED_COPY : 0u)
        |(GCNLLR_COMPOSED_SCANOUT ? GCNLLR_NATIVE_GX_DEFERRED_RETIREMENT : 0u)
        |(GCNLLR_GPU_OWNED_DISPLAY ? GCNLLR_NATIVE_GX_DISPLAY_COLOR|GCNLLR_NATIVE_GX_COPY_RANGE : 0u)
        |((GCNLLR_GPU_OWNED_TEXTURES || GCNLLR_NATIVE_TYPED_OUTPUT) ? GCNLLR_NATIVE_GX_TEXTURE_VIEWS : 0u)
        |(GCNLLR_GX_COOPERATIVE_VI && !GCNLLR_GPU_OWNED_DISPLAY ? GCNLLR_NATIVE_GX_COMPOSED_SCANOUT : 0u)
        |(!GCNLLR_GX_FIFO_WORKER && !GCNLLR_ASYNC_COPIES && !GCNLLR_COMPOSED_SCANOUT && !GCNLLR_GX_COOPERATIVE_VI &&
          !GCNLLR_RESIDENT_XFB ? GCNLLR_NATIVE_GX_SERIAL_RAM_WRITES : 0u),

    materialize_copy,release_copy,present_copy,present_spans,materialize_copy_range};
int retain_session() {
    if(!initialized || failed.load() || retain_next_host || retained_host || !SDL_IsMainThread())return 0;
    retain_next_host=true;return 1;
}
void cancel_session() {
    retain_next_host=false;
    if(retained_host) {aurora_shutdown();retained_host=false;}
}
uint64_t session_window_identity() {
    if(!initialized && !retained_host)return 0;
    auto* window=aurora::window::get_sdl_window();
    return window?uint64_t(SDL_GetWindowID(window)):0;
}
const GcWiiNativeSessionApi session_api={GC_WII_NATIVE_SESSION_ABI,retain_session,cancel_session,session_window_identity};
int display_aspect(uint32_t numerator,uint32_t denominator) {
    return initialized && !failed.load() && SDL_IsMainThread() &&
        gcnllr::display_aspect::set({numerator,denominator});
}
const GcWiiNativeDisplayApi display_api={GC_WII_NATIVE_DISPLAY_ABI,display_aspect};
}
#ifdef _WIN32
#define GCNLLR_EXPORT __declspec(dllexport)
#else
#define GCNLLR_EXPORT __attribute__((visibility("default")))
#endif
extern "C" GCNLLR_EXPORT void gc_wii_native_output_totals(uint64_t* frame,uint64_t* staging,uint64_t* layers) {
    *frame=gcnllr::hitch::frameSlotNs.load(std::memory_order_relaxed);
    *staging=gcnllr::hitch::stagingSlotNs.load(std::memory_order_relaxed);
    *layers=gcnllr::hitch::generatedLayers.load(std::memory_order_relaxed);
}
extern "C" GCNLLR_EXPORT void gcnllr_native_gx_set_hitch_sink(GcnHitchEmit emit,GcnHitchCount count) {
    gcnllr::hitch::sink=emit;
    gcnllr::hitch::counter=count;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeSessionApi* gc_wii_native_session_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_SESSION_ABI?&session_api:nullptr;
}
#if GCNLLR_NATIVE_TYPED_OUTPUT && GCNLLR_QUEUED_PRESENT
extern "C" uint64_t gc_wii_generated_frames();
namespace {
int select_interpolation(uint32_t hz) {
    return initialized && !failed.load() && SDL_IsMainThread() &&
        gcnllr::gpu_bridge::set_typed_interpolation(hz);
}
void interpolation_stats(GcWiiNativeInterpolationStats* out) {
    if(out)*out={gcnllr::gpu_bridge::submitted_scanouts(),aurora_get_shown_frames(),
        gc_wii_generated_frames(),gcnllr::gpu_bridge::typed_interpolation_target()};
}
const GcWiiNativeInterpolationApi interpolation_api={GC_WII_NATIVE_INTERPOLATION_ABI,
    select_interpolation,gcnllr::gpu_bridge::set_scanout_timing,interpolation_stats};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeInterpolationApi* gc_wii_native_interpolation_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_INTERPOLATION_ABI?&interpolation_api:nullptr;
}
namespace {
int picture_capture(uint32_t enabled) {
    if(!initialized || failed.load())return 0;
    try{gcnllr::gpu_bridge::set_picture_capture(enabled!=0);return 1;}catch(const std::exception& e){fail(e.what());return 0;}
}
int picture_read(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,GcWiiNativePicture* out) {
    if(!initialized || failed.load())return 0;
    try{return gcnllr::gpu_bridge::read_picture(address,yuy2,width,height,stride,out);}catch(const std::exception& e){fail(e.what());return 0;}
}
int picture_begin_read(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride) {
    if(!initialized || failed.load())return 0;
    try{return gcnllr::gpu_bridge::begin_picture_read(address,yuy2,width,height,stride);}catch(const std::exception& e){fail(e.what());return 0;}
}
int picture_finish_read(uint32_t wait,GcWiiNativePicture* out) {
    if(!initialized || failed.load())return -1;
    try{return gcnllr::gpu_bridge::finish_picture_read(wait!=0,out);}catch(const std::exception& e){fail(e.what());return -1;}
}
int picture_present(const uint32_t* argb,uint32_t width,uint32_t height,uint32_t stride) {
    if(!initialized || failed.load() || !argb || stride<width || !gcnllr::gpu_bridge::picture_fits(width,height))return 0;
    return present_impl(nullptr,width,height,stride,{},{},argb);
}
const GcWiiNativePictureApi picture_api={GC_WII_NATIVE_PICTURE_ABI,picture_capture,picture_read,picture_present,
    picture_begin_read,picture_finish_read};
}
extern "C" GCNLLR_EXPORT const GcWiiNativePictureApi* gc_wii_native_picture_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_PICTURE_ABI?&picture_api:nullptr;
}
#endif
extern "C" GCNLLR_EXPORT const GcWiiNativeDisplayApi* gc_wii_native_display_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_DISPLAY_ABI?&display_api:nullptr;
}
#if GCNLLR_RETAIL_PIPELINE
#if GCNLLR_PERSISTENT_GEOMETRY
extern "C" bool gcnllr_aurora_geometry_epoch(const void* data,uint32_t size,uint32_t* address,uint64_t* epoch) {
    // A synchronous first-write tracker supplies memory_epoch for both
    // arrays and textures. texture_epoch falls back to it after resolving
    // pending copies. The visibility provider has a separate callback.
    if(!retail_active || (!config.texture_epoch && !config.memory_epoch) || !data || !size ||
       !gcnllr::gx_address(config,data,size,*address))return false;
    return texture_epoch(*address,size,epoch);
}
#endif
static auto retail_identity(const gcnllr::RetailTextureIdentity::Key& key,const uint8_t* data,bool texture,uint32_t slot=UINT32_MAX) {
    const auto address=key[0],size=key[1];
    if(resource_writers_stopped) {
        // Resolving a resident copy can publish new bytes and end the scope.
        if(!observe_pending_memory(address,size))throw std::runtime_error("GX resource observation failed");
        return retail_texture_ids.identify(key,data,[&](uint64_t* epoch){
            return observed_epoch(address,size,epoch);
        },array_read_scope,slot);
    }
    return retail_texture_ids.identify(key,data,[&](uint64_t* epoch){
        return texture ? texture_epoch(address,size,epoch) : memory_epoch(address,size,epoch);
    },0,slot);
}
extern "C" uint64_t gcnllr_aurora_retail_array(const void* data,uint32_t bytes,uint32_t slot) {
    if(!retail_active || !data || !bytes)return 0;
    uint32_t address;
    if(!gcnllr::gx_address(config,data,bytes,address))
        throw std::runtime_error("Native retail array exceeds consumer memory");
    const auto* begin=static_cast<const uint8_t*>(data);
#if GCNLLR_EXACT_GEOMETRY
    // An indexed draw can use a different length of the same array each
    // time. A GPU publication ends the scope before we consult the prefix.
    if(!observe_pending_memory(address,bytes))throw std::runtime_error("GX array observation failed");
    const auto epoch_for=+[](uint32_t start,uint32_t length) -> uint64_t {
        uint64_t value=0;
        return config.memory_epoch(config.user,start,length,&value) ? value : 0;
    };
    const auto identity=retail_texture_ids.array_prefix(address,begin,bytes,
        array_writers_stopped ? array_read_scope : 0,slot,config.memory_epoch ? epoch_for : nullptr);
#else
    const auto identity=array_writers_stopped
        ? retail_texture_ids.array_prefix(address,begin,bytes,array_read_scope,slot)
        : retail_identity({address,bytes,0,0,UINT32_MAX,0},begin,false,slot);
#endif
    return (uint64_t(identity.first)<<32)|identity.second;
}
extern "C" bool gcnllr_aurora_retail_texture(const void* data,uint32_t bytes,uint32_t width,
    uint32_t height,uint32_t format,uint32_t mips,uint32_t* id,uint32_t* version) {
    if(!retail_active || !bytes || !data)return false;
    uint32_t address;
    if(!gcnllr::gx_address(config,data,bytes,address))return false;
    const auto identity=retail_identity({address,bytes,width,height,format,mips},
        static_cast<const uint8_t*>(data),true);
    *id=identity.first;*version=identity.second;return true;
}
extern "C" void gcnllr_aurora_retail_draw() {
    if(retail_active){++state.draws;++efb_generation;}
}
extern "C" void gcnllr_aurora_retail_observe(const void* data,uint32_t size) {
    if(!retail_active || !size || !data)return;
    uint32_t address;
    if(!gcnllr::gx_address(config,data,0,address))return; /* donor-owned storage */
    if(!gcnllr::gx_address(config,data,size,address) || !observe_pending_memory(address,size))
        throw std::runtime_error("Native retail resource observation failed");
}
// The exact live machine producer is the authority, including CPU writes and
// overlap retirement. On a miss the normal native texture decoder observes RAM.
std::shared_ptr<aurora::gfx::TextureRef> gcnllr_aurora_retail_owned(
    const void* data,uint32_t bytes,uint32_t width,uint32_t height,uint32_t format,uint32_t mips) {
    if(!retail_active || !config.own_copy || !data || !bytes || mips>1)return {};
    uint32_t address;
    if(!gcnllr::gx_address(config,data,bytes,address))return {};
    return owned_texture(address,bytes,format,width,height);
}
std::shared_ptr<aurora::gfx::TextureRef> gcnllr_aurora_retail_owned_ci8(
    [[maybe_unused]] const GXTexObj_& input, [[maybe_unused]] const GXTlutObj_& tlut) {
#if GCNLLR_GPU_OWNED_TEXTURES
    if (!retail_active || !config.own_copy || !input.data || input.mip_count() != 1 ||
        !tlut.data || !tlut.numEntries) return {};
    const auto size = aurora::gx::recomp::texture_byte_size(input);
    uint32_t address;
    if (!size || !gcnllr::gx_address(config, input.data, size, address)) return {};
    std::unique_lock lock(retained_mutex);
    auto found = find_texture_producer(address);
    if (found == retained_copies.end() || !is_intensity8_copy(found->second.texture.format) ||
        !dense_texture_copy(found->second, size, input.width(), input.height())) return {};
    const RetainedCopy::PaletteKey key{
        tlut.data, tlut.tlutObjId, tlut.tlutDataVersion, tlut.format, tlut.numEntries};
    const bool cacheable = tlut.tlutObjId && !tlut.no_cache();
    if (cacheable && found->second.palette_view && found->second.palette_key == key) {
        resident_texture_hits.fetch_add(1, std::memory_order_relaxed);
        return found->second.palette_view;
    }
    const uint64_t token = found->first;
    lock.unlock();
    // Palette bytes remain guest memory and the read may itself have to wait
    // on an owned copy. Observe them without re-entering the retained mutex.
    gcnllr_aurora_retail_observe(tlut.data, std::min<uint32_t>(tlut.numEntries, 256) * 2);
    lock.lock();
    found = find_texture_producer(address);
    if (found == retained_copies.end() || found->first != token) return {};
    auto view = gcnllr::gpu_bridge::colorize_ci8(found->second.texture.texture, tlut);
    if (cacheable) {
        found->second.palette_key = key;
        found->second.palette_view = view;
    }
    resident_texture_hits.fetch_add(1, std::memory_order_relaxed);
    return view;
#else
    return {};
#endif
}
extern "C" bool gcnllr_aurora_scene_capture(uint32_t address,uint32_t width,uint32_t height) {
    std::lock_guard lock(retained_mutex);
    const auto it=find_texture_producer(address);
    if(it==retained_copies.end() || !it->second.scene_capture)return false;
    const auto& t=it->second.texture;
    return t.texture && t.width==width && t.height==height;
}
extern "C" bool gcnllr_aurora_retail_bp(uint32_t reg,uint32_t value) {
    if(!retail_active)return false;
    sink->bp[reg]=value;sink->bp_seen[reg]=true;
    if(reg==0x45 || reg==0x47 || reg==0x48) {
        gcnllr_aurora_retail_finish();
        flush_display_copies();ordered_bp_effect(reg,value);return true;
    }
    if(reg!=0x52)return false;
    gcnllr_aurora_retail_finish();
    const auto& bp=sink->bp;
    const uint32_t width=(bp[0x4a]&1023u)+1,height=((bp[0x4a]>>10)&1023u)+1;
    const bool display=(value&(1u<<14))!=0;
    const bool half=!display && (value&(1u<<9));
    const uint32_t dst_width=half?(width+1)/2:width,dst_height=half?(height+1)/2:height;
    const uint32_t format=display?0xf:gcnllr::retail_copy_format(value,(bp[0x43]&7u)==3u);
    const auto tile=gcnllr::native_copy_layout(format);
    if(!display && !tile.bytes)throw std::runtime_error("Native retail copy format is unsupported");
    const uint32_t bytes=display?0:((dst_width+tile.width-1)/tile.width)*
        ((dst_height+tile.height-1)/tile.height)*tile.bytes;
    const auto c0=bp[0x4f],c1=bp[0x50],cz=bp[0x51];
    const gxruntime::gxcore::EfbCopyCommand command{
        .dest_address=(bp[0x4b]&guest_gpu_address_mask)<<5,.byte_size=bytes,.format=format,
        .src_x=bp[0x49]&1023u,.src_y=(bp[0x49]>>10)&1023u,.width=width,.height=height,
        .destination_width=dst_width,.destination_height=dst_height,.clear=(value&(1u<<11))!=0,
        .clear_r=c0&255,.clear_g=(c1>>8)&255,.clear_b=c1&255,.clear_a=(c0>>8)&255,.clear_z=cz&0xffffff,
        .color_update=!sink->bp_seen[0x41] || (bp[0x41]&8)!=0,
        .alpha_update=!sink->bp_seen[0x41] || (bp[0x41]&16)!=0,
        .depth_update=!sink->bp_seen[0x40] || (bp[0x40]&16)!=0,
        .efb_has_alpha=!sink->bp_seen[0x43] || (bp[0x43]&7)==1};
    copy(command,nullptr);
    if(!display) {
        aurora::gx::g_gxState.stateDirty=true;
        for(auto& binding:aurora::gx::g_gxState.textures)binding.texObj.texObjId=0;
    }
    return true;
}
#endif
extern "C" GCNLLR_EXPORT GcWiiNativePollFn gc_wii_native_get_poll(uint32_t abi) {
    return abi==GC_WII_NATIVE_POLL_ABI ? poll_live : nullptr;
}
extern "C" GCNLLR_EXPORT const GcnllrNativeGxApi* gcnllr_native_gx_get_api(uint32_t abi) {
    return abi==GCNLLR_NATIVE_GX_ABI ? &api : nullptr;
}

void gcnllr::draw_mouse_settings() {
    if (!mouse_controls.settings_open() || !ImGui::GetCurrentContext())
        return;
    namespace mk = gcnllr::keyboard_mouse;
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({io.DisplaySize.x * .5f, io.DisplaySize.y * .5f},
                            ImGuiCond_Always, {.5f,.5f});
    ImGui::SetNextWindowSize({std::min(380.f, io.DisplaySize.x * .9f), 0.f});
    bool open = true;
    if (ImGui::Begin("Mouse + Keyboard", &open,
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_AlwaysAutoResize)) {
        int percent = mouse_controls.sensitivity();
        if (ImGui::SliderInt("Aim sensitivity", &percent, mk::min_sensitivity, mk::max_sensitivity, "%d%%"))
            mouse_controls.set_sensitivity(percent);
        ImGui::SetItemDefaultFocus();
        if (mouse_controls.save_failed())
            ImGui::TextUnformatted("Sensitivity could not be saved.");
        if (ImGui::Button("Resume"))
            open = false;
    }
    ImGui::End();
    if (!open)
        mouse_controls.close_settings();
}
extern "C" GCNLLR_EXPORT const GcnllrNativeGxCheckpointApi* gcnllr_native_gx_get_checkpoint_api(uint32_t abi) {
#if !GCNLLR_NATIVE_DRAW_SINK
    if(abi==GCNLLR_NATIVE_GX_CHECKPOINT_ABI && checkpoint_supported())return &checkpoint_api;
#else
    (void)abi;
#endif
    return nullptr;
}
extern "C" bool gcnllr_gx_rollback_copies;
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_request_rollback(uint32_t abi) {
#if GCNLLR_RETAIL_PIPELINE
    // Before start only: the EFB and raster depth attachments are created
    // with copy usage for this renderer session onwards.
    if(abi!=GCNLLR_NATIVE_GX_ROLLBACK_ABI || initialized || retained_host)return 0;
    gcnllr_gx_rollback_copies=true;
    return 1;
#else
    (void)abi;
    return 0;
#endif
}
extern "C" GCNLLR_EXPORT const GcnllrNativeGxRollbackApi* gcnllr_native_gx_get_rollback_api(uint32_t abi) {
#if GCNLLR_RETAIL_PIPELINE
    if(abi==GCNLLR_NATIVE_GX_ROLLBACK_ABI && retail_rollback_supported())return &rollback_api;
#else
    (void)abi;
#endif
    return nullptr;
}
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_gamecube_input(uint32_t abi, GcnllrGameCubeInput* output) {
    if (abi != GCNLLR_GAMECUBE_INPUT_ABI || !output || !gamecube_pads.enabled())
        return 0;
    *output = gamecube_pads.input();
    return 1;
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_keyboard_mouse(uint32_t port, uint32_t consume,
                                                           GcnllrKeyboardMouseInput* output) {
    const int keyboard_port = gamecube_pads.keyboard_port();
    return output && keyboard_port >= 0 && port == static_cast<uint32_t>(keyboard_port) &&
        mouse_controls.read(consume, *output);
}
extern "C" GCNLLR_EXPORT void gcnllr_native_gx_scanout_view(uint32_t x,uint32_t y,uint32_t columns,uint32_t rows,
                                                           uint32_t aspect_width,uint32_t aspect_height,
                                                           uint32_t trim_lines) {
    gcnllr::gpu_bridge::set_scanout_view(x,y,columns,rows,aspect_width,aspect_height,trim_lines);
}

extern "C" GCNLLR_EXPORT void gcnllr_native_gx_artwork_bounds(float fraction) {
    gcnllr::gpu_bridge::set_artwork_bounds(fraction);
}

extern "C" GCNLLR_EXPORT void gcnllr_native_gx_interpolation_views(uint32_t columns,uint32_t rows,uint32_t views) {
    gcnllr::gpu_bridge::set_interpolation_views(columns,rows,views);
}

extern "C" GCNLLR_EXPORT void gcnllr_native_gx_scanout_timing(uint64_t native_ns) {
    gcnllr::gpu_bridge::set_scanout_timing(native_ns);
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_overlay_layout(uint32_t columns,uint32_t rows,uint32_t tiles,
                                                            uint32_t width,uint32_t height,float aspect) {
#if GCNLLR_RETAIL_PIPELINE
    if(!retail_active || !frontend)return 0;
    if(tiles && (!columns || columns>2 || rows!=2 || !width || !height || width>640 || height>480))return 0;
    if(!flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_overlay(columns,rows,tiles,width,height,aspect);
    return 1;
#else
    (void)columns;(void)rows;(void)tiles;(void)width;(void)height;
    return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_overlay_split(float split,float shift) {
#if GCNLLR_RETAIL_PIPELINE
    if(!retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_overlay_split(split,shift);
    return 1;
#else
    (void)split;(void)shift;
    return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_view_framing(float scale,float anchor_x,float anchor_y) {
#if GCNLLR_RETAIL_PIPELINE
    if(!retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_view_framing(scale,anchor_x,anchor_y);
    return 1;
#else
    (void)scale;(void)anchor_x;(void)anchor_y;
    return 0;
#endif
}

// Host words per request: packed XY, Z24, opaque key. Publish only a
// complete earlier batch. The recording thread never waits on a GPU map.
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_depth_points(uint32_t* records,uint32_t count,
        uint32_t capacity,uint32_t* completed,uint32_t* pending) {
    if(!initialized || failed.load() || !records || !completed || !pending || count>capacity)return 0;
    try {
        *completed=0;
        PointBatch next;
        if(count) {
            if(fifo_worker)fifo_worker->wait(false);
            std::unique_lock recording(recording_mutex,std::defer_lock);
            if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
            if(!flush_commands())return 0;
            flush_geometry();
            next.records.assign(records,records+count*3);
            std::vector<uint32_t> xy(count);
            for(uint32_t i=0;i<count;++i)xy[i]=records[i*3];
            next.ticket=gcnllr::gpu_bridge::queue_depth_points(std::move(xy));
        }
        // A late frame can leave several complete batches ready together.
        // Retire in order to the latest complete result, never mix keys
        // or carry a permanent extra frame of lag after one slow submit.
        while(!depth_batches.empty() && aurora::gfx::async_readback_ready(depth_batches.front().ticket)) {
            auto& batch=depth_batches.front();
            const auto bytes=aurora::gfx::take_async_readback(batch.ticket);
            if(batch.records.size()>capacity*3 || bytes.size()!=batch.records.size()/3*4)
                throw std::runtime_error("Invalid depth point result");
            std::copy(batch.records.begin(),batch.records.end(),records);
            *completed=uint32_t(batch.records.size()/3);
            for(uint32_t i=0;i<*completed;++i)std::memcpy(records+3*i+1,bytes.data()+i*4,4);
            depth_batches.pop_front();
        }
        *pending=uint32_t(depth_batches.size());
        if(next.ticket)depth_batches.push_back(std::move(next));
        if(depth_batches.size()>16)throw std::runtime_error("Deferred depth queue stopped retiring");
        return 1;
    } catch(const std::exception& e) {fail(e.what());return 0;}
}

extern "C" void gcnllr_aurora_retail_corner_frame(float);
extern "C" GCNLLR_EXPORT int gc_wii_native_gx_hud_anchors(const GcWiiHudPane* panes,uint32_t count) {
#if GCNLLR_RETAIL_PIPELINE
    if(count>std::size(hud_panes) || (count && !panes))return 0;
    for(uint32_t i=0;i<count;++i) {
        const auto& p=panes[i];
        if(!p.width || !p.height || !(p.left<p.right && p.bottom<p.top) ||
           (p.left<0.f && p.right>0.f))return 0;
    }
    if(!retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    if(count)std::copy_n(panes,count,hud_panes);
    hud_count=count;
    return 1;
#else
    (void)panes;(void)count;return 0;
#endif
}
extern "C" GCNLLR_EXPORT int gc_wii_native_gx_center_layout(int center,uint32_t vertices,float span) {
#if GCNLLR_RETAIL_PIPELINE
    if(!retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_center_layout(center!=0,vertices,span);
    return 1;
#else
    (void)center;(void)vertices;(void)span;return 0;
#endif
}
extern "C" GCNLLR_EXPORT int gc_wii_native_gx_corner_frame(float scale) {
#if GCNLLR_RETAIL_PIPELINE
    if(!(scale>0.f && scale<=1.f) || !retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_corner_frame(scale);
    return 1;
#else
    (void)scale;return 0;
#endif
}
extern "C" GCNLLR_EXPORT int gc_wii_native_gx_frame_projection(float x,float y) {
#if GCNLLR_RETAIL_PIPELINE
    if(!std::isfinite(x) || !std::isfinite(y) || x<=0.f || y<=0.f ||
       !retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_frame_projection(x,y);
    return 1;
#else
    (void)x;(void)y;return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gc_wii_native_gx_fit(float x,float y) {
#if GCNLLR_RETAIL_PIPELINE
    if(!(x>0 && x<=1 && y>0 && y<=1) || !retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_fit(x,y);
    return 1;
#else
    (void)x;(void)y;return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_ui_transform(float sx,float sy,float ax,float ay) {
#if GCNLLR_RETAIL_PIPELINE
    if(!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(ax) || !std::isfinite(ay) || sx<=0.f || sy<=0.f ||
       !retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    gcnllr_aurora_retail_ui_transform(sx,sy,ax,ay);
    return 1;
#else
    (void)sx;(void)sy;(void)ax;(void)ay;return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_copy_view(float ax,float bx) {
#if GCNLLR_RETAIL_PIPELINE
    if(!std::isfinite(ax) || !std::isfinite(bx) || ax<=0.f || !retail_active || !frontend || !flush_commands())return 0;
    flush_geometry();
    copy_view_ax=ax;copy_view_bx=bx;
    return 1;
#else
    (void)ax;(void)bx;return 0;
#endif
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_output_size(uint32_t* width,uint32_t* height) {
    int w=0,h=0;
    if(!initialized || !width || !height ||
       !SDL_GetWindowSizeInPixels(aurora::window::get_sdl_window(),&w,&h) || w<=0 || h<=0)
        return 0;
    const auto viewport=aurora::webgpu::calculate_present_viewport(w,h,w,h);
    *width=uint32_t(viewport.width);
    *height=uint32_t(viewport.height);
    return *width && *height;
}
/* Information only: the GPU and driver that produced GPU-owned guest bytes
 * (EFB readbacks, display copies). Session recordings note it; a replay on a
 * different adapter warns instead of refusing. One line, no newline. Reads the
 * identity settled at start, so any thread may call it. */
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_adapter_identity(char* out,uint32_t size) {
    if(!out || !size)return 0;
    out[0]='\0';
    std::lock_guard lock(render_identity_mutex);
    if(render_adapter.empty())return 0;
    std::snprintf(out,size,"%s",render_adapter.c_str());
    return 1;
}
/* Host render profile (native_render_path.h): capabilities and settings that
 * decide which path can draw a material or what a GPU copy produces. */
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_render_profile(GcnllrNativeGxRenderProfile* out) {
    if(!out)return 0;
    std::lock_guard lock(render_identity_mutex);
    *out=render_profile;
    if(!render_profile.abi)return 0;
    out->internal_scale=internal_scale;
    return 1;
}
/* Session renderer path (native_render_path.h, render_path.hpp). Completes
 * the FIFO commands submitted so far, so the change lands at this guest
 * command-stream position, then publishes; on return no call to the previous
 * hook is running or will run. */
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_set_render_path(const GcnllrRenderPathHook* hook) {
    if(gcnllr::render_path::Slot::reentrant() || (hook && !gcnllr::render_path::Slot::valid(*hook)))return -1;
    if(initialized && !failed.load())(void)drain();
    if(!gcnllr::render_path::slot.publish(hook))return -1;
    return render_path_mode();
}
/* Every pipeline compiled now: the session's usable start set. Returns the
 * total; writes min(total, capacity) identities. */
extern "C" GCNLLR_EXPORT uint32_t gcnllr_native_gx_ready_pipelines(uint64_t* out,uint32_t capacity) {
    const auto refs=gcnllr::render_path::ready_pipelines();
    for(uint32_t i=0;out && i<capacity && i<refs.size();i++)out[i]=refs[i];
    return uint32_t(refs.size());
}
extern "C" GCNLLR_EXPORT int gcnllr_native_gx_resize_window(uint32_t width,uint32_t height) {
    auto* window=initialized ? aurora::window::get_sdl_window():nullptr;
    return window && width>=64 && height>=64 && width<=16384 && height<=16384 &&
        SDL_SetWindowSize(window,int(width),int(height));
}

namespace aurora::gfx::efb_readback { bool request_surface() noexcept; }

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_request_present(void) {
    return initialized && aurora::gfx::efb_readback::request_surface();
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_take_present(const uint8_t** rgba,uint32_t* w,uint32_t* h) {
    return initialized && aurora_take_framebuffer_readback(rgba,w,h);
}

extern "C" GCNLLR_EXPORT int gcnllr_native_gx_fullscreen(int enabled) {
    auto* window=initialized ? aurora::window::get_sdl_window():nullptr;
    return window && SDL_SetWindowFullscreen(window,enabled!=0);
}
namespace {
int native_idle_dimming(uint32_t enabled) {
    if(!initialized || failed.load() || enabled>1)return 0;
    gcnllr::gpu_bridge::set_idle_dimming(enabled!=0);return 1;
}
const GcWiiNativeVideoApi native_video_api={GC_WII_NATIVE_VIDEO_ABI,native_idle_dimming};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeVideoApi* gc_wii_native_video_get_api(uint32_t abi) {
    return GCNLLR_NATIVE_TYPED_OUTPUT && abi==GC_WII_NATIVE_VIDEO_ABI?&native_video_api:nullptr;
}
namespace {
int resolution_set(uint32_t scale) {
    if(!initialized || failed.load() || !frame_open || scale<1 || scale>16)return 0;
    if(scale==internal_scale)return 1;
    if(fifo_worker)return 0;
    try {
        if(!drain() || !gcnllr::gpu_bridge::set_internal_scale(scale))return 0;
        ++efb_generation;internal_scale=scale;return 1;
    }catch(const std::exception& e){fail(e.what());return 0;}
}
int resolution_size(uint32_t* width,uint32_t* height) {
    return initialized && !failed.load() && gcnllr::gpu_bridge::raster_size(width,height);
}
const GcWiiNativeResolutionApi resolution_api={GC_WII_NATIVE_RESOLUTION_ABI,resolution_set,resolution_size};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeResolutionApi* gc_wii_native_resolution_get_api(uint32_t abi) {
    return GCNLLR_NATIVE_TYPED_OUTPUT && abi==GC_WII_NATIVE_RESOLUTION_ABI?&resolution_api:nullptr;
}
namespace {
int presentation_frame(uint32_t address,const GcWiiNativePresentationFrame* frame) {
    if(!initialized || failed.load())return 0;
    try{return gcnllr::gpu_bridge::set_presentation_frame(address,frame);}catch(const std::exception& e){fail(e.what());return 0;}
}
int presentation_filtered_frame(uint32_t address,const GcWiiNativePresentationFrame* frame,uint32_t tint) {
    if(!initialized || failed.load())return 0;
    try{return gcnllr::gpu_bridge::set_filtered_presentation_frame(address,frame,tint);}catch(const std::exception& e){fail(e.what());return 0;}
}
int presentation_source(uint32_t address) {
    if(!initialized || failed.load())return 0;
    gcnllr::gpu_bridge::select_presentation_source(address);return 1;
}
int presentation_window(uint32_t* width,uint32_t* height) {
    if(!initialized || !width || !height)return 0;
    int w=0,h=0;auto* window=aurora::window::get_sdl_window();
    if(!window || !SDL_GetWindowSizeInPixels(window,&w,&h) || w<=0 || h<=0)return 0;
    *width=uint32_t(w);*height=uint32_t(h);return 1;
}
int presentation_read(uint8_t* output,uint32_t capacity,uint32_t* width,uint32_t* height) {
    if(!initialized || failed.load())return 0;
    try{return gcnllr::gpu_bridge::read_presentation(output,capacity,width,height);}catch(const std::exception& e){fail(e.what());return 0;}
}
int presentation_resize(uint32_t width,uint32_t height) {
    if(!initialized || width<160 || height<120 || width>8192 || height>8192)return 0;
    auto* window=aurora::window::get_sdl_window();
    return window && SDL_SetWindowSize(window,int(width),int(height));
}
const GcWiiNativePresentationApi presentation_api={GC_WII_NATIVE_PRESENTATION_ABI,
    presentation_frame,presentation_source,presentation_window,presentation_resize,presentation_read,presentation_filtered_frame};
const GcWiiNativePresentationApi legacy_presentation_api={1,
    presentation_frame,presentation_source,presentation_window,presentation_resize,presentation_read,nullptr};
}
extern "C" GCNLLR_EXPORT const GcWiiNativePresentationApi* gc_wii_native_presentation_get_api(uint32_t abi) {
    if (!GCNLLR_NATIVE_TYPED_OUTPUT) return nullptr;
    return abi==GC_WII_NATIVE_PRESENTATION_ABI?&presentation_api:abi==1?&legacy_presentation_api:nullptr;
}

namespace {
uint64_t create_native_mesh(const GcWiiNativeMesh* mesh) {
    if (!initialized || failed.load() || fifo_worker || !mesh) {
        native_scene.rejected(); return 0;
    }
    try { return native_scene.create_mesh(*mesh); }
    catch (const std::exception& e) { fail(e.what()); return 0; }
}
int destroy_native_mesh(uint64_t mesh) { return native_scene.destroy_mesh(mesh); }
bool native_scene_ready() {
    if (!initialized || !frame_open || failed.load() || fifo_worker ||
        !frontend || frontend->pending_fifo_size()) {
        std::fprintf(stderr,"[native-scene-boundary] initialized=%u frame=%u failed=%u worker=%u frontend=%u pending=%zu\n",
            unsigned(initialized),unsigned(frame_open),unsigned(failed.load()),unsigned(bool(fifo_worker)),
            unsigned(bool(frontend)),frontend?size_t(frontend->pending_fifo_size()):size_t(0));
        native_scene.rejected(); return false;
    }
    return true;
}
int submit_native_scene(gxruntime::gxcore::DrawPlan* plan) {
        if (!plan) return 0;
        const auto image=[](uint32_t address,uint32_t bytes,const void*& data,uint32_t& available,DolGuestResourceKind kind) {
            DolGuestResolvedRange range{};
            if(!resolve(nullptr,address,bytes,DOL_GUEST_ADDRESS_AUTO,kind,&range)){std::fprintf(stderr,"[native-scene-rejected] Unreadable resource address=%08x size=%u\n",address,bytes);return false;}
            data=range.data;available=range.available;return true;
        };
        if (plan->has_texture) {
            if(plan->texmap_mask) {
                for(unsigned i=0;i<8;++i)if(plan->texmap_mask&(1u<<i)) {
                    auto& t=plan->textures[i];
                    if(!t.valid || !image(t.address,t.size,t.data,t.available,DOL_GUEST_RESOURCE_TEXTURE) ||
                       (t.has_tlut && (t.tlut_entries>16384 || t.tlut_format>2 ||
                        !image(t.tlut_address,t.tlut_entries*2,t.tlut_data,t.tlut_available,DOL_GUEST_RESOURCE_TLUT)))) {
                        native_scene.rejected();return 0;
                    }
                }
            } else {
                if(!image(plan->tex_address,plan->tex_size,plan->tex_data,plan->tex_available,DOL_GUEST_RESOURCE_TEXTURE) ||
                   (plan->has_tlut && (plan->tlut_entries>16384 || plan->tlut_format>2 ||
                    !image(plan->tlut_address,plan->tlut_entries*2,plan->tlut_data,plan->tlut_available,DOL_GUEST_RESOURCE_TLUT)))) {
                    native_scene.rejected();return 0;
                }
            }
        }
        // Direct typed submission. No command construction, FIFO append,
        // register decoding or original guest renderer executes here.
        if (!aurora::gfx::gxcore::submit_draw_plan(*plan)) {
            native_scene.rejected(); fail("Native scene draw submission failed"); return 0;
        }
        native_scene.submitted(); ++state.draws; ++efb_generation;
        return 1;
}
int draw_native_mesh(const GcWiiNativeDraw* job) {
    if(!job){native_scene.rejected();return 0;}
    if(!native_scene_ready())return 0;
    try {return submit_native_scene(native_scene.prepare(*job));}
    catch (const std::exception& e) { fail(e.what()); return 0; }
}
int draw_native_gui(const GcWiiNativeGuiDraw* job) {
    if(!job){native_scene.rejected();return 0;}
    if(!native_scene_ready())return 0;
    try {return submit_native_scene(gcnllr::prepare_gui(native_scene,*job));}
    catch (const std::exception& e) { fail(e.what()); return 0; }
}
int draw_native_gui_layers(const GcWiiNativeGuiLayersDraw* job) {
    if(!job){native_scene.rejected();return 0;}
    if(!native_scene_ready())return 0;
    try {return submit_native_scene(gcnllr::prepare_gui_layers(native_scene,*job));}
    catch(const std::exception& e){fail(e.what());return 0;}
}
int draw_native_gui_mask(const GcWiiNativeGuiMaskDraw* job) {
    if(!job){native_scene.rejected();return 0;}
    if(!native_scene_ready())return 0;
    try{return submit_native_scene(gcnllr::prepare_gui_mask(native_scene,*job));}
    catch(const std::exception& e){fail(e.what());return 0;}
}
void native_scene_status(GcWiiNativeRenderStatus* output) {
    if (output) *output=native_scene.status();
}
const GcWiiNativeRenderApi native_scene_api={GC_WII_NATIVE_RENDER_ABI,
    create_native_mesh,destroy_native_mesh,draw_native_mesh,native_scene_status};
const GcWiiNativeGuiApi native_gui_api={GC_WII_NATIVE_GUI_ABI,draw_native_gui};
const GcWiiNativeGuiLayersApi native_gui_layers_api={GC_WII_NATIVE_GUI_LAYERS_ABI,draw_native_gui_layers};
const GcWiiNativeGuiMaskApi native_gui_mask_api={GC_WII_NATIVE_GUI_MASK_ABI,draw_native_gui_mask};
template<class Input> int draw_gui_effect(const Input* input,gxruntime::gxcore::DrawPlan* (*prepare)(gcnllr::NativeScene&,const Input&)) {
    if(!input){native_scene.rejected();return 0;}if(!native_scene_ready())return 0;
    try{return submit_native_scene(prepare(native_scene,*input));}catch(const std::exception& e){fail(e.what());return 0;}
}
int draw_gui_cutout(const GcWiiNativeGuiCutoutDraw* input){return draw_gui_effect(input,gcnllr::prepare_gui_cutout);}
int draw_gui_add(const GcWiiNativeGuiAddDraw* input){return draw_gui_effect(input,gcnllr::prepare_gui_add);}
int draw_gui_product(const GcWiiNativeGuiProductDraw* input){return draw_gui_effect(input,gcnllr::prepare_gui_product);}
int draw_gui_program(const GcWiiNativeGuiProgramDraw* input){return draw_gui_effect(input,gcnllr::prepare_gui_program);}
uint64_t create_gui_mesh(const GcWiiNativeGuiMesh* input) {
    if(!initialized || failed.load() || fifo_worker || !input){native_scene.rejected();return 0;}
    try{return native_scene.create_mesh(input->mesh,input->extra_uv,input->extra_uv_count);}catch(const std::exception& e){fail(e.what());return 0;}
}
const GcWiiNativeGuiEffectsApi native_gui_effects_api={GC_WII_NATIVE_GUI_EFFECTS_ABI,create_gui_mesh,draw_gui_cutout,draw_gui_add,draw_gui_product};
const GcWiiNativeGuiProgramApi native_gui_program_api={GC_WII_NATIVE_GUI_PROGRAM_ABI,create_gui_mesh,draw_gui_program};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeRenderApi* gc_wii_native_render_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_RENDER_ABI && !GCNLLR_GX_FIFO_WORKER ? &native_scene_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeGuiApi* gc_wii_native_gui_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_GUI_ABI && !GCNLLR_GX_FIFO_WORKER ? &native_gui_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeGuiLayersApi* gc_wii_native_gui_layers_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_GUI_LAYERS_ABI && !GCNLLR_GX_FIFO_WORKER?&native_gui_layers_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeGuiMaskApi* gc_wii_native_gui_mask_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_GUI_MASK_ABI && !GCNLLR_GX_FIFO_WORKER?&native_gui_mask_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeGuiEffectsApi* gc_wii_native_gui_effects_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_GUI_EFFECTS_ABI && !GCNLLR_GX_FIFO_WORKER?&native_gui_effects_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeGuiProgramApi* gc_wii_native_gui_program_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_GUI_PROGRAM_ABI && !GCNLLR_GX_FIFO_WORKER?&native_gui_program_api:nullptr;
}

namespace {
int reject_native_frame(const char* error) {
    ++native_frame_state.rejected;
    std::snprintf(native_frame_state.error,sizeof(native_frame_state.error),"%s",error);return 0;
}
bool native_frame_ready() {
    if(!initialized || !frame_open || failed.load() || fifo_worker || !frontend || frontend->pending_fifo_size()) {
        reject_native_frame("Native frame requires an open frame and drained machine ingress");return false;
    }
    return true;
}
bool native_clear_value(const GcWiiNativeClear& value) {
    return value.red<=255 && value.green<=255 && value.blue<=255 && value.alpha<=255 &&
        value.depth<=0xffffff && !(value.flags&~7u);
}
bool native_frame_rect(uint32_t x,uint32_t y,uint32_t width,uint32_t height) {
    return x<gcnllr::efb_width && y<gcnllr::efb_height && width && height &&
        width<=gcnllr::efb_width-x && height<=gcnllr::efb_height-y;
}
gxruntime::gxcore::EfbCopyCommand native_clear_command(const GcWiiNativeClear& value) {
    return {.src_x=value.x,.src_y=value.y,.width=value.width,.height=value.height,.clear=true,
        .clear_r=value.red,.clear_g=value.green,.clear_b=value.blue,.clear_a=value.alpha,.clear_z=value.depth,
        .color_update=bool(value.flags&GC_WII_NATIVE_CLEAR_COLOR),
        .alpha_update=bool(value.flags&GC_WII_NATIVE_CLEAR_ALPHA),
        .depth_update=bool(value.flags&GC_WII_NATIVE_CLEAR_DEPTH)};
}
int native_frame_clear(const GcWiiNativeClear* value) {
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
    if(!native_frame_ready())return 0;
    if(!value || !native_clear_value(*value) || !native_frame_rect(value->x,value->y,value->width,value->height))
        return reject_native_frame("Unsupported native EFB clear rectangle/value/masks");
    try {
        flush_geometry();flush_display_copies();
        gcnllr::gpu_bridge::record_efb_clear(native_clear_command(*value));
        if(value->flags)++efb_generation;
        ++native_frame_state.clears;return 1;
    } catch(const std::exception& e){reject_native_frame(e.what());fail(e.what());return 0;}
}
int native_frame_display_copy(const GcWiiNativeDisplayCopy* value) {
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
    if(!native_frame_ready())return 0;
    if(!value || !native_frame_rect(value->x,value->y,value->width,value->height) ||
        ((value->x|value->width)&1u) || !value->scale_y || value->scale_y>65535 || value->invert_y_scale>1 ||
        value->gamma || (value->flags&~7u) || value->stride!=value->width*2 ||
        ((value->destination|value->stride)&31u) || !native_clear_value(value->clear_value))
        return reject_native_frame("Unsupported native YUY2 display-copy descriptor");
    for(auto tap:value->filter)if(tap>63)return reject_native_frame("Native display filter tap exceeds six bits");
    if(!gcnllr::gpu_bridge::presentation_matches_copy(value->destination))
        return reject_native_frame("Presentation does not name this display copy");
    const float scale=value->invert_y_scale?256.f/float(value->scale_y):float(value->scale_y)/256.f;
    const auto rows=uint32_t(float(value->height)*scale);
    GcnllrNativeGxMemory memory{};
    if(!rows || rows>576 || !gcnllr::gx_memory(config,value->destination,value->stride*rows,memory))
        return reject_native_frame("Native display-copy destination is outside its coherent memory bank");
    auto command=native_clear_command(value->clear_value);
    command.dest_address=memory.physical_address;command.format=0xf;
    command.src_x=value->x;command.src_y=value->y;command.width=command.destination_width=value->width;
    command.height=command.destination_height=value->height;command.clear=bool(value->flags&GC_WII_NATIVE_COPY_CLEAR);
    const auto* taps=value->filter;
    const gcnllr::gpu_bridge::DisplayCopyFilter filter{
        taps[0]|(taps[1]<<6)|(taps[2]<<12)|(taps[3]<<18),taps[4]|(taps[5]<<6)|(taps[6]<<12),
        bool(value->flags&GC_WII_NATIVE_COPY_CLAMP_TOP),bool(value->flags&GC_WII_NATIVE_COPY_CLAMP_BOTTOM)};
    try {
        flush_geometry();
        display_readback(command,memory.physical_address,value->stride,scale,filter);
        if(command.clear)++efb_generation;
        flush_display_copies();++native_frame_state.display_copies;return 1;
    } catch(const std::exception& e){reject_native_frame(e.what());fail(e.what());return 0;}
}
int native_frame_complete(uint32_t events,uint32_t token) {
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
    if(!native_frame_ready())return 0;
    if((events&~7u) || (events&6u)==6u || token>65535u)
        return reject_native_frame("Unsupported native completion event/token");
    try {
        flush_geometry();flush_display_copies();
        gcnllr::gpu_bridge::complete_frame(!GCNLLR_OWNED_COMPLETION);
        if(events&GC_WII_NATIVE_COMPLETE_TOKEN)ordered_bp_effect(0x47,token);
        if(events&GC_WII_NATIVE_COMPLETE_TOKEN_INTERRUPT)ordered_bp_effect(0x48,token);
        if(events&GC_WII_NATIVE_COMPLETE_DRAW_DONE)ordered_bp_effect(0x45,2);
        retire_streams(true);++native_frame_state.completions;return 1;
    } catch(const std::exception& e){reject_native_frame(e.what());fail(e.what());return 0;}
}
int native_capture_texture(const GcWiiNativeTextureCopy* value) {
    std::unique_lock recording(recording_mutex,std::defer_lock);
    if(GCNLLR_GX_COOPERATIVE_VI)recording.lock();
    if(!native_frame_ready())return 0;
    if(!value || !native_frame_rect(value->x,value->y,value->width,value->height) ||
       value->format>6 || (value->destination&31u))
        return reject_native_frame("Unsupported native color texture capture");
    const auto tile=gcnllr::native_copy_layout(value->format);
    const uint32_t stride=((value->width+tile.width-1)/tile.width)*tile.bytes;
    const uint32_t size=stride*((value->height+tile.height-1)/tile.height);
    GcnllrNativeGxMemory memory{};
    if(!gcnllr::gx_memory(config,value->destination,size,memory))
        return reject_native_frame("Native texture capture crosses its coherent memory bank");
    const gxruntime::gxcore::EfbCopyCommand command{
        .dest_address=memory.physical_address,.byte_size=size,.format=value->format,
        .src_x=value->x,.src_y=value->y,.width=value->width,.height=value->height,
        .destination_width=value->width,.destination_height=value->height};
    try {
        flush_geometry();texture_copy(command,stride);return 1;
    } catch(const std::exception& e){reject_native_frame(e.what());fail(e.what());return 0;}
}
void native_frame_status(GcWiiNativeFrameStatus* value){if(value)*value=native_frame_state;}
const GcWiiNativeFrameApi native_frame_api={GC_WII_NATIVE_FRAME_ABI,native_frame_clear,native_frame_display_copy,
    native_frame_complete,native_frame_status};
const GcWiiNativeCaptureApi native_capture_api={GC_WII_NATIVE_CAPTURE_ABI,native_capture_texture};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeFrameApi* gc_wii_native_frame_get_api(uint32_t abi) {
    return GCNLLR_NATIVE_TYPED_OUTPUT && abi==GC_WII_NATIVE_FRAME_ABI && !GCNLLR_GX_FIFO_WORKER?&native_frame_api:nullptr;
}
extern "C" GCNLLR_EXPORT const GcWiiNativeCaptureApi* gc_wii_native_capture_get_api(uint32_t abi) {
    return GCNLLR_NATIVE_TYPED_OUTPUT && abi==GC_WII_NATIVE_CAPTURE_ABI && !GCNLLR_GX_FIFO_WORKER?&native_capture_api:nullptr;
}

namespace {
int native_output_submit() {
    // This extension deliberately retains the serial machine-owner profile.
    // Only immutable GPU resources are deferred, never guest-memory stores.
    if(!config.own_copy || !config.pending_read || !config.prepare_read ||
       GCNLLR_GX_FIFO_WORKER || GCNLLR_ASYNC_COPIES || GCNLLR_COMPOSED_SCANOUT ||
       GCNLLR_GX_COOPERATIVE_VI || GCNLLR_RESIDENT_XFB)
        return reject_native_frame("Native output requires guarded serial ownership");
    if(!native_frame_ready())return 0;
    try {
        flush_geometry();flush_display_copies();
        gcnllr::gpu_bridge::complete_frame(false);
        ++native_frame_state.completions;return 1;
    } catch(const std::exception& e){reject_native_frame(e.what());fail(e.what());return 0;}
}
const GcWiiNativeOutputApi native_output_api={GC_WII_NATIVE_OUTPUT_ABI,native_output_submit};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeOutputApi* gc_wii_native_output_get_api(uint32_t abi) {
    return GCNLLR_NATIVE_TYPED_OUTPUT && abi==GC_WII_NATIVE_OUTPUT_ABI && !GCNLLR_GX_FIFO_WORKER && !GCNLLR_ASYNC_COPIES &&
        !GCNLLR_COMPOSED_SCANOUT && !GCNLLR_GX_COOPERATIVE_VI && !GCNLLR_RESIDENT_XFB?&native_output_api:nullptr;
}

#if GC_WII_NATIVE_J3D
namespace {
std::span<const uint8_t> native_j3d_resolve(void*,uint32_t address,size_t length) {
    if(length>UINT32_MAX)return {};
    DolGuestResolvedRange range{};
    if(!resolve(nullptr,address,uint32_t(length),DOL_GUEST_ADDRESS_AUTO,DOL_GUEST_RESOURCE_TEXTURE,&range) || range.available<length)return {};
    return {static_cast<const uint8_t*>(range.data),length};
}
uint64_t create_native_j3d(uint32_t address) {
    if(!initialized || failed.load() || fifo_worker){native_j3d.rejected("Native J3D service is unavailable");return 0;}
    try {
        auto header=native_j3d_resolve(nullptr,address,32);
        if(header.empty())throw std::runtime_error("Native J3D resource header is unreadable");
        const auto size=uint32_t(header[8])<<24|uint32_t(header[9])<<16|uint32_t(header[10])<<8|header[11];
        if(size<32 || size>64u*1024u*1024u)throw std::runtime_error("Native J3D resource size is invalid");
        auto bytes=native_j3d_resolve(nullptr,address,size);
        if(bytes.empty())throw std::runtime_error("Native J3D resource is incomplete");
        return native_j3d.create(bytes,{address,nullptr,native_j3d_resolve});
    }catch(const std::exception& e){native_j3d.rejected(e.what());return 0;}
}
int destroy_native_j3d(uint64_t handle){return native_j3d.destroy(handle);}
int draw_native_j3d(const GcWiiJ3DDraw* input) {
    if(!initialized || !frame_open || failed.load() || fifo_worker || !input || !frontend || frontend->pending_fifo_size()) {
        char reason[192];
        std::snprintf(reason,sizeof(reason),"Native J3D boundary unavailable: initialized=%u frame=%u failed=%u worker=%u input=%u frontend=%u pending=%zu",
            unsigned(initialized),unsigned(frame_open),unsigned(failed.load()),unsigned(bool(fifo_worker)),unsigned(input!=nullptr),unsigned(bool(frontend)),
            frontend?size_t(frontend->pending_fifo_size()):size_t(0));
        native_j3d.rejected(reason);return 0;
    }
    try {
        auto* prepared=native_j3d.prepare(*input);
        auto image=[&](uint32_t& address,uint32_t size,const void*& data,uint32_t& available,DolGuestResourceKind kind) {
            GcnllrNativeGxMemory range{};
            if(!gcnllr::gx_memory(config,address,size,range) || range.available<size ||
               (kind==DOL_GUEST_RESOURCE_TLUT && !observe_pending_memory(range.physical_address,size)))
                throw std::runtime_error("Native J3D texture memory is unreadable");
            address=range.physical_address;data=range.bytes;available=range.available;
        };
        // Texture memory may be rewritten by the CPU or owned by an earlier
        // GPU copy. Use the consumer's coherent physical identity and current
        // bytes; a one-time model import must not freeze animated image data.
        auto& material=prepared->draw.material;
        for(unsigned t=0;t<8;++t)if(material.texture_mask&(1u<<t)) {
            auto& texture=material.textures[t];image(texture.address,texture.size,texture.data,texture.available,DOL_GUEST_RESOURCE_TEXTURE);
            if(texture.has_tlut)image(texture.tlut_address,texture.tlut_entries*2,texture.tlut_data,texture.tlut_available,DOL_GUEST_RESOURCE_TLUT);
        }
        for(const auto& mesh:prepared->meshes) {
            if(!aurora::gfx::gxcore::submit_resident_draw(mesh,prepared->draw))throw std::runtime_error("Native resident J3D GPU submission failed");
            ++state.draws;++efb_generation;native_j3d.submitted();
        }
        return 1;
    }catch(const std::exception& e){native_j3d.rejected(e.what());return 0;}
}
void native_j3d_status(GcWiiJ3DStatus* output){if(output)*output=native_j3d.status();}
const GcWiiNativeJ3DApi native_j3d_api={GC_WII_NATIVE_J3D_ABI,create_native_j3d,destroy_native_j3d,draw_native_j3d,native_j3d_status};
}
extern "C" GCNLLR_EXPORT const GcWiiNativeJ3DApi* gc_wii_native_j3d_get_api(uint32_t abi) {
    return abi==GC_WII_NATIVE_J3D_ABI?&native_j3d_api:nullptr;
}
#endif
