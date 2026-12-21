// SPDX-License-Identifier: GPL-3.0-or-later
// Ordered depth readback, adapted from pinned RecompCore/Aurora depth_peek.cpp.
// Aurora portions: Copyright (c) 2022 Luke Street, MIT. The original notice
// and permission text are retained in third_party/aurora/LICENSE.
// This uses the same GX Z24 conversion but waits for the requested GPU work,
// rather than consuming an optional, wall-clock-throttled previous snapshot.
#include "gpu_bridge.hpp"
#include "efb_geometry.hpp"
#include "async_readback.hpp"
#include "hitch_sink.hpp"
#include "gfx/common.hpp"
#include "gfx/render_worker.hpp"
#include "gx/gx.hpp"
#include "webgpu/gpu.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

namespace gcnllr::gpu_bridge {
namespace gpu=aurora::webgpu;
namespace worker=aurora::gfx::render_worker;
namespace {
std::array<wgpu::ComputePipeline,2> pipelines;
wgpu::Buffer storage,readback;
uint64_t capacity{};
#if !GCNLLR_NATIVE_DRAW_SINK
wgpu::RenderPipeline restore_pipeline;
#endif
}
namespace {
std::array<wgpu::ComputePipeline,2> point_pipelines;
wgpu::Buffer encode_depth_points(wgpu::CommandEncoder& encoder,const wgpu::TextureView& view,
                                 const std::vector<uint32_t>& points,bool msaa) {
    auto& pipeline=point_pipelines[msaa];
    if(!pipeline) {
        std::string code="@group(0) @binding(0) var src: ";
        code+=msaa ? "texture_depth_multisampled_2d;" : "texture_depth_2d;";
        code+=R"(
@group(0) @binding(1) var<storage,read_write> points: array<u32>;
@compute @workgroup_size(32) fn main(@builtin(global_invocation_id) id: vec3u) {
    if(id.x>=arrayLength(&points)){return;}
    let xy=points[id.x];
    let sampleZ=textureLoad(src,vec2i(i32(xy>>16u),i32(xy&65535u)),0);
)";
        code+=aurora::gx::UseReversedZ ? "let z=1.0-sampleZ;" : "let z=sampleZ;";
        code+="points[id.x]=min(u32(clamp(z,0.0,1.0)*16777215.0+0.5),16777215u);}";
        wgpu::ShaderSourceWGSL source{};source.code=code.c_str();
        const wgpu::ShaderModuleDescriptor module_desc{.nextInChain=&source,.label="GX depth points"};
        const auto module=gpu::g_device.CreateShaderModule(&module_desc);
        const wgpu::ComputePipelineDescriptor desc{.label="GX depth points",.compute={.module=module,.entryPoint="main"}};
        pipeline=gpu::g_device.CreateComputePipeline(&desc);
    }
    const uint64_t bytes=points.size()*4;
    const wgpu::BufferDescriptor desc{.label="GX depth point words",
        .usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopySrc,.size=bytes,.mappedAtCreation=true};
    auto words=gpu::g_device.CreateBuffer(&desc);
    std::memcpy(words.GetMappedRange(),points.data(),bytes);
    words.Unmap();
    const std::array<wgpu::BindGroupEntry,2> entries{{
        {.binding=0,.textureView=view},{.binding=1,.buffer=words,.size=bytes}}};
    const wgpu::BindGroupDescriptor bind_desc{.layout=pipeline.GetBindGroupLayout(0),
        .entryCount=entries.size(),.entries=entries.data()};
    const auto bind=gpu::g_device.CreateBindGroup(&bind_desc);
    auto pass=encoder.BeginComputePass();
    pass.SetPipeline(pipeline);pass.SetBindGroup(0,bind);
    pass.DispatchWorkgroups(uint32_t((points.size()+31)/32));pass.End();
    return words;
}
uint32_t point_location(uint32_t xy,const wgpu::Extent3D& size) {
    const auto x=xy>>16,y=xy&65535;
    if(!size.width || !size.height || x>=efb_width || y>=efb_height)
        throw std::runtime_error("Invalid EFB point");
    return (((2*x+1)*size.width/(2*efb_width))<<16)|((2*y+1)*size.height/(2*efb_height));
}
}

aurora::gfx::AsyncReadback queue_depth_points(std::vector<uint32_t> points) {
    const auto view=gpu::g_depthBuffer.view;
    const bool msaa=gpu::g_graphicsConfig.msaaSamples>1;
    for(auto& xy:points)xy=point_location(xy,gpu::g_depthBuffer.size);
    auto ticket=aurora::gfx::make_point_ticket();
    aurora::gfx::encode_point_read([ticket,view,msaa,points=std::move(points)](wgpu::CommandEncoder& encoder){
        auto words=encode_depth_points(encoder,view,points,msaa);
        aurora::gfx::stage_point_result(ticket,std::move(words),points.size()*4);
    });
    return ticket;
}

// Immediate GX peeks retain the exact stream barrier. Checkpoints still
// use the full image path. A CPU point read maps just one packed word.
uint32_t read_point(bool depth,uint32_t xy) {
    if(!aurora::gfx::segment_frame())throw std::runtime_error("EFB point submission failed");
    const bool msaa=gpu::g_graphicsConfig.msaaSamples>1;
    const auto& color=msaa ? gpu::g_frameBufferResolved : gpu::g_frameBuffer;
    const auto texture=color.texture;
    const bool bgra=color.format==wgpu::TextureFormat::BGRA8Unorm;
    const auto view=gpu::g_depthBuffer.view;
    const auto pos=point_location(xy,depth ? gpu::g_depthBuffer.size : color.size);
    struct Result {uint32_t value{};bool ok{};};
    auto result=std::make_shared<Result>();
    const auto start=hitch::now();
    worker::enqueue_work([=] {
        hitch::emit(GCN_HITCH_READBACK,4,1,start,hitch::now());
        const wgpu::BufferDescriptor desc{.label="GX synchronous point",
            .usage=wgpu::BufferUsage::MapRead|wgpu::BufferUsage::CopyDst,.size=4};
        auto buffer=gpu::g_device.CreateBuffer(&desc);
        auto encoder=gpu::g_device.CreateCommandEncoder();
        if(depth) {
            auto words=encode_depth_points(encoder,view,{pos},msaa);
            encoder.CopyBufferToBuffer(words,0,buffer,0,4);
        } else {
            const wgpu::TexelCopyTextureInfo src{.texture=texture,.origin={pos>>16,pos&65535u,0}};
            const wgpu::TexelCopyBufferInfo dst{.buffer=buffer};
            const wgpu::Extent3D extent{1,1,1};
            encoder.CopyTextureToBuffer(&src,&dst,&extent);
        }
        const auto commands=encoder.Finish();
        const auto submit=hitch::now();
        gpu::g_queue.Submit(1,&commands);
        const auto future=buffer.MapAsync(wgpu::MapMode::Read,0,4,wgpu::CallbackMode::WaitAnyOnly,
            [=](wgpu::MapAsyncStatus status,wgpu::StringView) {
                hitch::emit(GCN_HITCH_READBACK,5,1,submit,hitch::now());
                if(status!=wgpu::MapAsyncStatus::Success)return;
                hitch::Span copy(GCN_HITCH_READBACK,6);
                if(const auto* p=static_cast<const uint8_t*>(buffer.GetConstMappedRange(0,4))) {
                    if(depth)std::memcpy(&result->value,p,4);
                    else result->value=(uint32_t(p[3])<<24)|(uint32_t(p[bgra?2:0])<<16)|
                                       (uint32_t(p[1])<<8)|p[bgra?0:2];
                    result->ok=true;
                }
                buffer.Unmap();
            });
        gpu::g_instance.WaitAny(future,5000000000ull);
    });
    worker::synchronize();
    if(!result->ok)throw std::runtime_error("EFB point mapping failed");
    return result->value;
}
static std::vector<uint32_t> read_depth_words(uint32_t& width,uint32_t& height,bool native_words) {
    if (!aurora::gfx::segment_frame()) throw std::runtime_error("Depth EFB submission failed");
    const auto size=gpu::g_depthBuffer.size;
    const auto view=gpu::g_depthBuffer.view;
    width=size.width;height=size.height;
    if (!view || !width || !height) throw std::runtime_error("Depth EFB is unavailable");
    struct Result {std::vector<uint32_t> pixels;};
    auto result=std::make_shared<Result>();
    worker::enqueue_work([size,view,result,native_words] {
        auto& pipeline=pipelines[native_words];
        if (!pipeline) {
            std::string code="@group(0) @binding(0) var src: ";
            code+=gpu::g_graphicsConfig.msaaSamples>1 ? "texture_depth_multisampled_2d;" : "texture_depth_2d;";
            code+=R"(
@group(0) @binding(1) var<storage,read_write> dst: array<u32>;
@compute @workgroup_size(8,8) fn main(@builtin(global_invocation_id) p: vec3u) {
  let size=textureDimensions(src);
  if (p.x>=size.x || p.y>=size.y) { return; }
  let native=textureLoad(src,vec2i(p.xy),0);
)";
            if (native_words) {
                code+="dst[p.y*size.x+p.x]=bitcast<u32>(native);}";
            } else {
                code+=aurora::gx::UseReversedZ ? "let depth=1.0-native;" : "let depth=native;";
                code+="dst[p.y*size.x+p.x]=min(u32(clamp(depth,0.0,1.0)*16777215.0+0.5),16777215u);}";
            }
            wgpu::ShaderSourceWGSL source{};source.code=code.c_str();
            const wgpu::ShaderModuleDescriptor module_desc{.nextInChain=&source,.label="Ordered GameCube depth read"};
            const auto module=gpu::g_device.CreateShaderModule(&module_desc);
            const wgpu::ComputePipelineDescriptor desc{.label="Ordered GameCube depth read",
                .compute={.module=module,.entryPoint="main"}};
            pipeline=gpu::g_device.CreateComputePipeline(&desc);
        }
        const uint64_t bytes=uint64_t(size.width)*size.height*4;
        if (capacity<bytes) {
            wgpu::BufferDescriptor desc{.label="GameCube depth words",
                .usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopySrc,.size=bytes};
            storage=gpu::g_device.CreateBuffer(&desc);
            desc.usage=wgpu::BufferUsage::MapRead|wgpu::BufferUsage::CopyDst;
            readback=gpu::g_device.CreateBuffer(&desc);capacity=bytes;
        }
        const std::array<wgpu::BindGroupEntry,2> entries{{
            {.binding=0,.textureView=view},{.binding=1,.buffer=storage,.size=bytes}}};
        const wgpu::BindGroupDescriptor desc{.layout=pipeline.GetBindGroupLayout(0),
            .entryCount=entries.size(),.entries=entries.data()};
        const auto bind=gpu::g_device.CreateBindGroup(&desc);
        auto encoder=gpu::g_device.CreateCommandEncoder();
        auto pass=encoder.BeginComputePass();pass.SetPipeline(pipeline);pass.SetBindGroup(0,bind);
        pass.DispatchWorkgroups((size.width+7)/8,(size.height+7)/8);pass.End();
        encoder.CopyBufferToBuffer(storage,0,readback,0,bytes);
        const auto commands=encoder.Finish();gpu::g_queue.Submit(1,&commands);
        const auto buffer=readback;
        const auto future=buffer.MapAsync(wgpu::MapMode::Read,0,bytes,wgpu::CallbackMode::WaitAnyOnly,
            [buffer,bytes,result](wgpu::MapAsyncStatus status,wgpu::StringView) {
                if (status!=wgpu::MapAsyncStatus::Success) return;
                const auto* mapped=buffer.GetConstMappedRange(0,bytes);
                if (mapped) {result->pixels.resize(bytes/4);std::memcpy(result->pixels.data(),mapped,bytes);}
                buffer.Unmap();
            });
        gpu::g_instance.WaitAny(future,5000000000ull);
    });
    {
        // Readback detail 3: EFB depth.
        gcnllr::hitch::Span wait(GCN_HITCH_READBACK,3);
        worker::synchronize();
    }
    if (result->pixels.size()!=size_t(width)*height) throw std::runtime_error("Ordered depth EFB read failed");
    return std::move(result->pixels);
}
std::vector<uint32_t> read_depth(uint32_t& width,uint32_t& height) {
    return read_depth_words(width,height,false);
}

#if !GCNLLR_NATIVE_DRAW_SINK
bool checkpoint_efb_supported(uint32_t* width,uint32_t* height) {
    const auto& color=gpu::g_frameBuffer;
    const auto& depth=gpu::g_depthBuffer;
    if (width) *width=color.size.width;
    if (height) *height=color.size.height;
    return gpu::g_graphicsConfig.msaaSamples==1 && color.texture && depth.view && color.size.width && color.size.height &&
        color.size.width==depth.size.width && color.size.height==depth.size.height &&
        (color.format==wgpu::TextureFormat::RGBA8Unorm || color.format==wgpu::TextureFormat::BGRA8Unorm) &&
        depth.format==wgpu::TextureFormat::Depth32Float;
}

EfbCheckpoint capture_efb() {
    if (!checkpoint_efb_supported()) throw std::runtime_error("Unsupported EFB checkpoint format");
    EfbCheckpoint result;
    result.rgba=read_efb(result.width,result.height);
    uint32_t depth_width,depth_height;
    result.native_depth=read_depth_words(depth_width,depth_height,true);
    if (result.width!=depth_width || result.height!=depth_height)
        throw std::runtime_error("EFB checkpoint attachments changed size");
    return result;
}

static wgpu::RenderPipeline make_restore_pipeline(wgpu::TextureFormat depth_format) {
    constexpr auto shader=R"(
struct DepthWords { width: u32, data: array<u32>, }
@group(0) @binding(0) var<storage, read> words: DepthWords;
@vertex fn vertex_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let xy = array<vec2f,3>(vec2f(-1.0,-1.0), vec2f(3.0,-1.0), vec2f(-1.0,3.0));
    return vec4f(xy[i],0.0,1.0);
}
@fragment fn fragment_main(@builtin(position) p: vec4f) -> @builtin(frag_depth) f32 {
    return bitcast<f32>(words.data[u32(p.y)*words.width+u32(p.x)]);
}
)";
    wgpu::ShaderSourceWGSL source{};
    source.code=shader;
    const wgpu::ShaderModuleDescriptor shader_desc{.nextInChain=&source,.label="GameCube checkpoint restore"};
    const auto module=gpu::g_device.CreateShaderModule(&shader_desc);
    const wgpu::DepthStencilState depth{.format=depth_format,.depthWriteEnabled=true,
                                       .depthCompare=wgpu::CompareFunction::Always};
    const wgpu::FragmentState fragment{.module=module,.entryPoint="fragment_main"};
    const wgpu::RenderPipelineDescriptor desc{.label="GameCube checkpoint restore",
        .vertex={.module=module,.entryPoint="vertex_main"},.depthStencil=&depth,.fragment=&fragment};
    return gpu::g_device.CreateRenderPipeline(&desc);
}

// The guest EFB covers the same logical coordinates at every host scale.
// Sample pixel centers and keep color paired with its exact depth word.
static EfbCheckpoint resize_checkpoint(const EfbCheckpoint& source,uint32_t width,uint32_t height) {
    EfbCheckpoint result;
    result.width=width;
    result.height=height;
    const size_t pixels=size_t(width)*height;
    result.rgba.resize(pixels*4);
    result.native_depth.resize(pixels);
    const auto sample=[](uint32_t i,uint32_t from,uint32_t to) {
        return size_t((uint64_t(i)*from+from/2)/to);
    };
    for (uint32_t y=0;y<height;++y) {
        const size_t row=sample(y,source.height,height)*source.width;
        for (uint32_t x=0;x<width;++x) {
            const size_t src=row+sample(x,source.width,width);
            const size_t dst=size_t(y)*width+x;
            std::memcpy(result.rgba.data()+4*dst,source.rgba.data()+4*src,4);
            result.native_depth[dst]=source.native_depth[src];
        }
    }
    return result;
}

bool restore_efb(EfbCheckpoint image) {
    const auto color=gpu::g_frameBuffer;
    const auto depth=gpu::g_depthBuffer;
    const size_t pixels=size_t(image.width)*image.height;
    if (!checkpoint_efb_supported() || !pixels ||
        image.rgba.size()!=pixels*4 || image.native_depth.size()!=pixels ||
        !std::all_of(image.native_depth.begin(),image.native_depth.end(),[](uint32_t z) {
            return z<=0x3f800000u || z==0x80000000u;
        })) return false;
    if (image.width!=color.size.width || image.height!=color.size.height)
        image=resize_checkpoint(image,color.size.width,color.size.height);
    if (!aurora::gfx::segment_frame()) return false;

    worker::enqueue_work([color,depth,&image] {
        if (!restore_pipeline) restore_pipeline=make_restore_pipeline(depth.format);
        const uint64_t depth_size=image.native_depth.size()*sizeof(uint32_t);
        const wgpu::BufferDescriptor upload{.label="GameCube checkpoint depth",
            .usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopyDst,.size=depth_size+4u};
        const auto buffer=gpu::g_device.CreateBuffer(&upload);
        gpu::g_queue.WriteBuffer(buffer,0,&image.width,sizeof(image.width));
        gpu::g_queue.WriteBuffer(buffer,4,image.native_depth.data(),depth_size);
        const wgpu::BindGroupEntry entry{.binding=0,.buffer=buffer,.size=depth_size+4u};
        const wgpu::BindGroupDescriptor bind_desc{.layout=restore_pipeline.GetBindGroupLayout(0),
                                                 .entryCount=1,.entries=&entry};
        const auto binding=gpu::g_device.CreateBindGroup(&bind_desc);
        const wgpu::RenderPassDepthStencilAttachment depth_attachment{.view=depth.view,
            .depthLoadOp=wgpu::LoadOp::Clear,.depthStoreOp=wgpu::StoreOp::Store,.depthClearValue=0.f};
        const wgpu::RenderPassDescriptor pass_desc{.label="GameCube checkpoint depth restore",
                                                   .depthStencilAttachment=&depth_attachment};
        auto encoder=gpu::g_device.CreateCommandEncoder();
        auto pass=encoder.BeginRenderPass(&pass_desc);
        pass.SetPipeline(restore_pipeline);
        pass.SetBindGroup(0,binding);
        pass.Draw(3);
        pass.End();
        const auto commands=encoder.Finish();

        const uint8_t* data=image.rgba.data();
        std::vector<uint8_t> bgra;
        if (color.format==wgpu::TextureFormat::BGRA8Unorm) {
            bgra=image.rgba;
            for (size_t p=0;p<bgra.size();p+=4) std::swap(bgra[p],bgra[p+2]);
            data=bgra.data();
        }
        const wgpu::TexelCopyTextureInfo target{.texture=color.texture};
        const wgpu::TexelCopyBufferLayout layout{.bytesPerRow=image.width*4,.rowsPerImage=image.height};
        gpu::g_queue.WriteTexture(&target,data,image.rgba.size(),&layout,&color.size);
        gpu::g_queue.Submit(1,&commands);
    });
    worker::synchronize();
    validate_submission();
    return true;
}
#endif

void release_depth() {
    point_pipelines={};pipelines={};storage={};readback={};capacity=0;
#if !GCNLLR_NATIVE_DRAW_SINK
    restore_pipeline={};
#endif
}
}
