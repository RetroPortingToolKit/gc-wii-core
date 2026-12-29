// SPDX-License-Identifier: MIT
// One prepared GPU draw stream, independent native authority and display raster.
// The owner drains before replacing these targets. Worker packets never borrow
// mutable guest geometry, and no extra CPU scene traversal/upload is performed.
static webgpu::TextureWithSampler machineRasterColor,machineRasterResolved,machineRasterDepth;
static uint32_t machineRasterScale=1;
static thread_local uint32_t machineEncodingScale=1;

// A 1:1 color copy can save a rectangle while the game borrows that
// part of the EFB as scratch. Its display copy must retain the same
// subpixels. Guest reads and the native pass always use the original.
struct RasterCopy {
    std::weak_ptr<TextureRef> source;
    TextureHandle display;
};
static absl::flat_hash_map<WGPUTextureView,RasterCopy> rasterCopies;

static void record_raster_copy(RenderPass& pass) {
    const auto& src=pass.resolveTarget;
    if(!src || machineRasterScale==1)return;
    const auto key=src->sampleTextureView.Get();
    const auto& r=pass.resolveRect;
    if(pass.offscreen || pass.colorView.Get()!=webgpu::g_frameBuffer.view.Get() ||
       pass.resolveFormat!=GX_TF_RGBA8 || r.x<0 || r.y<0 || r.width<=0 || r.height<=0 ||
       unsigned(r.width)!=src->size.width || unsigned(r.height)!=src->size.height ||
       unsigned(r.x)+src->size.width>pass.targetSize.width ||
       unsigned(r.y)+src->size.height>pass.targetSize.height ||
       (src->size.width==pass.targetSize.width && src->size.height==pass.targetSize.height)) {
        rasterCopies.erase(key);
        return;
    }
    // Keep the producer alive in the pass. A recycled texture view alone
    // cannot qualify a new generation for an old binding.
    const auto w=src->size.width*machineRasterScale,h=src->size.height*machineRasterScale;
    auto& copy=rasterCopies[key];
    if(!copy.display || copy.display->size.width!=w || copy.display->size.height!=h)
        copy.display=new_render_texture(w,h,src->gxFormat,"EFB display rectangle");
    copy.source=src;
    pass.rasterCopy=copy.display;
    if(rasterCopies.size()>32) {
        for(auto it=rasterCopies.begin();it!=rasterCopies.end();) {
            if(it->second.source.expired())rasterCopies.erase(it++);
            else ++it;
        }
    }
}

// Bindings are recorded once, before the native and display passes are
// encoded. Include the alternate binding in the cache key. A later draw
// without the same live producer must not inherit its display view.
static bool raster_bindings(WGPUBindGroupDescriptor& desc,std::vector<WGPUBindGroupEntry>& storage) {
    if(rasterCopies.empty())return false;
    for(size_t i=0;i<desc.entryCount;i++) {
        const auto view=desc.entries[i].textureView;
        if(!view)continue;
        const auto found=rasterCopies.find(view);
        if(found==rasterCopies.end() || found->second.source.expired())continue;
        if(storage.empty())storage.assign(desc.entries,desc.entries+desc.entryCount);
        storage[i].textureView=found->second.display->sampleTextureView.Get();
    }
    if(storage.empty())return false;
    desc.entries=storage.data();
    return true;
}
void machine_raster_targets(const webgpu::TextureWithSampler& color,
    const webgpu::TextureWithSampler& resolved,const webgpu::TextureWithSampler& depth,uint32_t scale) {
    rasterCopies.clear();
    machineRasterColor=color;machineRasterResolved=resolved;machineRasterDepth=depth;machineRasterScale=scale;
}
