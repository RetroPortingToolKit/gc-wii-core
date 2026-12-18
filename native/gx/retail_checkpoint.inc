// SPDX-License-Identifier: MIT
// Same-process logical decoder state. Referenced texture handles retain their
// resources; staging ranges and prepared geometry are rebuilt after restore.
struct MachineRetailCheckpoint {
    decltype(g_gxState) gx;
    decltype(machine_cp) cp;
    decltype(machine_cp_valid) cp_valid;
    decltype(machine_bp_valid) bp_valid;
#if GCNLLR_RETAIL_GENERAL_FALLBACK
    gxruntime::gxcore::CachedVertexAttrs fallback_cached;
#endif
    std::array<float,6> viewport;
    decltype(machine_projection) projection;
    decltype(machine_overlay) overlay;
    float split,shift,scale,anchor_x,anchor_y;
    float ui_scale_x,ui_scale_y,ui_anchor_x,ui_anchor_y;
    bool viewport_valid,projection_valid;
};

extern "C" void* gcnllr_aurora_retail_capture() {
    if(s_display_list_depth)throw std::runtime_error("Retail capture inside a display list");
    machine_flush_batch();
    auto checkpoint=std::make_unique<MachineRetailCheckpoint>();
    checkpoint->gx=g_gxState;checkpoint->cp=machine_cp;
    checkpoint->cp_valid=machine_cp_valid;checkpoint->bp_valid=machine_bp_valid;
#if GCNLLR_RETAIL_GENERAL_FALLBACK
    checkpoint->fallback_cached=machine_fallback_cached;
#endif
    std::copy(std::begin(machine_viewport),std::end(machine_viewport),checkpoint->viewport.begin());
    checkpoint->projection=machine_projection;checkpoint->overlay=machine_overlay;
    checkpoint->split=machine_overlay_split_x;checkpoint->shift=machine_overlay_shift_x;
    checkpoint->scale=machine_view_scale;checkpoint->anchor_x=machine_view_anchor_x;
    checkpoint->anchor_y=machine_view_anchor_y;
    checkpoint->ui_scale_x=machine_ui_scale_x;checkpoint->ui_scale_y=machine_ui_scale_y;
    checkpoint->ui_anchor_x=machine_ui_anchor_x;checkpoint->ui_anchor_y=machine_ui_anchor_y;
    checkpoint->viewport_valid=machine_viewport_valid;checkpoint->projection_valid=machine_projection_valid;
    return checkpoint.release();
}

extern "C" void gcnllr_aurora_retail_restore(const void* data) {
    const auto& checkpoint=*static_cast<const MachineRetailCheckpoint*>(data);
    // Allocate all copies before replacing logical state.
    auto gx=checkpoint.gx;
    for(auto& array:gx.arrays)array.cachedRange={};
    gcnllr_aurora_retail_reset();
    g_gxState=std::move(gx);g_gxState.stateDirty=true;
    machine_cp=checkpoint.cp;machine_cp_valid=checkpoint.cp_valid;machine_bp_valid=checkpoint.bp_valid;
#if GCNLLR_RETAIL_GENERAL_FALLBACK
    machine_fallback_cached=checkpoint.fallback_cached;
#endif
    std::copy(checkpoint.viewport.begin(),checkpoint.viewport.end(),std::begin(machine_viewport));
    machine_projection=checkpoint.projection;machine_overlay=checkpoint.overlay;
    machine_overlay_split_x=checkpoint.split;machine_overlay_shift_x=checkpoint.shift;
    machine_view_scale=checkpoint.scale;machine_view_anchor_x=checkpoint.anchor_x;machine_view_anchor_y=checkpoint.anchor_y;
    machine_ui_scale_x=checkpoint.ui_scale_x;machine_ui_scale_y=checkpoint.ui_scale_y;
    machine_ui_anchor_x=checkpoint.ui_anchor_x;machine_ui_anchor_y=checkpoint.ui_anchor_y;
    machine_viewport_valid=checkpoint.viewport_valid;machine_projection_valid=checkpoint.projection_valid;
    machine_raster_dirty=true;
}
extern "C" void gcnllr_aurora_retail_release(void* data) {delete static_cast<MachineRetailCheckpoint*>(data);}

// A disk checkpoint must not carry cached GPU handles, host pointers or
// pending batches. Keep the decoded numeric state and rebind guest addresses
// after the owner installs MEM1 in the fresh process.
template<class Transfer>
static void machine_disk_registers(MachineRetailCheckpoint& c,Transfer transfer) {
    auto& x=c.gx;
    transfer(c.cp,c.cp_valid,c.bp_valid,c.viewport,c.projection,c.overlay,
        c.split,c.shift,c.scale,c.anchor_x,c.anchor_y,c.ui_scale_x,c.ui_scale_y,
        c.ui_anchor_x,c.ui_anchor_y,c.viewport_valid,c.projection_valid);
#if GCNLLR_RETAIL_GENERAL_FALLBACK
    transfer(c.fallback_cached);
#endif
    transfer(x.pnMtx,x.currentPnMtx,x.proj,x.projType,x.fog,x.cullMode,x.lineWidth,x.pointSize,
        x.lineTexOffset,x.pointTexOffset,x.lineHalfAspect,x.blendMode,x.blendFacSrc,x.blendFacDst,
        x.blendOp,x.depthFunc,x.clearColor,x.clearDepth,x.pixelFmt,x.zFmt,
        x.zCompLocBeforeTex,x.dstAlpha,x.alphaCompare,x.colorRegs,x.kcolors,x.colorChannelConfig,
        x.colorChannelState,x.lights,x.tevStages,x.loadedTextureTlutValid,x.loadedTextureTlutTmemOffsets,
        x.loadedTextureTlutFormats,x.viewportPolicy,x.logicalViewport,x.renderViewport,x.logicalScissor,
        x.renderScissor,x.texMtxs,x.ptTexMtxs,x.tcgs,x.texCoordScales,x.vtxDesc,x.vtxFmts,x.tevSwapTable,
        x.indStages,x.indTexMtxs,x.texCopySrc,x.texCopyFmt,x.texCopyDstWidth,x.texCopyDstHeight,
        x.texCopyDstWide,x.texCopyDestPhysical,x.depthCompare,x.depthUpdate,x.colorUpdate,x.alphaUpdate,
        x.numChans,x.numIndStages,x.numTevStages,x.numTexGens,x.bpRegCache,x.xfRegCache,
        x.frontOffset,x.frontScale,x.backOffset,x.backScale,x.clamp);
    for(auto& palette:x.loadedTmemTluts)transfer(palette.tlut,palette.loadTlut0);
}

extern "C" void gcnllr_retail_save_registers(std::vector<uint8_t>* out) {
    std::unique_ptr<MachineRetailCheckpoint> saved(
        static_cast<MachineRetailCheckpoint*>(gcnllr_aurora_retail_capture()));
    const auto put=[&]<class T>(const T& value) {
        static_assert(std::is_trivially_destructible_v<T> && !std::is_pointer_v<T>);
        const auto* p=reinterpret_cast<const uint8_t*>(&value);
        out->insert(out->end(),p,p+sizeof(T));
    };
    machine_disk_registers(*saved,[&](auto&... fields){(put(fields),...);});
}

extern "C" bool gcnllr_retail_load_registers(const uint8_t* p,size_t size) {
    auto c=std::make_unique<MachineRetailCheckpoint>();
    const auto get=[&](auto& value) {
        if(size<sizeof(value))throw std::runtime_error("Short retail registers");
        std::memcpy(&value,p,sizeof(value));p+=sizeof(value);size-=sizeof(value);
    };
    machine_disk_registers(*c,[&](auto&... fields){(get(fields),...);});
    if(size || c->gx.numTevStages>c->gx.tevStages.size() || c->gx.numIndStages>c->gx.indStages.size() ||
       c->gx.numTexGens>c->gx.tcgs.size() || c->gx.numChans>2)return false;
    gcnllr_aurora_retail_restore(c.get());
    auto& x=g_gxState;
    for(unsigned i=0xa0;i<0xc0;++i)if(c->cp_valid[i]) {
        machine_cp_valid[i]=false;handle_cp(static_cast<u8>(i),c->cp[i],true);
    }
    for(auto& palette:c->gx.loadedTmemTluts)if(palette.tlut) {
        x.bpRegCache[0x64]=palette.loadTlut0;
        resolve_tlut_load_from_bp(palette.tlut);
    }
    x.bpRegCache[0x64]=c->gx.bpRegCache[0x64];
    x.bpRegCache[0xfe]=0xffffff;
    for(unsigned i=0x80;i<0xc0;++i)if(c->bp_valid[i] && decode_tex_bp_reg(i).has_value()) {
        machine_bp_valid[i]=false;handle_bp((i<<24)|(c->gx.bpRegCache[i]&0xffffff),true);
    }
    x.bpRegCache[0xfe]=c->gx.bpRegCache[0xfe];
    x.clearVtxSizeCache();x.stateDirty=true;machine_raster_dirty=true;
    return true;
}
