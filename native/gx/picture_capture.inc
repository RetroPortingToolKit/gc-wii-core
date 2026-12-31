// SPDX-License-Identifier: MIT
// Depth and overlay of a display copy, for the optional native picture
// extension. Included in gpu_bridge.cpp. Nothing here runs without a capture.
// One word for each captured pixel: 24-bit depth, and bit 31 for the overlay.
struct PictureLayers {
    uint32_t width{},rows{},output_rows{};
    float yscale{1.f};
    uint32_t columns{},lines{};
    std::shared_ptr<wgpu::Buffer> storage;
    float depth[2]{};
    bool scene{},overlay{};
    gfx::TextureHandle before,before_raster;
};
static bool picture_capture{};
static DisplayStorage<wgpu::Buffer> picture_buffers;
static gfx::TextureHandle picture_scene;
static wgpu::ComputePipeline picture_depth_pipeline,picture_overlay_pipeline;
static constexpr uint64_t picture_capture_pixels=16u*1024u*1024u;
static constexpr char picture_info_shader[]=R"(
@group(0) @binding(0) var<storage,read_write> words:array<u32>;
struct PictureInfo { grid:vec4<u32>, origin:vec4<u32>, limits:vec4<u32>, row:vec4<f32> };
@group(0) @binding(1) var<uniform> info:PictureInfo;
)";
static constexpr char picture_depth_shader[]=R"(
@compute @workgroup_size(16,8) fn main(@builtin(global_invocation_id) p:vec3<u32>) {
    if(p.x>=info.grid.x || p.y>=info.grid.y){return;}
    let raw=textureLoad(depth,vec2<i32>(info.origin.xy+p.xy*info.grid.z),0);
    let z=clamp(select(raw,1.0-raw,info.limits.z!=0u),0.0,1.0);
    var value=z;
    // GX perspective: z=1-A+B/eye, near=B/(A-1), far=B/A.
    let a=info.row.x;let b=info.row.y;
    if(a<0.0 && b<0.0) {
        let near=b/(a-1.0);let far=b/a;
        value=clamp((b/min(z-1.0+a,-1e-12)-near)/(far-near),0.0,1.0);
    }
    words[p.y*info.grid.x+p.x]=min(u32(value*16777215.0+0.5),16777215u);
})";
static constexpr char picture_overlay_shader[]=R"(
@group(0) @binding(2) var before:texture_2d<f32>;
@group(0) @binding(3) var after:texture_2d<f32>;
fn changed(x:i32,y:i32)->bool {
    let row=clamp(y,-i32(info.limits.x),i32(info.limits.y)-1);
    let a=textureLoad(before,vec2<i32>(x+i32(info.origin.x),row+i32(info.origin.y)),0).rgb;
    let b=textureLoad(after,vec2<i32>(x+i32(info.origin.z),row+i32(info.origin.w)),0).rgb;
    return any(abs(a-b)>vec3<f32>(0.002));
}
@compute @workgroup_size(16,8) fn main(@builtin(global_invocation_id) p:vec3<u32>) {
    if(p.x>=info.grid.x || p.y>=info.grid.y){return;}
    let at=vec2<i32>(p.xy*info.grid.z/info.grid.w);let halo=i32(info.limits.z);
    // The vertical copy filter spreads a changed row to its neighbors.
    if(changed(at.x,at.y) || (halo!=0 && (changed(at.x,at.y-halo) || changed(at.x,at.y+halo)))) {
        words[p.y*info.grid.x+p.x]|=0x80000000u;
    }
})";
struct PictureInfo {uint32_t grid[4],origin[4],limits[4];float row[4];};
static wgpu::ComputePipeline picture_pipeline(const std::string& code,const char* label) {
    wgpu::ShaderSourceWGSL source{};source.code=code.c_str();
    const wgpu::ShaderModuleDescriptor module{.nextInChain=&source,.label=label};
    const wgpu::ComputePipelineDescriptor desc{.label=label,
        .compute={.module=gpu::g_device.CreateShaderModule(&module),.entryPoint="main"}};
    return gpu::g_device.CreateComputePipeline(&desc);
}
static void encode_picture_pass(wgpu::CommandEncoder& encoder,const wgpu::ComputePipeline& pipeline,
        const wgpu::Buffer& words,const PictureInfo& info,const wgpu::TextureView& first,const wgpu::TextureView& second) {
    const wgpu::BufferDescriptor desc{.label="Native picture geometry",
        .usage=wgpu::BufferUsage::Uniform|wgpu::BufferUsage::CopyDst,.size=sizeof info};
    auto uniform=gpu::g_device.CreateBuffer(&desc);gpu::g_queue.WriteBuffer(uniform,0,&info,sizeof info);
    const std::array entries{
        wgpu::BindGroupEntry{.binding=0,.buffer=words,.size=uint64_t(info.grid[0])*info.grid[1]*4},
        wgpu::BindGroupEntry{.binding=1,.buffer=uniform,.size=sizeof info},
        wgpu::BindGroupEntry{.binding=2,.textureView=first},
        wgpu::BindGroupEntry{.binding=3,.textureView=second}};
    const wgpu::BindGroupDescriptor binding{.layout=pipeline.GetBindGroupLayout(0),
        .entryCount=second?size_t(4):size_t(3),.entries=entries.data()};
    auto pass=encoder.BeginComputePass();pass.SetPipeline(pipeline);
    pass.SetBindGroup(0,gpu::g_device.CreateBindGroup(&binding));
    pass.DispatchWorkgroups((info.grid[0]+15)/16,(info.grid[1]+7)/8);pass.End();
}
// Just before the copy resolves: divide the pass where the overlay begins.
static std::shared_ptr<PictureLayers> picture_split(const gfx::TextureHandle& shape,gfx::ClipRect rect) {
    auto layers=std::make_shared<PictureLayers>();
    if(!picture_scene || picture_scene->size.width!=shape->size.width || picture_scene->size.height!=shape->size.height)
        picture_scene=gfx::new_render_texture(shape->size.width,shape->size.height,GX_TF_RGBA8,"Native picture before its overlay");
    layers->scene=gfx::machine_picture_layers(picture_scene,rect,layers->depth,layers->overlay,layers->before_raster);
    if(layers->overlay)layers->before=picture_scene;
    return layers;
}
// The pass before the current one is sealed: at the overlay boundary, or at the
// copy itself. Its depth is still whole, since the copy clear comes later.
static void record_picture_depth(PictureLayers& layers,uint32_t x,uint32_t y,uint32_t width,uint32_t rows) {
    uint32_t step=1;
    const uint32_t scale=raster_scale;
    while(uint64_t((width*scale+step-1)/step)*((rows*scale+step-1)/step)>picture_capture_pixels)++step;
    layers.columns=(width*scale+step-1)/step;layers.lines=(rows*scale+step-1)/step;
    layers.storage=picture_buffers.acquire(layers.columns,layers.lines,[&] {
        const wgpu::BufferDescriptor desc{.label="Native picture depth and overlay",
            .usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopySrc,.size=uint64_t(layers.columns)*layers.lines*4};
        return std::make_shared<wgpu::Buffer>(gpu::g_device.CreateBuffer(&desc));
    });
    const PictureInfo info{{layers.columns,layers.lines,step,1},{x*scale,y*scale,0,0},
        {0,0,uint32_t(aurora::gx::UseReversedZ),0},{layers.depth[0],layers.depth[1],0,0}};
    gfx::machine_encode_after_resolve([info,words=layers.storage,
            depth=scale>1?raster_depth.view:gpu::g_depthBuffer.view](wgpu::CommandEncoder& encoder) {
        try {
            if(!picture_depth_pipeline)picture_depth_pipeline=picture_pipeline(std::string(picture_info_shader)+
                (gpu::g_graphicsConfig.msaaSamples>1?"@group(0) @binding(2) var depth:texture_depth_multisampled_2d;":
                    "@group(0) @binding(2) var depth:texture_depth_2d;")+picture_depth_shader,"Native picture depth");
            encode_picture_pass(encoder,picture_depth_pipeline,*words,info,depth,{});
        }catch(...) {record_submission_error();}
    });
}
// The copy is resolved: mark what the draws after the boundary changed.
static void record_picture_overlay(PictureLayers& layers,const gfx::TextureHandle& after,
        uint32_t x,uint32_t y,uint32_t rows,uint32_t above,uint32_t below,bool filtered) {
    const uint32_t scale=raster_scale;
    const bool raster=scale>1 && layers.before_raster;
    const uint32_t unit=raster?scale:1;
    const uint32_t step=(rows*scale+layers.lines-1)/layers.lines;
    const PictureInfo info{{layers.columns,layers.lines,step,raster?1u:scale},
        {0,above*unit,raster?x*scale:0,raster?y*scale:above},
        {above*unit,(rows+below)*unit,filtered?unit:0,0},{}};
    gfx::machine_encode_after_resolve([info,words=layers.storage,before=raster?layers.before_raster:layers.before,
            after,resolved=raster?raster_resolved.view:wgpu::TextureView{}](wgpu::CommandEncoder& encoder) {
        try {
            if(!picture_overlay_pipeline)picture_overlay_pipeline=picture_pipeline(
                std::string(picture_info_shader)+picture_overlay_shader,"Native picture overlay");
            encode_picture_pass(encoder,picture_overlay_pipeline,*words,info,before->texture.CreateView(),
                resolved?resolved:after->texture.CreateView());
        }catch(...) {record_submission_error();}
    });
    layers.before.reset();layers.before_raster.reset();
}
