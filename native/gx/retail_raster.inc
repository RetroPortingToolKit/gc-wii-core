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
static bool center_layout=false;
static u32 border_vertices=0;
static float border_min_x=1.f;
extern "C" void gcnllr_aurora_retail_center_layout(bool center,u32 vertices,float span) {
    center_layout=center;
    border_vertices=vertices;
    border_min_x=span>1.f ? 1.f/span : 1.f;
    machine_raster_dirty=true;
}
static float frame_projection_x{},frame_projection_y{},corner_frame_scale=1.f;
extern "C" void gcnllr_aurora_retail_corner_frame(float scale) {
    corner_frame_scale=scale;machine_raster_dirty=true;
}
extern "C" void gcnllr_aurora_retail_frame_projection(float x,float y) {
    corner_frame_scale=1.f;frame_projection_x=x;frame_projection_y=y;machine_raster_dirty=true;
}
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
extern "C" bool gcnllr_aurora_scene_capture(u32 address,u32 width,u32 height);
static bool machine_screen_source(bool perspective) {
    const auto& bp=g_gxState.bpRegCache;
    if(perspective && (bp[0x40]&0x10u))return false;
    const u32 last=(bp[0]>>10)&15u;
    for(u32 i=0;i<=last;++i) {
        const u32 order=bp[0x28+i/2]>>((i&1u)*12);
        if(!(order&0x40u))continue;
        const u32 unit=order&7u,bank=(unit&3u)+(unit>=4?0x20u:0u);
        const u32 image=bp[0x88+bank],w=(image&1023u)+1,h=((image>>10)&1023u)+1;
        if(w<80 || w>640)continue;
        // Later blur stages can read a downsampled tile after the GPU
        // copy was materialized. Use the actual XF height for the chain.
        if(!perspective && (w==640 || w==320 || w==160 || w==80)) {
            const auto scale=640/w;
            if((w>=160 && h*scale==480) ||
                std::abs(float(h*scale)-2.f*std::abs(machine_viewport[1]))<=.51f)return true;
        }
        // Retail viewports can be 448 lines. Recognize frame copies from
        // their producer, including the half-size postprocessing surface.
        // Leave world geometry which writes depth in its own projection.
        if(h*640u<400u*w || h*640u>528u*w)continue;
        const u32 address=texture_physical_base(bp[0x94+bank]);
        const bool copied=gcnllr_aurora_scene_capture(address,w,h);
        if(copied)return true;
    }
    return false;
}

// A world mesh can project a copy of the scene back onto itself.
// Its camera was widened, but XF still supplies the original S,T,Q.
// Correct the lookup at uniform upload, before the indirect ripple offset.
// Never write adjusted coordinates back to XF. Paper leaves below use
// a distinct affine mapping because they carry a full view on a curved mesh.
static u32 projected_copy_slots{};
static float leaf_copy_scale=1.f;
extern "C" float gcnllr_retail_leaf_scale() { return leaf_copy_scale; }
static u32 machine_projected_copies(bool leaf) {
    const auto& bp=g_gxState.bpRegCache;
    u32 slots=0;
    for(u32 i=0;i<=((bp[0]>>10)&15u);++i) {
        const u32 order=bp[0x28+i/2]>>((i&1u)*12);
        const u32 coord=(order>>3)&7u;
        if(!(order&0x40u) || coord>=g_gxState.numTexGens)continue;
        const auto& gen=g_gxState.tcgs[coord];
        if(gen.normalize || gen.postMtx!=GX_PTIDENTITY || gen.mtx<GX_TEXMTX0 || gen.mtx>=GX_IDENTITY ||
           g_gxState.vtxDesc[GX_VA_TEX0MTXIDX+coord]!=GX_NONE)continue;
        const u32 unit=order&7u,bank=(unit&3u)+(unit>=4?0x20u:0u);
        const u32 image=bp[0x88+bank],w=(image&1023u)+1,h=((image>>10)&1023u)+1;
        if(leaf) {
            // The rotating surface combines an already widened scene with
            // a separate paper mask. Only the scene uses full viewport UVs.
            if(gen.src!=GX_TG_TEX0 || gen.type!=GX_TG_MTX2x4 ||
               std::abs(float(w)-2.f*std::abs(machine_viewport[0]))>.51f ||
               std::abs(float(h)-2.f*std::abs(machine_viewport[1]))>.51f)continue;
        } else if(gen.src!=GX_TG_POS || gen.type!=GX_TG_MTX3x4 ||
                  !gcnllr_aurora_scene_capture(texture_physical_base(bp[0x94+bank]),w,h))continue;
        slots|=1u<<((gen.mtx-GX_TEXMTX0)/3);
    }
    return slots;
}
extern "C" u32 gcnllr_retail_projected_copies(float* sx,float* sy) {
    *sx=machine_fit_x;*sy=machine_fit_y;
    return projected_copy_slots;
}

static bool gcnllr_projection_perspective() {
    float last;
    std::memcpy(&last,reinterpret_cast<const unsigned char*>(&machine_projection)+15*sizeof(float),sizeof(last));
    return last==0.f;
}
// Work in projected coordinates. Layout panes use a local rectangle and
// an XF transform, while fades often pass the whole rectangle directly.
enum class FrameRole { Center, Screen, Left, Right, Corner, Border, Leaf };
extern "C" int gcnllr_retail_hud_edge(u32,u32,float,float,float,float);
static FrameRole ortho_frame_role(GXVtxFmt fmt,const u8* data,size_t stride,size_t count) {
    constexpr auto center=FrameRole::Center;
    if(!data || !stride || count<4 || count>128)return center;
    // Screen tints can use an indexed position array even when their
    // texture is just a small swatch. Only inspect four-corner draws.
    const auto type=g_gxState.vtxDesc[GX_VA_POS];
    const size_t index_bytes=type==GX_INDEX8?1:type==GX_INDEX16?2:0;
    if(type!=GX_DIRECT && (!index_bytes || count!=4))return center;
    size_t offset=0;
    for(int a=0;a<GX_VA_POS;++a)offset+=g_gxState.vtxDesc[a]!=GX_NONE;
    const auto& pos=g_gxState.vtxFmts[fmt].attrs[GX_VA_POS];
    const size_t unit=pos.type==GX_F32?4:(pos.type==GX_S16 || pos.type==GX_U16)?2:1;
    const bool xyz=pos.cnt==GX_POS_XYZ;
    const size_t coords=unit*(xyz?3:2);
    if(offset+(index_bytes?index_bytes:coords)>stride)return center;
    auto decode=[&](const u8* v) {
        if(unit==4) {
            const u32 bits=u32(v[0])<<24|u32(v[1])<<16|u32(v[2])<<8|u32(v[3]);
            float f;
            std::memcpy(&f,&bits,sizeof(f));
            return f;
        }
        const int n=unit==2?int(v[0])*256+v[1]:v[0];
        return std::ldexp(float(pos.type==GX_S16?int16_t(n):pos.type==GX_S8?int8_t(n):n),-int(pos.frac));
    };
    float left=1e9f,right=-1e9f,bottom=1e9f,top=-1e9f;
    for(size_t i=0;i<count;++i) {
        const u8* vertex=data+i*stride;
        const unsigned idx=g_gxState.vtxDesc[GX_VA_PNMTXIDX]!=GX_NONE ? vertex[0]/3 : g_gxState.currentPnMtx;
        if(idx>=MaxPnMtx)return center;
        float m[3][4];
        std::memcpy(m,&g_gxState.pnMtx[idx].pos,sizeof(m));
        const u8* v=vertex+offset;
        if(index_bytes) {
            const auto& array=g_gxState.arrays[GX_VA_POS];
            const size_t index=index_bytes==1?v[0]:size_t(v[0])*256+v[1];
            const size_t start=index*array.stride;
            if(!array.data || array.le || array.stride<coords ||
               start>array.size || coords>array.size-start)return center;
            v=reinterpret_cast<const u8*>(array.data)+start;
        }
        const float x=decode(v),y=decode(v+unit),z=xyz?decode(v+unit*2):0.f;
        auto eye=[&](int a){return m[a][0]*x+m[a][1]*y+m[a][2]*z+m[a][3];};
        const float u=eye(0)*machine_projection.m0[0]+machine_projection.m0[3];
        const float t=eye(1)*machine_projection.m1[1]+machine_projection.m1[3];
        if(!std::isfinite(u) || !std::isfinite(t))return center;
        left=std::min(left,u);right=std::max(right,u);
        bottom=std::min(bottom,t);top=std::max(top,t);
    }
    if(index_bytes) {
        if(left<=-.987f && right>=.987f && bottom<=-.987f && top>=.987f)
            return FrameRole::Screen;
        return center;
    }
    // A post-processing pass may build the next texture in one corner
    // of the EFB. Its coordinates and clip rectangle belong to that tile.
    const auto& bp=g_gxState.bpRegCache;
    const u32 order=bp[0x28];
    if(left<=-.987f && top>=.987f && std::abs(bottom+right)<.025f &&
       (std::abs(right)<.025f || std::abs(right+.5f)<.025f || std::abs(right+.75f)<.025f))
        return FrameRole::Screen;
    // A screen-wide horizontal bar must reach the sides even when it
    // covers only part of the height (letterboxing and vertical wipes).
    if(left<=-.987f && right>=.987f && (machine_fit_y==1.f || (bottom<=-.987f && top>=.987f)))
        return FrameRole::Screen;
    // A composite menu can span several draws. Keep its slices, labels
    // and hit targets in one coordinate system, including the end caps.
    if(center_layout) {
        if(!border_vertices) {
            if(machine_fit_x<1.f && (order&0x40u) && right>left && top>bottom &&
               machine_ui_scale_x==1.f && machine_view_scale==1.f) {
                const u32 unit=order&7u,bank=(unit&3u)+(unit>=4?0x20u:0u);
                const u32 img=bp[0x88+bank];
                const int edge=gcnllr_retail_hud_edge((img&1023)+1,((img>>10)&1023)+1,
                                                       left,right,bottom,top);
                if(edge)return edge<0 ? FrameRole::Left : FrameRole::Right;
            }
            return center;
        }
        // A caption can split into several glyph runs. Anchor the runs
        // by their shared baseline origin, never by the first/last glyph.
        if(g_gxState.currentPnMtx<MaxPnMtx) {
            float m[3][4];
            std::memcpy(m,&g_gxState.pnMtx[g_gxState.currentPnMtx].pos,sizeof(m));
            if(m[1][1]<0.f && std::abs(m[0][3]*machine_projection.m0[0]+machine_projection.m0[3])<.01f)
                return center;
        }
    }
    // Compact side prompts can sit halfway up a vertical edge. Require
    // their full bounds near the margin so middle-screen layouts stay put.
    const bool side=left>.64f || right<-.64f;
    // Only translate compact edge panes. Do not relocate the center
    // reticle, world-space markers, or a layout with explicit framing.
    if(!(order&0x40u) || right<=left || top<=bottom || machine_fit_x>=1.f || machine_ui_scale_x!=1.f || machine_view_scale!=1.f ||
       (g_gxState.bpRegCache[0x40]&0x11u) || right-left>.45f || top-bottom>.55f ||
       (!side && bottom<.36f && top>-.36f) || left< -1.12f || right>1.12f)return center;
    return right<-.45f ? FrameRole::Left : left>.45f ? FrameRole::Right : center;
}
static void machine_raster(const u8* data=nullptr,size_t stride=0,GXVtxFmt fmt=GX_VTXFMT0,size_t count=0) {
    if(!machine_viewport_valid || !machine_projection_valid)return;
    const auto depth=machine_constant_depth();
    static FrameRole prior_role=FrameRole::Center;
    const bool perspective_input=gcnllr_projection_perspective();
    const bool full_view=(machine_fit_x!=1.f || machine_fit_y!=1.f) &&
                   std::abs(machine_viewport[0])>=300.f && std::abs(machine_viewport[1])>=200.f;
    auto role=FrameRole::Center;
    if(full_view) {
        if(machine_screen_source(perspective_input))role=FrameRole::Screen;
        else if(!perspective_input)role=ortho_frame_role(fmt,data,stride,count);
        // Borders can share the world camera. A flat border is one
        // transparent mesh. During a turn the same frame can be drawn
        // as opaque, separately rotating leaves with two texture inputs.
        if(perspective_input && border_vertices && count && count<=border_vertices &&
           g_gxState.vtxDesc[GX_VA_POS]!=GX_DIRECT && g_gxState.currentPnMtx<MaxPnMtx) {
            const auto& bp=g_gxState.bpRegCache;
            const bool depth_write=(bp[0x40]&0x10u)!=0;
            const bool flat=!depth_write && count==border_vertices;
            const bool leaf=depth_write && !(bp[0x41]&3u) &&
                (bp[0x28]&0x40040u)==0x40040u && (bp[0x28]&7u)!=((bp[0x28]>>12)&7u);
            // The thin untextured edge follows the last leaf. Its pivot
            // travels with the free edge, not with the center of the book.
            const bool edge=prior_role==FrameRole::Leaf && depth_write && count==4 &&
                !(bp[0x41]&3u) && !(bp[0x28]&0x40040u);
            if(edge)role=FrameRole::Border;
            else if(flat || leaf) {
                float m[3][4];
                std::memcpy(m,&g_gxState.pnMtx[g_gxState.currentPnMtx].pos,sizeof(m));
                // Camera motion leaves rounding noise in eye space. Test
                // the pivot in projected pixels. Leaves rotate about Y,
                // so their horizontal basis changes throughout the turn.
                const float depth=-m[2][3];
                const float x=std::abs(m[0][3]*machine_projection.m0[0]*machine_viewport[0]);
                const float y=std::abs(m[1][3]*machine_projection.m1[1]*machine_viewport[1]);
                if(depth>0.f && x<depth && y<depth && std::abs(m[1][1]-1.f)<.001f &&
                   (leaf || std::abs(m[0][0]-1.f)<.001f))
                    role=leaf ? FrameRole::Leaf : FrameRole::Border;
            }
        }
        // An indexed frame mesh has its own perspective camera. Cover
        // the viewport without resizing the direct glyphs and crosshair
        // that share its camera. Unspecified cameras retain scene fit.
        if(perspective_input && frame_projection_x>0.f &&
           std::abs(machine_projection.m0[0]-frame_projection_x)<.001f &&
           std::abs(machine_projection.m1[1]-frame_projection_y)<.001f &&
           g_gxState.vtxDesc[GX_VA_POS]!=GX_DIRECT)role=FrameRole::Screen;
    }
    // Keep the whole alternate overlay in one coordinate space. Its
    // direct glyphs and indexed backing use the same camera.
    if(corner_frame_scale<1.f && perspective_input && frame_projection_x>0.f &&
       std::abs(machine_viewport[0])>=300.f && std::abs(machine_viewport[1])>=200.f &&
       std::abs(machine_projection.m0[0]-frame_projection_x)<.001f &&
       std::abs(machine_projection.m1[1]-frame_projection_y)<.001f)role=FrameRole::Corner;
    const float paper_scale=std::max(machine_fit_x,border_min_x);
    const bool leaf=role==FrameRole::Leaf && paper_scale<1.f;
    const u32 copies=full_view && perspective_input && (role==FrameRole::Center || leaf) ?
        machine_projected_copies(leaf):0;
    const float uv_scale=leaf && copies ? paper_scale : 1.f;
    if(copies!=projected_copy_slots || uv_scale!=leaf_copy_scale) {
        leaf_copy_scale=uv_scale;
        projected_copy_slots=copies;
        g_gxState.stateDirty=true;
    }
    if(role!=prior_role){prior_role=role;machine_raster_dirty=true;}
    const float anchor=(role==FrameRole::Left || role==FrameRole::Corner)?-1.f:role==FrameRole::Right?1.f:0.f;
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
    if(role==FrameRole::Corner) {
        for(unsigned i=0;i<4;++i) {
            const float offset=(1.f-corner_frame_scale)*projection[3][i];
            projection[0][i]=corner_frame_scale*projection[0][i]-offset;
            projection[1][i]=corner_frame_scale*projection[1][i]+offset;
        }
    }
    const bool fit=full_view && role!=FrameRole::Screen;
    const bool perspective=projection[3][3]==0.f;
    if(fit) {
        const float sx=(role==FrameRole::Border || role==FrameRole::Leaf) ? paper_scale : machine_fit_x;
        for(unsigned i=0;i<4;++i)
            projection[0][i]=sx*projection[0][i]+(1.f-sx)*anchor*projection[3][i];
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
        if(left>0 || right<640)clip(left,right,640,machine_fit_x,anchor,ui_left,ui_right);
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
