// SPDX-License-Identifier: MIT
constexpr uint32_t gx_checkpoint_magic=0x31584647u;
struct GxCheckpointHeader {
    uint32_t magic, width, height, frontend_size, core_size;
};
using BpSeenBytes=std::array<uint8_t,256>;

#if GCNLLR_RETAIL_PIPELINE
extern "C" void gcnllr_retail_save_registers(std::vector<uint8_t>*);
extern "C" bool gcnllr_retail_load_registers(const uint8_t*,size_t);
#endif

bool checkpoint_supported() {
    return initialized && !fifo_worker &&
#if GCNLLR_RETAIL_PIPELINE
           !GCNLLR_ASYNC_COPIES &&
#else
           !config.own_copy &&
#endif
           !failed.load() &&
           gcnllr::gpu_bridge::checkpoint_efb_supported();
}

int capture_checkpoint(void** data,size_t* size) {
    if (!data || !size) return 0;
    *data=nullptr;
    *size=0;
    if (!checkpoint_supported() || !drain()) return 0;
    try {
#if GCNLLR_RETAIL_PIPELINE
        auto fifo_state=frontend->checkpoint();
        fifo_state.push_back(1); // distinguish an empty carry from an absent chunk
        std::vector<uint8_t> core_state;
        gcnllr_retail_save_registers(&core_state);
#else
        const auto fifo_state=frontend->save_state();
        const auto core_state=sink->core.save_state();
#endif
        const auto image=gcnllr::gpu_bridge::capture_efb();
        if (fifo_state.empty() || core_state.empty() || fifo_state.size()>UINT32_MAX ||
            core_state.size()>UINT32_MAX) return 0;
        const GxCheckpointHeader header{gx_checkpoint_magic,image.width,image.height,
            uint32_t(fifo_state.size()),uint32_t(core_state.size())};
        BpSeenBytes seen;
        std::copy(sink->bp_seen.begin(),sink->bp_seen.end(),seen.begin());

        const size_t depth_bytes=image.native_depth.size()*sizeof(uint32_t);
        const size_t bytes=sizeof(header)+sizeof(sink->bp)+seen.size()+fifo_state.size()+
                           core_state.size()+image.rgba.size()+depth_bytes;
        auto* output=static_cast<uint8_t*>(std::malloc(bytes));
        if (!output) return 0;
        auto* at=output;
        const auto append=[&at](const void* from,size_t count) {
            std::memcpy(at,from,count);
            at+=count;
        };
        append(&header,sizeof(header));
        append(sink->bp.data(),sizeof(sink->bp));
        append(seen.data(),seen.size());
        append(fifo_state.data(),fifo_state.size());
        append(core_state.data(),core_state.size());
        append(image.rgba.data(),image.rgba.size());
        append(image.native_depth.data(),depth_bytes);
        *data=output;
        *size=bytes;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"[native-gx] checkpoint capture failed: %s\n",e.what());
        return 0;
    }
}

int restore_checkpoint(const void* data,size_t size) {
    constexpr size_t prefix=sizeof(GxCheckpointHeader)+sizeof(MachineSink::bp)+sizeof(BpSeenBytes);
    if (!data || size<prefix || !checkpoint_supported()) return 0;
    const auto* bytes=static_cast<const uint8_t*>(data);
    GxCheckpointHeader header;
    std::memcpy(&header,bytes,sizeof(header));
    const auto width=header.width,height=header.height;
    const uint64_t pixels=uint64_t(width)*height;
    if (header.magic!=gx_checkpoint_magic || !header.frontend_size || !header.core_size ||
        !gcnllr::wide_target::display_scale(width,height,gcnllr::efb_width,gcnllr::efb_height) ||
        pixels>(size-prefix)/(2*sizeof(uint32_t))) return 0;
    const size_t pixel_count=size_t(pixels);
    const size_t plane_size=pixel_count*sizeof(uint32_t);
    if (uint64_t(prefix)+header.frontend_size+header.core_size+uint64_t(plane_size)*2!=size) return 0;

    try {
        const auto* at=bytes+sizeof(header);
        auto restored_sink=std::make_unique<MachineSink>();
        std::memcpy(restored_sink->bp.data(),at,sizeof(restored_sink->bp));
        at+=sizeof(restored_sink->bp);
        for (auto& present:restored_sink->bp_seen) {
            if (*at>1u) return 0;
            present=*at++!=0;
        }
#if GCNLLR_RETAIL_PIPELINE
        if(header.frontend_size>16u*1024u*1024u+1u || at[header.frontend_size-1]!=1)return 0;
        std::vector<uint8_t> carry(at,at+header.frontend_size-1);
        const auto* registers=at+header.frontend_size;
        at=registers+header.core_size;
#else
        auto restored_frontend=std::make_unique<RetailGxFrontend>(resolver);
        restored_frontend->set_packet_drain_enabled(true);
        restored_sink->core.set_guest_resolver(&resolver);
        restored_sink->core.set_plan_observer(plan,nullptr);
        restored_sink->core.set_copy_observer(copy,nullptr);
        if (!restored_frontend->load_state(at,header.frontend_size)) return 0;
        at+=header.frontend_size;
        if (!restored_sink->core.load_state(at,header.core_size)) return 0;
        at+=header.core_size;
#endif
        gcnllr::gpu_bridge::EfbCheckpoint image;
        image.width=width;
        image.height=height;
        image.rgba.assign(at,at+plane_size);
        at+=plane_size;
        image.native_depth.resize(pixel_count);
        std::memcpy(image.native_depth.data(),at,plane_size);
        if (!drain() || !gcnllr::gpu_bridge::restore_efb(std::move(image))) return 0;
#if GCNLLR_RETAIL_PIPELINE
        // Fresh process only. The machine has materialized resident copies into
        // MEM1. Resolve array and palette addresses against the new memory map.
        if(!gcnllr_retail_load_registers(registers,header.core_size))return 0;
        frontend->restore_checkpoint(std::move(carry));
        sink->bp=restored_sink->bp;sink->bp_seen=restored_sink->bp_seen;
        retail_texture_ids.clear();
        color_peek_generation=depth_peek_generation=0;
#else
        sink=std::move(restored_sink);
        frontend=std::move(restored_frontend);
        aurora::gfx::gxcore::reset_texture_cache();
#endif
        invalidate_memory_observations();
        ++efb_generation;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"[native-gx] checkpoint restore failed: %s\n",e.what());
        return 0;
    }
}

const GcnllrNativeGxCheckpointApi checkpoint_api{capture_checkpoint,restore_checkpoint,std::free};
