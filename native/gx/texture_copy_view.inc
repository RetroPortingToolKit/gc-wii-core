// SPDX-License-Identifier: MIT
// A guest texture view addresses the same tiled bytes as its copy generation.
// Recover only the bytes this sample needs, from the immutable GPU texture.
// No intermediate guest byte array is produced or transferred to the host.
static constexpr char texture_view_shader[]=R"(
struct CopyView {
    source: vec4<u32>,
    destination: vec4<u32>,
    tile: vec4<u32>,
    scale: vec4<u32>,
}
@group(0) @binding(0) var input_texture: texture_2d<f32>;
@group(0) @binding(1) var output_texture: texture_storage_2d<rgba8unorm,write>;
@group(0) @binding(2) var<uniform> view: CopyView;

// A zero scale marks an axis whose copy is not a whole-number multiple of
// the logical size (a widescreen target). That axis samples each logical
// texel's center, like the CPU copy encoder; other axes are unchanged.
fn view_scale() -> vec2<u32> {
    return max(view.scale.xy,vec2<u32>(1u));
}
fn source_texel(point:vec2<u32>,offset:vec2<u32>) -> vec2<u32> {
    let centered=((2u*point+vec2<u32>(1u))*textureDimensions(input_texture))/(2u*view.source.xy);
    return select(point*view.scale.xy+offset,centered,view.scale.xy==vec2<u32>(0u));
}
fn source_color(block:u32,pixel:u32,subpixel:vec2<u32>) -> vec4<u32> {
    let block_coordinate=vec2<u32>(block%view.source.z,block/view.source.z)*view.tile.xy;
    let within_block=vec2<u32>(pixel%view.tile.x,pixel/view.tile.x);
    let point=min(block_coordinate+within_block,view.source.xy-vec2<u32>(1u));
    return vec4<u32>(textureLoad(input_texture,vec2<i32>(source_texel(point,subpixel)),0)*255.0+0.5);
}

fn copy_byte(address:u32,subpixel:vec2<u32>) -> u32 {
    let block=address/view.tile.z;
    let byte=address%view.tile.z;
    if (view.tile.y==8u) {
        let hi=source_color(block,byte*2u,subpixel).r & 240u;
        let lo=source_color(block,byte*2u+1u,subpixel).r >> 4u;
        return hi|lo;
    }
    if (view.tile.x==8u) {
        let color=source_color(block,byte,subpixel);
        if (view.source.w==2u || view.source.w==34u) { return (color.a&240u)|(color.r>>4u); }
        return color.r;
    }
    let color=source_color(block,(byte%32u)/2u,subpixel);
    if (view.tile.z==64u) {
        if (byte<32u) { return select(color.a,color.r,(byte&1u)!=0u); }
        return select(color.g,color.b,(byte&1u)!=0u);
    }
    if (view.source.w==4u) {
        let word=((color.r>>3u)<<11u)|((color.g>>2u)<<5u)|(color.b>>3u);
        return select(word>>8u,word&255u,(byte&1u)!=0u);
    }
    if (view.source.w==5u) {
        let rgb4=((color.a>>5u)<<12u)|((color.r>>4u)<<8u)|((color.g>>4u)<<4u)|(color.b>>4u);
        let rgb5=32768u|((color.r>>3u)<<10u)|((color.g>>3u)<<5u)|(color.b>>3u);
        let word=select(rgb4,rgb5,color.a>=224u);
        return select(word>>8u,word&255u,(byte&1u)!=0u);
    }
    return select(color.a,color.r,(byte&1u)!=0u);
}

@compute @workgroup_size(8,8) fn main(@builtin(global_invocation_id) id:vec3<u32>) {
    if (view.destination.w==1u || view.destination.w==5u) {
        if (any(id.xy>=view.destination.xy)) { return; }
        // Match encode_native_copy's representative source pixel before
        // normal GX filtering on the logical-sized image.
        let center=((2u*id.xy+vec2<u32>(1u))*textureDimensions(input_texture))/(2u*view.source.xy);
        let sample=textureLoad(input_texture,vec2<i32>(center),0);
        if (view.destination.w==1u) {
            textureStore(output_texture,vec2<i32>(id.xy),vec4<f32>(sample.r));
            return;
        }
        // Fuse RGB5A3 packing and decoding. Expand by bit replication,
        // including the low two alpha bits, exactly like the byte decoder.
        let color=vec4<u32>(sample*255.0+0.5);
        let rgb5=color.rgb>>vec3<u32>(3u);
        let opaque=vec4<u32>((rgb5<<vec3<u32>(3u))|(rgb5>>vec3<u32>(2u)),255u);
        let a=color.a>>5u;
        let translucent=vec4<u32>((color.rgb>>vec3<u32>(4u))*17u,(a<<5u)|(a<<2u)|(a>>1u));
        let decoded=select(translucent,opaque,color.a>=224u);
        textureStore(output_texture,vec2<i32>(id.xy),vec4<f32>(decoded)/255.0);
        return;
    }
    if (view.destination.w==4u) {
        if (any(id.xy>=view.destination.xy)) { return; }
        // The CPU decoder can expose padded columns and rows.
        // Match its native-sized RGB565 image and its exact center sample.
        let point=min(id.xy,view.source.xy-vec2<u32>(1u));
        let center=source_texel(point,view.scale.xy/2u);
        let color=vec3<u32>(textureLoad(input_texture,vec2<i32>(center),0).rgb*255.0+0.5);
        let quantized=color>>vec3<u32>(3u,2u,3u);
        let expanded=(quantized<<vec3<u32>(3u,2u,3u))|(quantized>>vec3<u32>(2u,4u,2u));
        textureStore(output_texture,vec2<i32>(id.xy),vec4<f32>(vec3<f32>(expanded)/255.0,1.0));
        return;
    }
    if (any(id.xy>=view.destination.xy*view_scale())) { return; }
    let texel=id.xy/view_scale();
    let subpixel=id.xy%view_scale();
    var intensity:u32;
    var alpha:u32;
    if (view.destination.w==0u) {
        let block=(texel.y/8u)*view.destination.z+texel.x/8u;
        let pixel=(texel.y%8u)*8u+texel.x%8u;
        let packed=copy_byte(block*32u+pixel/2u,subpixel);
        intensity=17u*select(packed>>4u,packed&15u,(pixel&1u)!=0u);
        alpha=intensity;
    } else {
        let block=(texel.y/4u)*view.destination.z+texel.x/4u;
        let pixel=(texel.y%4u)*4u+texel.x%4u;
        let address=block*32u+pixel*2u;
        alpha=copy_byte(address,subpixel);
        intensity=copy_byte(address+1u,subpixel);
    }
    textureStore(output_texture,vec2<i32>(id.xy),vec4<f32>(vec4<u32>(intensity,intensity,intensity,alpha))/255.0);
}
)";
static wgpu::ComputePipeline texture_view_pipeline;
static uint64_t texture_view_count;

// A fresh generation is mandatory even if its GPU allocation can be reused.
// All resolves and view dispatches overwrite the entire destination, and are
// encoded on one ordered stream. A live machine token or delayed publication
// owns the borrower. Already recorded draws and staged readbacks can retain
// device views directly. Require a closed recording packet AFTER observing
// expiry before reuse. Earlier draws (including a previously cached view)
// then precede a later resolve or before-draw compute on the ordered queue.
enum class CopyUsage { render,conversion,view };
static constexpr bool pool_copies=ordered_display_storage && GCNLLR_NATIVE_TYPED_OUTPUT && GCNLLR_RETAIL_PIPELINE;
static struct CopyStorage {
    struct Slot {
        CopyUsage usage{};
        std::optional<gfx::TextureRef> storage;
        std::weak_ptr<gfx::TextureRef> borrower;
        uint64_t retired{};
    };
    std::array<Slot,12> slots{};
    size_t next{};
    uint64_t targets{},views{},layouts{};

    template<class Allocate>
    gfx::TextureHandle acquire(CopyUsage usage,uint32_t w,uint32_t h,uint32_t format,Allocate allocate) {
        if constexpr (!pool_copies)return allocate();
        const auto packet=gfx::current_frame_id();
        // At most 24 MiB of four-byte texels across the twelve slots.
        // Do not retain arbitrary high-resolution or wide-format allocations.
        if(!packet || uint64_t(w)*h>512u*1024u)return allocate();
        for(auto& slot:slots) {
            if(!slot.storage || !slot.borrower.expired())continue;
            if(!slot.retired)slot.retired=packet;
            if(packet<=slot.retired || slot.usage!=usage)continue;
            const auto& image=*slot.storage;
            if(image.size.width!=w || image.size.height!=h || image.gxFormat!=format)continue;
            if(usage==CopyUsage::render && image.format!=gpu::g_graphicsConfig.surfaceConfiguration.format)continue;
            auto generation=std::make_shared<gfx::TextureRef>(image);
            slot.borrower=generation;
            slot.retired=0;
            if(usage==CopyUsage::view)++views;else ++targets;
            return generation;
        }
        auto generation=allocate();
        // The original generation owns its own handles, so rotating a cache
        // entry cannot invalidate work even if all slots are occupied.
        if(!generation)return generation;
        switch(generation->format) {
        case wgpu::TextureFormat::R8Unorm:
        case wgpu::TextureFormat::RG8Unorm:
        case wgpu::TextureFormat::BGRA8Unorm:
        case wgpu::TextureFormat::BGRA8UnormSrgb:
        case wgpu::TextureFormat::RGBA8Unorm:
        case wgpu::TextureFormat::RGBA8UnormSrgb:break;
        default:return generation;
        }
        // An evicted entry is only a cache reference. Its still-live
        // borrower owns the original device handles independently. Favor
        // empty slots, then stale shapes, without evicting a matching
        // generation quarantined until the next packet.
        Slot* choice=nullptr;
        for(size_t i=0;i<slots.size();++i) {
            auto& slot=slots[(next+i)%slots.size()];
            if(!slot.storage) {choice=&slot;break;}
            if(slot.retired && (slot.usage!=usage || slot.storage->size.width!=w ||
               slot.storage->size.height!=h || slot.storage->gxFormat!=format)) {
                if(!choice || !choice->retired)choice=&slot;
            } else if(!choice && !slot.retired)choice=&slot;
        }
        if(choice) {
            *choice={usage,*generation,generation,0};
            next=(size_t(choice-slots.data())+1u)%slots.size();
        }
        return generation;
    }

    // Immutable layout buffers avoid queue writes over earlier view reads.
    using Words=std::array<uint32_t,16>;
    struct Layout { Words words; wgpu::Buffer buffer; };
    std::array<Layout,8> uniforms{};
    size_t cursor{};
    wgpu::Buffer layout(const Words& words) {
        if constexpr (pool_copies) {
            for(const auto& item:uniforms)if(item.buffer && item.words==words) {
                ++layouts;
                return item.buffer;
            }
        }
        const wgpu::BufferDescriptor desc{.label="GX tiled texture view layout",
            .usage=wgpu::BufferUsage::Uniform|wgpu::BufferUsage::CopyDst,.size=sizeof(words)};
        auto buffer=gpu::g_device.CreateBuffer(&desc);
        gpu::g_queue.WriteBuffer(buffer,0,words.data(),sizeof(words));
        if constexpr (pool_copies)uniforms[cursor++%uniforms.size()]={words,buffer};
        return buffer;
    }
} copy_storage;

static void release_copy_storage() {
    if constexpr (pool_copies)
        std::fprintf(stderr,"[native-copy-storage] targets_reused=%llu views_reused=%llu layouts_reused=%llu\n",
            (unsigned long long)copy_storage.targets,(unsigned long long)copy_storage.views,
            (unsigned long long)copy_storage.layouts);
    copy_storage={};
}

gfx::TextureHandle copy_target(bool owned,bool conversion,uint32_t width,uint32_t height,
                               uint32_t format,const char* label) {
    const auto allocate=[&] {
        return conversion?gfx::new_conv_texture(width,height,format,label):
            gfx::new_render_texture(width,height,format,label);
    };
    if(!owned)return allocate();
    return copy_storage.acquire(conversion?CopyUsage::conversion:CopyUsage::render,
                                width,height,format,allocate);
}

static void prepare_texture_view_pipeline() {
    wgpu::ShaderSourceWGSL wgsl{};
    wgsl.code=texture_view_shader;
    const wgpu::ShaderModuleDescriptor shader{.nextInChain=&wgsl,.label="GX tiled texture sampling view"};
    const auto module=gpu::g_device.CreateShaderModule(&shader);
    const wgpu::ComputePipelineDescriptor pipeline{.label="GX tiled texture sampling view",
        .compute={.module=module,.entryPoint="main"}};
    texture_view_pipeline=gpu::g_device.CreateComputePipeline(&pipeline);
}

gfx::TextureHandle reinterpret_texture(const gfx::gxcore::OwnedTexture& copy,
                                       uint32_t format,uint32_t width,uint32_t height) {
    const auto& source=copy.texture;
    const bool padded_rgb565=gcnllr::rgb565_tile_view(copy.format,copy.width,copy.height,
                                                       format,width,height);
    const bool logical_sample=(format==1u || (format==5u && copy.format==5u)) &&
        width==copy.width && height==copy.height;
    const bool native_size=padded_rgb565 || logical_sample;
    if(!source || !copy.width || !copy.height || (!native_size && format!=0u && format!=3u))return {};
    // Sampling an sRGB view would linearize the packed color bytes.
    if(format==5u && source->format!=wgpu::TextureFormat::RGBA8Unorm &&
       source->format!=wgpu::TextureFormat::BGRA8Unorm)return {};
    const auto src_tile=native_copy_layout(copy.format),dst_tile=native_copy_layout(format);
    if(!src_tile.bytes)return {};
    const auto tiles=[](uint32_t n,uint32_t tile){return (n+tile-1u)/tile;};
    // Whole-number axes keep their scaled view. A widescreen target's copy
    // (non-integer horizontal ratio) samples logical texel centers on that
    // axis (scale 0 in the shader) and produces a logical-width view.
    const uint32_t scale_x=source->size.width%copy.width?0u:source->size.width/copy.width;
    const uint32_t scale_y=source->size.height%copy.height?0u:source->size.height/copy.height;
    const uint32_t view_scale_x=native_size||!scale_x?1u:scale_x,view_scale_y=native_size||!scale_y?1u:scale_y;
    const std::array<uint32_t,16> values{copy.width,copy.height,tiles(copy.width,src_tile.width),copy.format,
        width,height,tiles(width,dst_tile.width),format,
        src_tile.width,src_tile.height,src_tile.bytes,0,
        scale_x,scale_y,0,0};
    wgpu::Limits limits{};
    if(source->size.width<copy.width || source->size.height<copy.height || !gpu::g_device.GetLimits(&limits) ||
       width>limits.maxTextureDimension2D/view_scale_x || height>limits.maxTextureDimension2D/view_scale_y)return {};
    const wgpu::Extent3D size{width*view_scale_x,height*view_scale_y,1};
    constexpr auto storage_format=wgpu::TextureFormat::RGBA8Unorm;
    const wgpu::TextureDescriptor storage{.label="Retained GX texture sampling view",
        .usage=wgpu::TextureUsage::StorageBinding|wgpu::TextureUsage::TextureBinding,
        .dimension=wgpu::TextureDimension::e2D,.size=size,.format=storage_format,
        .mipLevelCount=1,.sampleCount=1};
    auto target=copy_storage.acquire(CopyUsage::view,size.width,size.height,format,[&] {
        auto texture=gpu::g_device.CreateTexture(&storage);
        auto view=texture.CreateView();
        return std::make_shared<gfx::TextureRef>(std::move(texture),view,view,size,storage_format,1,format);
    });
    const auto buffer=copy_storage.layout(values);
    const std::array entries{wgpu::BindGroupEntry{.binding=0,.textureView=source->sampleTextureView},
        wgpu::BindGroupEntry{.binding=1,.textureView=target->sampleTextureView},
        wgpu::BindGroupEntry{.binding=2,.buffer=buffer,.size=sizeof(values)}};
    const wgpu::BindGroupDescriptor group{.layout=texture_view_pipeline.GetBindGroupLayout(0),
        .entryCount=entries.size(),.entries=entries.data()};
    auto bind=gpu::g_device.CreateBindGroup(&group);
    auto dispatch=[pipeline=texture_view_pipeline,bind=std::move(bind),size](wgpu::CommandEncoder& encoder) {
        auto pass=encoder.BeginComputePass();
        pass.SetPipeline(pipeline);pass.SetBindGroup(0,bind);
        pass.DispatchWorkgroups((size.width+7u)/8u,(size.height+7u)/8u);
        pass.End();
    };
    if constexpr (pool_copies) {
        // All view dispatches precede all draws in this pass. Retain the
        // host generations too, preventing aliasing within a single pass.
        gfx::machine_encode_before_draw([dispatch=std::move(dispatch),source,target](wgpu::CommandEncoder& encoder) {
            (void)source;(void)target;
            dispatch(encoder);
        });
    } else gfx::machine_encode_before_draw(std::move(dispatch));
    ++texture_view_count;
    return target;
}
