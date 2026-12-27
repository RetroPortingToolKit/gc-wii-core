// SPDX-License-Identifier: MIT
// Included inside Aurora's selected retail command processor namespace.
// Retain the original XF projection/viewport, then own raster mapping once
// when their inputs or wrapped scissor change. Host viewport stays in bounds.
static float machine_viewport[6]{};
static decltype(g_gxState.proj) machine_projection;
static decltype(g_gxState.logicalViewport) machine_raster_viewport;
static decltype(g_gxState.logicalScissor) machine_raster_scissor;
static bool machine_viewport_valid{},machine_projection_valid{},machine_raster_dirty=true;
static float machine_view_scale=1.f,machine_view_anchor_x=0.f,machine_view_anchor_y=0.f;
static float machine_ui_scale_x=1.f,machine_ui_scale_y=1.f,machine_ui_anchor_x=0.f,machine_ui_anchor_y=0.f;

// Expand the visible clip volume of the full-size scene. Smaller viewports
// supply textures (shadow maps, etc.) and keep their own coordinates.
static float machine_fit_x=1.f,machine_fit_y=1.f;
extern "C" void gcnllr_aurora_retail_fit(float x,float y) {
    if(machine_fit_x==x && machine_fit_y==y)return;
    machine_fit_x=x;machine_fit_y=y;machine_raster_dirty=true;
}

// UI framing is in full EFB coordinates, independent of the legacy local
// viewport framing used by split-screen. Its clipping follows its geometry.
extern "C" void gcnllr_aurora_retail_ui_transform(float sx,float sy,float ax,float ay) {
    if(machine_ui_scale_x==sx && machine_ui_scale_y==sy &&
       machine_ui_anchor_x==ax && machine_ui_anchor_y==ay)return;
    machine_ui_scale_x=sx;machine_ui_scale_y=sy;
    machine_ui_anchor_x=ax;machine_ui_anchor_y=ay;machine_raster_dirty=true;
}

extern "C" void gcnllr_aurora_retail_view_framing(float scale,float anchor_x,float anchor_y) {
    machine_view_scale=scale;
    machine_view_anchor_x=anchor_x;
    machine_view_anchor_y=anchor_y;
    machine_raster_dirty=true;
}

// GX clears can write depth through the last TEV stage with ZT_REPLACE.
// A single solid Z24X8 tile has one depth regardless of UV. Set both
// viewport endpoints to it so clipping still uses the original projection.
// Read the current tile on each such draw: RAM can change without BP writes.
static u32 texture_physical_base(u32 reg);
static std::optional<float> machine_constant_depth() {
    const auto& bp=g_gxState.bpRegCache;
    if((bp[0xf5]&15u)!=10u || g_gxState.zCompLocBeforeTex)return {};
    const u32 last=(bp[0]>>10)&15u;
    const u32 order=bp[0x28+last/2]>>((last&1u)*12);
    if(!(order&0x40u))return {};
    const u32 unit=order&7u;
    const u32 bank=(unit&3u)+(unit>=4 ? 0x20u : 0u);
    // One 4x4 RGBA8 tile, no mipmap sampling, identity texture swap.
    if((bp[0x88+bank]&0xffffffu)!=0x600c03u || (bp[0x80+bank]&0x60u))return {};
    const u32 swap=(bp[0xc1+2*last]>>2)&3u;
    if((bp[0xf6+2*swap]&15u)!=4u || (bp[0xf7+2*swap]&15u)!=14u)return {};
    const void* data=nullptr;
    u32 available=0;
    if(!recomp::resolve_guest_address(texture_physical_base(bp[0x94+bank]),64,
        recomp::AddressSpace::Physical,recomp::ResourceKind::Texture,&data,&available))return {};
    gcnllr_aurora_retail_observe(data,64);
    const auto* tile=static_cast<const u8*>(data);
    for(unsigned i=2;i<32;i+=2)
        if(tile[i+1]!=tile[1] || tile[32+i]!=tile[32] || tile[33+i]!=tile[33])return {};
    const u32 depth=(u32(tile[1])<<16)|(u32(tile[32])<<8)|tile[33];
    return float((depth+bp[0xf4])&0xffffffu)/16777215.f;
}

// A full-frame feedback texture already contains the expanded scene.
// Mapping it to the centered HUD rectangle applies the correction twice.
static bool machine_screen_source() {
    const auto& bp=g_gxState.bpRegCache;
    const u32 last=(bp[0]>>10)&15u;
    for(u32 i=0;i<=last;++i) {
        const u32 order=bp[0x28+i/2]>>((i&1u)*12);
        if(!(order&0x40u))continue;
        const u32 unit=order&7u,bank=(unit&3u)+(unit>=4?0x20u:0u);
        const u32 image=bp[0x88+bank],w=(image&1023u)+1,h=((image>>10)&1023u)+1;
        if(w>=160 && w<=640 && 640%w==0 && 480u*w==640u*h)return true;
    }
    return false;
}

static void machine_raster() {
    if(!machine_viewport_valid || !machine_projection_valid)return;
    const auto depth=machine_constant_depth();
    static bool prior_screen;
    const bool screen=(machine_fit_x!=1.f || machine_fit_y!=1.f) && machine_screen_source();
    if(screen!=prior_screen){prior_screen=screen;machine_raster_dirty=true;}
    if(!machine_raster_dirty && !depth) {
        // Typed host draws share the command encoder but own their raster.
        // The original machine inputs did not change, so restore the already
        // derived raster rather than leaving a native GUI/J3D viewport active.
        if(g_gxState.logicalViewport!=machine_raster_viewport)set_logical_viewport(machine_raster_viewport);
        if(g_gxState.logicalScissor!=machine_raster_scissor)set_logical_scissor(machine_raster_scissor);
        return;
    }
    // A draw following ZT_REPLACE must restore the XF viewport.
    machine_raster_dirty=depth.has_value();
    const auto& bp=g_gxState.bpRegCache;
    const auto origin=gcnllr::raster_origin(machine_viewport,bp[0x20],bp[0x21],bp[0x59]);
    float projection[4][4],viewport[6];
    static_assert(sizeof(projection)==sizeof(machine_projection));
    std::memcpy(projection,&machine_projection,sizeof(projection));
    if(machine_view_scale!=1.f) {
        const float offset=1.f-machine_view_scale;
        for(unsigned i=0;i<4;++i) {
            projection[0][i]=machine_view_scale*projection[0][i]+offset*machine_view_anchor_x*projection[3][i];
            projection[1][i]=machine_view_scale*projection[1][i]+offset*machine_view_anchor_y*projection[3][i];
        }
    }
    std::memcpy(viewport,machine_viewport,sizeof(viewport));
    gcnllr::remap_raster_viewport(projection,viewport,origin,640,480);
    for(unsigned i=0;i<4;++i) {
        if(machine_ui_scale_x!=1.f)
            projection[0][i]=machine_ui_scale_x*projection[0][i]+(1.f-machine_ui_scale_x)*machine_ui_anchor_x*projection[3][i];
        if(machine_ui_scale_y!=1.f)
            projection[1][i]=machine_ui_scale_y*projection[1][i]+(1.f-machine_ui_scale_y)*machine_ui_anchor_y*projection[3][i];
    }
    const bool fit=(!screen || projection[3][3]==0.f) && (machine_fit_x!=1.f || machine_fit_y!=1.f) &&
                   std::abs(machine_viewport[0])>=300.f && std::abs(machine_viewport[1])>=200.f;
    const bool perspective=projection[3][3]==0.f;
    if(fit) {
        for(float& c:projection[0])c*=machine_fit_x;
        for(float& c:projection[1])c*=machine_fit_y;
    }
    // GX applies the viewport scale before saturating the resulting Z.
    // A negative near endpoint pulls decals forward. WebGPU only accepts
    // endpoints in [0,1], so fold that extra range into GX clip Z ([-w,0])
    // before Aurora converts to the host convention. Keep constant Z overrides.
    if(!depth && viewport[5]>0.f && viewport[5]<=16777216.f && viewport[2]>viewport[5]) {
        const float scale=viewport[2]/viewport[5];
        for(float& component:projection[2])component*=scale;
    }
    std::memcpy(&g_gxState.proj,projection,sizeof(projection));
    const int left=std::clamp(int((bp[0x20]>>12)&2047)-origin.x,0,640);
    const int top=std::clamp(int(bp[0x20]&2047)-origin.y,0,480);
    const int right=std::clamp(int((bp[0x21]>>12)&2047)+1-origin.x,left,640);
    const int bottom=std::clamp(int(bp[0x21]&2047)+1-origin.y,top,480);
    int ui_left=left,ui_right=right,ui_top=top,ui_bottom=bottom;
    auto clip=[](int a,int b,int size,float scale,float anchor,int& out_a,int& out_b) {
        if(scale==1.f)return;
        const float shift=(1.f-scale)*(anchor+1.f)*float(size)*.5f;
        out_a=std::clamp(int(std::floor(scale*a+shift)),0,size);
        out_b=b==a ? out_a : std::clamp(int(std::ceil(scale*b+shift)),out_a,size);
    };
    clip(left,right,640,machine_ui_scale_x,machine_ui_anchor_x,ui_left,ui_right);
    clip(top,bottom,480,machine_ui_scale_y,machine_ui_anchor_y,ui_top,ui_bottom);
    // A full-scene scissor must not clip the newly exposed geometry.
    // Keep smaller panel and mask rectangles registered to their contents.
    if(fit && !perspective) {
        if(left>0 || right<640)clip(left,right,640,machine_fit_x,0.f,ui_left,ui_right);
        if(top>0 || bottom<480)clip(top,bottom,480,machine_fit_y,0.f,ui_top,ui_bottom);
    }
    set_logical_scissor({ui_left,ui_top,ui_right-ui_left,ui_bottom-ui_top});
    set_logical_viewport({0,0,640,480,
        depth.value_or(gcnllr::normalized_viewport_depth(machine_viewport[5]-machine_viewport[2])),
        depth.value_or(gcnllr::normalized_viewport_depth(machine_viewport[5]))});
    machine_raster_viewport=g_gxState.logicalViewport;
    machine_raster_scissor=g_gxState.logicalScissor;
    g_gxState.stateDirty=true;
}
