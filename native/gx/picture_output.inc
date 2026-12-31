// SPDX-License-Identifier: MIT
// Read the picture a scanout shows, and present another one in its place.
static gpu::TextureWithSampler picture_stock;
static std::shared_ptr<gpu::TextureWithSampler> picture_target;
static wgpu::Buffer picture_input,picture_readback;
static uint64_t picture_input_capacity{},picture_readback_capacity{};
static std::vector<uint32_t> picture_argb,picture_overlay;
static std::vector<float> picture_depth;
// A picture on its way from the GPU. The buffer is reused by the next one.
struct PictureRead {
    wgpu::Buffer buffer;
    wgpu::Future future{};
    const uint8_t* bytes{};
    std::exception_ptr error;
    std::atomic<bool> done{};
    std::shared_ptr<const PresentationFrame> frame,owner;
    uint32_t width{},columns{},lines{},pitch{};
};
static std::shared_ptr<PictureRead> picture_pending;
// Mapped memory a presented picture is written to. An upload is ready again
// once the GPU has read it, so a steady size allocates nothing.
struct PictureUpload {
    wgpu::Buffer buffer;
    uint64_t capacity{};
    std::atomic<bool> ready{};
};
static std::vector<std::shared_ptr<PictureUpload>> picture_uploads;
static std::shared_ptr<PictureUpload> reserve_upload(uint64_t bytes) {
    std::shared_ptr<PictureUpload> upload;
    for(const auto& entry:picture_uploads)
        if(entry->ready.load(std::memory_order_acquire)){upload=entry;break;}
    if(!upload) {
        upload=std::make_shared<PictureUpload>();
        if(picture_uploads.size()<3)picture_uploads.push_back(upload); // Else for this picture only.
    }
    if(upload->capacity<bytes) {
        const wgpu::BufferDescriptor desc{.label="Native picture upload",
            .usage=wgpu::BufferUsage::MapWrite|wgpu::BufferUsage::CopySrc,.size=bytes,.mappedAtCreation=true};
        upload->buffer=gpu::g_device.CreateBuffer(&desc);upload->capacity=bytes;
    }
    upload->ready.store(false,std::memory_order_relaxed);
    return upload;
}
static void recycle_upload(const std::shared_ptr<PictureUpload>& upload) {
    upload->buffer.MapAsync(wgpu::MapMode::Write,0,upload->capacity,wgpu::CallbackMode::AllowSpontaneous,
        [upload](wgpu::MapAsyncStatus status,wgpu::StringView) {
            if(status==wgpu::MapAsyncStatus::Success)upload->ready.store(true,std::memory_order_release);
        });
}

// The next read gets a buffer of its own: this one may still be written.
static void drop_picture_read() {
    if(!picture_pending)return;
    picture_pending.reset();
    worker::enqueue_work([] {picture_readback={};picture_readback_capacity=0;});
}
void set_picture_capture(bool enabled) {
    if(picture_capture==enabled)return;
    picture_capture=enabled;gfx::machine_picture_capture(enabled);
    if(enabled)return;
    // Retained copies keep their margins and raster, but no depth.
    for(auto& entry:cpu_presentations)if(entry.frame && entry.frame->layers) {
        auto plain=std::make_shared<PresentationFrame>(*entry.frame);
        plain->layers.reset();entry.frame=std::move(plain);
    }
    picture_buffers={};picture_scene.reset();
    picture_argb={};picture_overlay={};picture_depth={};picture_uploads.clear();
    drop_picture_read();
    worker::synchronize();picture_readback={};picture_readback_capacity=0;
}
// A copy with vertical scaling reaches RAM with repeated or dropped rows. It is
// shown from those bytes, but its depth and overlay still belong to it.
static std::shared_ptr<const PresentationFrame> scaled_presentation(uint32_t address,const uint8_t* yuy2,
        uint32_t width,uint32_t height,uint32_t stride) {
    const size_t row=size_t(width)*2;
    for(auto i=cpu_presentations.rbegin();i!=cpu_presentations.rend();++i) {
        const auto* layers=i->frame?i->frame->layers.get():nullptr;
        if(!layers || layers->yscale==1.f || i->frame->source!=address || layers->width!=width ||
           layers->output_rows!=height || i->yuy2.size()!=row*layers->rows)continue;
        bool same=true;
        for(uint32_t y=0;same && y<height;y++) {
            const auto from=std::min<size_t>(layers->rows-1,size_t(float(y)/layers->yscale+0.5f));
            same=!std::memcmp(yuy2+size_t(y)*stride,i->yuy2.data()+from*row,row);
        }
        if(same)return i->frame;
    }
    return {};
}
static wgpu::Buffer& reserve_picture(wgpu::Buffer& buffer,uint64_t& capacity,uint64_t bytes,wgpu::BufferUsage usage,const char* label) {
    if(!buffer || capacity<bytes) {
        const wgpu::BufferDescriptor desc{.label=label,.usage=usage,.size=bytes};
        buffer=gpu::g_device.CreateBuffer(&desc);capacity=bytes;
    }
    return buffer;
}
bool begin_picture_read(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride) {
    if(!yuy2 || !width || !height || width>640 || height>576 || (width&1) || stride<width*2)return false;
    address&=0x1fffffffu;
    drop_picture_read();
    validate_submission();submit_copies();
    const auto frame=matching_presentation(address,yuy2,width,height,stride);
    const auto owner=frame?frame:scaled_presentation(address,yuy2,width,height,stride);
    const auto layers=owner && owner->layers && owner->layers->scene?owner->layers:nullptr;
    if(!picture_stock.texture || picture_stock.size.width!=width || picture_stock.size.height!=height) {
        worker::synchronize();
        picture_stock.size={width,height,1};picture_stock.format=wgpu::TextureFormat::RGBA8Unorm;
        const wgpu::TextureDescriptor desc{.label="Native picture scanout",.usage=wgpu::TextureUsage::StorageBinding|
            wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopySrc,.size=picture_stock.size,.format=picture_stock.format};
        picture_stock.texture=gpu::g_device.CreateTexture(&desc);picture_stock.view=picture_stock.texture.CreateView();
        const wgpu::SamplerDescriptor sampler{.magFilter=wgpu::FilterMode::Linear,.minFilter=wgpu::FilterMode::Linear};
        picture_stock.sampler=gpu::g_device.CreateSampler(&sampler);
    }
    // Reading does not change what read_rgba reports as the last present.
    const bool shown=presentation_shown;
    const auto view=prepare_presentation(picture_stock,frame);
    presentation_shown=shown && presentation_output;
    const gpu::TextureWithSampler picture=view?*view:picture_stock;
    const uint32_t columns=picture.size.width,lines=picture.size.height;
    const uint32_t pitch=(columns*4+255)&~255u;
    const uint64_t color=uint64_t(pitch)*lines;
    const uint64_t extra=layers?uint64_t(layers->columns)*layers->lines*4:0;
    std::vector<uint8_t> input(size_t(width)*height*2);
    for(uint32_t y=0;y<height;y++)std::memcpy(input.data()+size_t(y)*width*2,yuy2+size_t(y)*stride,width*2);
    auto result=std::make_shared<PictureRead>();
    result->frame=frame;result->owner=layers?owner:nullptr;
    result->width=width;result->columns=columns;result->lines=lines;result->pitch=pitch;
    worker::enqueue_work([=,input=std::move(input),pixels=presentation_pixels,pipeline=presentation_pipeline] {
      try {
        const auto& source=reserve_picture(picture_input,picture_input_capacity,input.size(),
            wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopyDst,"Native picture YUY2 bytes");
        result->buffer=reserve_picture(picture_readback,picture_readback_capacity,color+extra,
            wgpu::BufferUsage::MapRead|wgpu::BufferUsage::CopyDst,"Native picture readback");
        gpu::g_queue.WriteBuffer(source,0,input.data(),input.size());
        auto encoder=gpu::g_device.CreateCommandEncoder();
        decode_scanout(encoder,source,picture_stock,width,height);
        if(view)encode_presentation(encoder,picture_stock,picture,pixels,pipeline,*frame,false);
        const wgpu::TexelCopyTextureInfo from{.texture=picture.texture};
        const wgpu::TexelCopyBufferInfo to{.layout={.bytesPerRow=pitch,.rowsPerImage=lines},.buffer=result->buffer};
        encoder.CopyTextureToBuffer(&from,&to,&picture.size);
        if(extra)encoder.CopyBufferToBuffer(*layers->storage,0,result->buffer,color,extra);
        const auto commands=encoder.Finish();gpu::g_queue.Submit(1,&commands);
        result->future=result->buffer.MapAsync(wgpu::MapMode::Read,0,color+extra,wgpu::CallbackMode::AllowSpontaneous,
            [result,total=color+extra](wgpu::MapAsyncStatus status,wgpu::StringView) {
                if(status==wgpu::MapAsyncStatus::Success)
                    result->bytes=static_cast<const uint8_t*>(result->buffer.GetConstMappedRange(0,total));
                result->done.store(true,std::memory_order_release);
            });
      }catch(...) {
        result->error=std::current_exception();picture_readback={};picture_readback_capacity=0;
        result->done.store(true,std::memory_order_release);
      }
    });
    picture_pending=std::move(result);
    return true;
}
int finish_picture_read(bool wait,GcWiiNativePicture* out) {
    const auto result=picture_pending;
    if(!result || !out)return -1;
    if(!result->done.load(std::memory_order_acquire)) {
        if(!wait)return 0;
        worker::enqueue_work([result] {
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
            while(!result->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now()<deadline) {
                gpu::g_instance.WaitAny(result->future,100000000ull);
                if(!result->done.load(std::memory_order_acquire))std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
        worker::synchronize();
    }
    validate_submission();
    if(result->error)std::rethrow_exception(result->error);
    if(!result->done.load(std::memory_order_acquire) || !result->bytes) {
        drop_picture_read();throw std::runtime_error("Native picture readback failed");
    }
    picture_pending.reset();
    const auto& frame=result->frame;
    const auto* layers=result->owner?result->owner->layers.get():nullptr;
    const uint32_t width=result->width,columns=result->columns,lines=result->lines,pitch=result->pitch;
    const uint64_t color=uint64_t(pitch)*lines;
    const size_t count=size_t(columns)*lines;
    picture_argb.resize(count);
    for(uint32_t y=0;y<lines;y++) {
        const auto* from=reinterpret_cast<const uint32_t*>(result->bytes+size_t(y)*pitch);
        auto* to=picture_argb.data()+size_t(y)*columns;
        for(uint32_t x=0;x<columns;x++)
            to[x]=0xff000000u|(from[x]&0xff00u)|((from[x]&0xffu)<<16)|((from[x]>>16)&0xffu);
    }
    bool scene=false,overlay=false;
    if(layers) {
        const uint32_t center=frame && frame->raster?uint32_t(uint64_t(lines)*frame->raster_width/frame->raster_height):width;
        const uint32_t left=(columns-center)/2;
        const auto* words=reinterpret_cast<const uint32_t*>(result->bytes+color);
        picture_depth.assign(count,0.f);picture_overlay.assign(count,0);
        std::vector<uint32_t> map(center);
        for(uint32_t x=0;x<center;x++)map[x]=uint32_t(uint64_t(x)*layers->columns/center);
        uint32_t low=0xffffffu,high=0;uint64_t marked=0;
        for(uint32_t y=0;y<lines;y++) {
            uint32_t row=uint32_t(uint64_t(y)*layers->lines/lines);
            if(!frame) {
                const auto line=std::min<size_t>(layers->rows-1,size_t(float(y)/layers->yscale+0.5f));
                row=uint32_t(line*layers->lines/layers->rows);
            }
            const auto* from=words+size_t(row)*layers->columns;
            auto* depth=picture_depth.data()+size_t(y)*columns+left;
            auto* mask=picture_overlay.data()+size_t(y)*columns+left;
            for(uint32_t x=0;x<center;x++) {
                const uint32_t word=from[map[x]],value=word&0xffffffu;
                low=std::min(low,value);high=std::max(high,value);
                depth[x]=float(value)*(1.f/16777215.f);
                mask[x]=uint32_t(int32_t(word)>>31);marked+=word>>31;
            }
        }
        scene=high>low;
        overlay=scene && marked && marked*2<=uint64_t(center)*lines;
    }
    worker::enqueue_work([result] {result->buffer.Unmap();});
    *out={columns,lines,scene?GC_WII_NATIVE_PICTURE_SCENE:0u,picture_argb.data(),
        scene?picture_depth.data():nullptr,overlay?picture_overlay.data():nullptr};
    return 1;
}
bool read_picture(uint32_t address,const uint8_t* yuy2,uint32_t width,uint32_t height,uint32_t stride,GcWiiNativePicture* out) {
    return out && begin_picture_read(address,yuy2,width,height,stride) && finish_picture_read(true,out)==1;
}
bool picture_fits(uint32_t width,uint32_t height) {
    wgpu::Limits limits{};gpu::g_device.GetLimits(&limits);
    return width && height && width<=limits.maxTextureDimension2D && height<=limits.maxTextureDimension2D;
}
bool present_picture(const uint32_t* argb,uint32_t width,uint32_t height,uint32_t stride) {
    validate_submission();
    frame_presentation.reset();presentation_shown=false;
    if(!picture_target || picture_target->size.width!=width || picture_target->size.height!=height) {
        // Aurora borrows this descriptor until its queued clear, as above.
        if(picture_target){worker::synchronize();++scanout_joins;}
        auto next=std::make_shared<gpu::TextureWithSampler>();
        next->size={width,height,1};next->format=wgpu::TextureFormat::RGBA8Unorm;
        const wgpu::TextureDescriptor desc{.label="Presented native picture",
            .usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst|wgpu::TextureUsage::CopySrc,
            .size=next->size,.format=next->format};
        next->texture=gpu::g_device.CreateTexture(&desc);next->view=next->texture.CreateView();
        const wgpu::SamplerDescriptor sampler{.magFilter=wgpu::FilterMode::Linear,.minFilter=wgpu::FilterMode::Linear};
        next->sampler=gpu::g_device.CreateSampler(&sampler);picture_target=std::move(next);
    }
    const uint32_t pitch=(width*4+255)&~255u;
    const auto upload=reserve_upload(uint64_t(pitch)*height);
    auto* rgba=static_cast<uint32_t*>(upload->buffer.GetMappedRange(0,uint64_t(pitch)*height));
    if(!rgba)throw std::runtime_error("Native picture upload is not mapped");
    const uint32_t shift=idle_dimming?2:0,keep=idle_dimming?0x3f3f3fu:0xffffffu;
    for(uint32_t y=0;y<height;y++) {
        const auto* from=argb+size_t(y)*stride;auto* to=rgba+size_t(y)*(pitch/4);
        for(uint32_t x=0;x<width;x++) {
            const uint32_t p=(from[x]>>shift)&keep;
            to[x]=0xff000000u|(p&0xff00u)|((p&0xffu)<<16)|(p>>16);
        }
    }
    ++scanout_frames;
    gfx::machine_encode_tail([target=picture_target,upload,pitch](wgpu::CommandEncoder& encoder) {
        try {
            upload->buffer.Unmap();
            const wgpu::TexelCopyBufferInfo from{.layout={.bytesPerRow=pitch,.rowsPerImage=target->size.height},.buffer=upload->buffer};
            const wgpu::TexelCopyTextureInfo to{.texture=target->texture};
            encoder.CopyBufferToTexture(&from,&to,&target->size);
        }catch(...) {record_submission_error();}
    });
    picture_shown=picture_target;
    queue_typed_display(picture_target);
    // The frame above has been submitted when this runs.
    worker::enqueue_work([upload] {recycle_upload(upload);});
    return continue_after_scanout();
}
static void release_picture() {
    // Aurora destroys its own mapped buffers next, which must not meet a
    // completion of the work above: let the GPU finish it first.
    if(picture_target)worker::enqueue_work([] {
        const auto idle=gpu::g_queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
            [](wgpu::QueueWorkDoneStatus,wgpu::StringView) {});
        gpu::g_instance.WaitAny(idle,5000000000ull);
    });
    worker::synchronize();
    picture_capture=false;gfx::machine_picture_capture(false);
    picture_pending.reset();
    picture_buffers={};picture_scene.reset();picture_depth_pipeline={};picture_overlay_pipeline={};
    picture_stock={};picture_target.reset();picture_shown.reset();
    picture_input={};picture_input_capacity=0;picture_readback={};picture_readback_capacity=0;
    picture_argb={};picture_overlay={};picture_depth={};picture_uploads.clear();
}
