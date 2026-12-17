// SPDX-License-Identifier: MIT
// Cold draws only: borrow the existing native vertex/material planner and
// general shader. The retail command owner remains authoritative. Its live
// GPU textures, mapped raster and frame packet remain the draw's owners.
static gxruntime::gxcore::GxCoreState machine_fallback_state;
static gxruntime::gxcore::CachedVertexAttrs machine_fallback_cached;
static bool machine_fallback_state_ready{};
// TEV/konst colour words last replayed into machine_fallback_state (BP
// 0xE0-0xE7, TEV bank then konst bank); invalid until the first replay.
static std::array<u32,16> machine_fallback_colors{};
static bool machine_fallback_colors_valid{};
static void machine_fallback_bp(u32 reg,u32 value) {
  if(machine_fallback_state_ready)
    machine_fallback_state.apply({gxruntime::aurora_recomp::RenderStateKind::BpReg,reg,value});
}
static void machine_reset_fallback() {
  machine_fallback_state_ready=false;
  machine_fallback_colors_valid=false;
  machine_fallback_state.reset();
  machine_fallback_cached={};
}
static const u8* machine_fallback_vertices{};
static size_t machine_fallback_vertex_bytes{};
static const u8* machine_fallback_indices{};
static size_t machine_fallback_index_bytes{};
static void (*machine_fallback_prepare)(){};
static const u8* machine_fallback_last_vertex{};

struct MachineFallbackScope {
  const u8* vertices = machine_fallback_vertices;
  size_t vertex_bytes = machine_fallback_vertex_bytes;
  const u8* indices = machine_fallback_indices;
  size_t index_bytes = machine_fallback_index_bytes;
  void (*prepare)() = machine_fallback_prepare;
  const u8* last_vertex=machine_fallback_last_vertex;
  MachineFallbackScope(const u8* v, size_t vb, const u8* i, size_t ib, void (*p)() = nullptr,
                       const u8* last=nullptr) {
    machine_fallback_vertices = v; machine_fallback_vertex_bytes = vb;
    machine_fallback_indices = i; machine_fallback_index_bytes = ib;
    machine_fallback_prepare = p;
    machine_fallback_last_vertex=last;
  }
  ~MachineFallbackScope() {
    machine_fallback_vertices = vertices; machine_fallback_vertex_bytes = vertex_bytes;
    machine_fallback_indices = indices; machine_fallback_index_bytes = index_bytes;
    machine_fallback_prepare = prepare;
    machine_fallback_last_vertex=last_vertex;
  }
};

// Keep the native decoder's last N/B/T values even when the specialized draw
// is ready. Only the last vertex is needed; no complete CPU draw decode is
// added to the normal rendering path. Missing normal uses the specialized
// shader's explicit default; missing B/T retains the last decoded NBT bank.
static void machine_update_fallback_cached(const PipelineConfig& config,u16 count) {
  const auto& attr=config.shaderConfig.attrs[GX_VA_NRM];
  if((!machine_fallback_vertices && !machine_fallback_last_vertex) || !count || attr.attrType==GX_NONE)return;
  const u32 scalar=attr.compType==GX_F32 ? 4u : attr.compType==GX_S16 || attr.compType==GX_U16 ? 2u : 1u;
  const auto* vertex=machine_fallback_last_vertex;
  if(!vertex) {
    if(size_t(count)*config.shaderConfig.vtxStride>machine_fallback_vertex_bytes)return;
    vertex=machine_fallback_vertices+size_t(count-1)*config.shaderConfig.vtxStride;
  }
  for(u32 slice=0;slice<(attr.cnt==9 ? 3u : 1u);++slice) {
    size_t offset=attr.offset;
    const u8* source=vertex;
    size_t available=config.shaderConfig.vtxStride;
    bool little=false;
    if(attr.attrType>=GX_INDEX8) {
      const u32 width=attr.attrType==GX_INDEX8 ? 1u : 2u;
      offset+=attr.nbt3 ? slice*width : 0;
      if(offset+width>available)return;
      const u32 index=width==1 ? source[offset] : (u32(source[offset])<<8)|source[offset+1];
      const auto& array=g_gxState.arrays[GX_VA_NRM];
      source=static_cast<const u8*>(array.data);available=array.size;little=array.le;
      offset=size_t(index)*attr.stride+slice*3u*scalar;
    } else offset+=slice*3u*scalar;
    if(!source || offset+3u*scalar>available)return;
    float* destination=slice==0 ? machine_fallback_cached.normal :
        slice==1 ? machine_fallback_cached.binormal : machine_fallback_cached.tangent;
    for(u32 c=0;c<3;++c) {
      const auto* bytes=source+offset+c*scalar;
      u32 word{};
      for(u32 b=0;b<scalar;++b)word|=u32(bytes[b])<<(8u*(little ? b : scalar-1-b));
      float value{};
      if(attr.compType==GX_F32)std::memcpy(&value,&word,4);
      else if(attr.compType==GX_S16)value=static_cast<int16_t>(word);
      else if(attr.compType==GX_S8)value=static_cast<int8_t>(word);
      else value=static_cast<float>(word);
      destination[c]=attr.compType==GX_F32 ? value : std::ldexp(value,-int(attr.frac));
    }
  }
}

// One general draw, planned once and pushed once per overlay tile/segment.
// Only the projection differs between those copies.
struct MachineGeneralDraw {
  gcnllr::fallback::VertexConstants constants{};
  gxruntime::gxcore::UberPixelConstants pixel{};
  gfx::PipelineRef pipeline{},depth_pipeline{};
  gfx::BindGroupRef textures{};
  size_t vertex_bytes{},index_bytes{};
};
static thread_local gxruntime::gxcore::DrawPlan machine_general_plan;
static thread_local MachineGeneralDraw machine_general;

// Plans the draw and reserves staging for all of its `copies`, or refuses
// (with its reason) before anything is pushed. Nothing here is per-tile.
static bool machine_general_prepare(const PipelineConfig& config, GXPrimitive primitive,
                                    GXVtxFmt format, u16 count, const ShaderInfo& input_info,
                                    const std::array<u32, GX_VA_MAX_ATTR>& sizes, u32 copies) {
  namespace ar = gxruntime::aurora_recomp;
  namespace gxc = gxruntime::gxcore;
  if (!machine_fallback_vertices || !machine_fallback_vertex_bytes)
    return gcnllr::hitch::refuse(GCN_FALLBACK_NO_SCOPE);
  const auto& bp = g_gxState.bpRegCache;
  // Without retail_general_depth_emulation the general path has the
  // specialized semantics: no Z-texture depth and no early-Z prepass.
  const u32 ztex_op=retail_general_depth_emulation ? (bp[0xf5]>>2u)&3u : 0u;
  const u32 ztex_type=bp[0xf5]&3u;
  if(ztex_op==3u || (ztex_op && ztex_type==3u))return gcnllr::hitch::refuse(GCN_FALLBACK_Z_TEXTURE);
  auto info=input_info;
  // Z-texture reads the last stage's raw sample even when the combiner does
  // not consume texture colour. Resolve that same retail resource explicitly.
  if(ztex_op && config.shaderConfig.tevStageCount) {
    const auto& stage=config.shaderConfig.tevStages[config.shaderConfig.tevStageCount-1u];
    if(u32(stage.texMapId)<MaxTextures && u32(stage.texCoordId)<MaxTexCoord) {
      info.sampledTextures.set(stage.texMapId);info.sampledTexCoords.set(stage.texCoordId);
      resolve_sampled_textures(info);
    }
  }
  auto& state=machine_fallback_state;
  if(!machine_fallback_state_ready) {
    // Validity is an ingress optimization, not the state owner. Reset can
    // clear it while retaining GX state; snapshot that actual owner once.
    for(u32 reg=0;reg<256;++reg)state.apply({ar::RenderStateKind::BpReg,reg,bp[reg]});
    machine_fallback_state_ready=true;
    // The snapshot wrote one bank's last value per aliased address.
    machine_fallback_colors_valid=false;
  }
  // TEV colors and konst colors alias BP addresses. Snapshot both live banks,
  // rather than mistaking the last write at an address for both values.
  std::array<u32,16> color_words{};
  auto colors = [&](const auto& bank, u32 type, u32 first) {
    for (u32 reg = 0; reg < 4; ++reg) {
      const auto* value = reinterpret_cast<const float*>(&bank[reg]);
      auto component = [&](u32 i) { return u32(std::lround(value[i] * 255.f)) & 2047u; };
      color_words[first + reg * 2u] = type | component(0) | (component(3) << 12);
      color_words[first + reg * 2u + 1u] = type | component(2) | (component(1) << 12);
    }
  };
  colors(g_gxState.colorRegs, 0, 0);
  colors(g_gxState.kcolors, 1u << 23, 8);
  // Replay only on a change. The two banks alternate at each address, so an
  // unconditional replay bumps the state version on every draw and its
  // derived-state cache (keyed on that version) would never hit.
  if (!machine_fallback_colors_valid || color_words != machine_fallback_colors) {
    for (u32 i = 0; i < 16; ++i)
      state.apply({ar::RenderStateKind::BpReg, 0xe0u + (i & 7u), color_words[i]});
    machine_fallback_colors = color_words;
    machine_fallback_colors_valid = true;
  }
  state.apply({ar::RenderStateKind::CpVcd, 0, machine_cp[0x50]});
  state.apply({ar::RenderStateKind::CpVcd, 1, machine_cp[0x60]});
  for (u32 group = 0; group < 3; ++group)
    state.apply({ar::RenderStateKind::CpVat, u32(format),
                 machine_cp[0x70 + group * 0x10 + format], group});

  static thread_local ar::ConsumedDraw draw;
  draw = {};
  // Decode every vertex, then retain the retail owner's exact topology below.
  // Its batch can contain several strips/fans; treating it as one new triangle
  // list would invent edges and discard trailing vertices.
  draw.primitive = GX_POINTS;
  draw.vtx_fmt = format;
  draw.vertex_count = count;
  draw.vertex_size = config.shaderConfig.vtxStride;
  draw.vertex_payload.assign(machine_fallback_vertices,
                             machine_fallback_vertices + machine_fallback_vertex_bytes);
  // The borrowed planner gates texture sampling on resolved texture metadata.
  // These textures are already resident in the retail GPU owner; retain their
  // dimensions/format without decoding or uploading another copy of the image.
  for (u32 i = 0; i < MaxTextures; ++i) {
    if (!(info.sampledTextures[i] || info.sampledIndTextures[i]) || !g_gxState.textures[i])
      continue;
    const auto& loaded = g_gxState.loadedTextures[i];
    auto& texture = draw.textures[i];
    texture.valid = texture.resolved = true;
    texture.slot = i;
    texture.width = loaded.width();
    texture.height = loaded.height();
    texture.format = loaded.format();
    if (!draw.texture.valid)
      draw.texture = texture;
  }
  draw.transform_flags = ar::kDrawTransformProjectionValid;
  draw.current_pn_matrix = g_gxState.currentPnMtx;
  draw.position_matrix_valid_mask = (1u << MaxPnMtx) - 1u;
  for (u32 i = 0; i < MaxPnMtx; ++i) {
    std::memcpy(draw.position_matrices[i], &g_gxState.pnMtx[i].pos, 48);
    const auto* normal = reinterpret_cast<const float*>(&g_gxState.pnMtx[i].nrm);
    for (u32 row = 0; row < 3; ++row)
      for (u32 col = 0; col < 3; ++col)
        draw.normal_matrices[i][row * 3 + col] = normal[row * 4 + col];
    draw.normal_matrix_word_mask[i] = 511;
  }
  for (u32 i = 0; i < MaxTexMtx; ++i) {
    std::memcpy(draw.tex_matrices[i], &g_gxState.texMtxs[i], 48);
    draw.tex_matrix_word_mask[i] = 4095;
  }
  draw.tex_matrices[10][0] = draw.tex_matrices[10][5] = draw.tex_matrices[10][10] = 1.f;
  draw.tex_matrix_word_mask[10] = 4095; // XF row60: GX_IDENTITY.
  auto packed_color = [](const auto& color) {
    const auto* value = reinterpret_cast<const float*>(&color);
    u32 packed = 0;
    for (u32 i = 0; i < 4; ++i)
      packed = (packed << 8) | u32(std::clamp(std::lround(value[i] * 255.f), 0l, 255l));
    return packed;
  };
  for (u32 i = 0; i < 8; ++i) {
    const auto& light = g_gxState.lights[i];
    auto* words = draw.light_words[i];
    words[3] = packed_color(light.color);
    std::memcpy(words + 4, &light.cosAtt, 12);
    std::memcpy(words + 7, &light.distAtt, 12);
    std::memcpy(words + 10, &light.pos, 12);
    std::memcpy(words + 13, &light.dir, 12);
    draw.light_word_mask[i] = 65535;
  }
  for (u32 i = 0; i < 9; ++i)
    draw.chan_regs[i] = g_gxState.xfRegCache[9 + i];
  draw.chan_reg_mask = 511;
  draw.xf_reg_mask = 3;
  draw.xf_regs[0] = g_gxState.currentPnMtx * 3u;
  for (u32 i = 0; i < g_gxState.numTexGens; ++i) {
    const auto& tg = g_gxState.tcgs[i];
    const u32 matrix = tg.mtx;
    draw.xf_regs[i < 4 ? 0 : 1] |= matrix << (i < 4 ? 6 + i * 6 : (i - 4) * 6);
    const u32 type = tg.type == GX_TG_SRTG ? (tg.src == GX_TG_COLOR0 ? 2 : 3) :
                     tg.type >= GX_TG_BUMP0 && tg.type <= GX_TG_BUMP7 ? 1 : 0;
    const u32 row = tg.src == GX_TG_BINRM ? 3 : tg.src == GX_TG_TANGENT ? 4 : tg.src <= GX_TG_NRM ? tg.src :
                    tg.src >= GX_TG_TEX0 && tg.src <= GX_TG_TEX7 ? 5 + tg.src - GX_TG_TEX0 : 2;
    draw.xf_regs[0x28 + i] = (tg.type == GX_TG_MTX3x4 ? 2u : 0u) |
        ((tg.src <= GX_TG_TANGENT ? 1u : 0u) << 2) | (type << 4) | (row << 7) |
        (tg.embossSrc << 12) | (type == 1 ? (tg.type - GX_TG_BUMP0) << 15 : 0);
    draw.xf_reg_mask |= 1ull << (0x28 + i);
    // Post matrices belong to the shader, after normalize. Do not let the
    // legacy planner precompose them with a static texture matrix.
  }
  draw.xf_regs[0x27] = g_gxState.numTexGens;
  draw.xf_reg_mask |= 1ull << 0x27;
  for (u32 attr = GX_VA_POS; attr <= GX_VA_TEX7; ++attr) {
    const auto& mapping = config.shaderConfig.attrs[attr];
    if (mapping.attrType < GX_INDEX8)
      continue;
    const auto& array = g_gxState.arrays[attr];
    if(array.le)return gcnllr::hitch::refuse(GCN_FALLBACK_ARRAY_ENDIAN);
    if(!array.data)return gcnllr::hitch::refuse(GCN_FALLBACK_ARRAY_MISSING);
    auto& input = draw.arrays[draw.array_input_count++];
    input.attr = attr - GX_VA_POS;
    input.stride = mapping.stride;
    input.span_size = sizes[attr];
    input.indexed = input.resolved = true;
    input.host_data = array.data;
    input.host_available = std::min(array.size, sizes[attr]);
    input.vertex_offset = mapping.offset;
    input.index_size = mapping.attrType == GX_INDEX8 ? 1 : 2;
  }

  auto& plan = machine_general_plan;
  gxc::GapCounters gaps;
  {
    gcnllr::fallback::VertexMode mode;
    state.build_draw_plan_into(draw, gaps, &machine_fallback_cached, plan);
  }
  if(!plan.ok || plan.indices.empty()) {
    const char* reason=plan.skip_reason ? plan.skip_reason : "";
    static constexpr struct { const char* text; GcnFallbackReason code; } plans[]={
      {"VCD/VAT not yet seen",GCN_FALLBACK_PLAN_VCD_MISSING},
      {"projection never captured",GCN_FALLBACK_PLAN_PROJECTION},
      {"draw carried no payload",GCN_FALLBACK_PLAN_PAYLOAD_MISSING},
      {"VCD/VAT walk underivable",GCN_FALLBACK_PLAN_VCD_WALK},
      {"walk stride != frontend stride",GCN_FALLBACK_PLAN_STRIDE},
      {"payload overrun",GCN_FALLBACK_PLAN_OVERRUN},
      {"unsupported or empty primitive",GCN_FALLBACK_PLAN_PRIMITIVE},
      {"indexed attr has no resolved array",GCN_FALLBACK_PLAN_ARRAY_UNRESOLVED},
      {"indexed element outside resolved array",GCN_FALLBACK_PLAN_ARRAY_BOUNDS},
      {"genMode culls all",GCN_FALLBACK_PLAN_GENMODE_CULL},
      {"cull-all state",GCN_FALLBACK_PLAN_CULL},
      {"",GCN_FALLBACK_PLAN_EMPTY_INDICES},
    };
    for(const auto& item:plans)
      if(std::strcmp(reason,item.text)==0)return gcnllr::hitch::refuse(item.code);
    if(std::strncmp(reason,"incomplete ",11)==0)return gcnllr::hitch::refuse(GCN_FALLBACK_PLAN_PRIMITIVE);
    return gcnllr::hitch::refuse(GCN_FALLBACK_PLAN);
  }
  if(plan.constants_unresolved)return gcnllr::hitch::refuse(GCN_FALLBACK_CONSTANTS);
  if(gaps.unsupported_texgen)return gcnllr::hitch::refuse(GCN_FALLBACK_TEXGEN);
  if (machine_fallback_index_bytes % sizeof(u16))
    return gcnllr::hitch::refuse(GCN_FALLBACK_INDICES);
  if(config.shaderConfig.lineMode) {
    // Expanded line/point indices are generated below from the real endpoints.
  } else if(machine_fallback_indices) {
    plan.indices.resize(machine_fallback_index_bytes / sizeof(u16));
    std::memcpy(plan.indices.data(), machine_fallback_indices, machine_fallback_index_bytes);
  } else if(primitive==GX_TRIANGLES) {
    plan.indices.resize(count-count%3);
    for(u32 i=0;i<plan.indices.size();++i)plan.indices[i]=static_cast<u16>(i);
  } else return gcnllr::hitch::refuse(GCN_FALLBACK_INDICES);
  if(!config.shaderConfig.lineMode)
    for(auto index:plan.indices)
      if(index>=count)return gcnllr::hitch::refuse(GCN_FALLBACK_INDICES);
  auto general = retail_general_config(config);
  const bool early=retail_general_depth_emulation && gfx::gxcore::needs_early_depth_emulation(plan.pipeline);
  // A depth-only prepass followed by Equal preserves inclusive/Equal/Always
  // tests. Strict tests need a per-sample success mask: Equal alone would
  // also colour samples that failed because the old depth was identical.
  if(early && (config.depthFunc==GX_LESS || config.depthFunc==GX_GREATER || config.depthFunc==GX_NEQUAL))
    return gcnllr::hitch::refuse(GCN_FALLBACK_EARLY_DEPTH);
  general.key.early_depth_test=early;
  auto& shader=plan.pipeline.shader;
  // Late Z applies to testing as well as writes. The old planner only admitted
  // depth-writing forms; the general module can express both. Early-Z uses
  // the interpolated raster depth, as the hardware does before texturing.
  shader.ztex_op=g_gxState.zCompLocBeforeTex ? 0u : ztex_op;
  shader.ztex_type=ztex_type;
  general.key.shader.ztex_op=shader.ztex_op ? 1u : 0u;
  shader.use_dst_alpha=general.key.shader.use_dst_alpha;
  shader.dst_alpha=static_cast<u8>(config.dstAlpha);
  // Do not compute unconsumed lighting. In particular a lit COLOR1 with no
  // normal is common and has no effect when neither TEV nor texgen reads it.
  for(u32 channel=0;channel<2;++channel) {
    bool consumed=info.sampledColorChannels[channel];
    for(u32 i=0;i<g_gxState.numTexGens;++i)
      if(info.sampledTexCoords[i])consumed|=g_gxState.tcgs[i].src==(channel ? GX_TG_COLOR1 : GX_TG_COLOR0);
    if(!consumed)shader.chan_captured_mask&=~(1u<<channel);
  }
  auto& constants=machine_general.constants;
  constants={};
  // The projection is written per copy by machine_general_submit.
  constants.base=plan.constants;
  for(u32 i=0;i<g_gxState.numTexGens;++i) {
    const auto& tg=g_gxState.tcgs[i];
    shader.tex_gens[i].pad0=(tg.normalize ? 1u : 0u) | (tg.postMtx!=GX_PTIDENTITY ? 2u : 0u);
    if(tg.postMtx!=GX_PTIDENTITY)
      std::memcpy(constants.post_matrices+3u*i,&g_gxState.ptTexMtxs[(tg.postMtx-GX_PTTEXMTX0)/3],48);
  }
  const auto line_mode=config.shaderConfig.lineMode;
  const auto texoff=line_mode==3 ? g_gxState.pointTexOffset : g_gxState.lineTexOffset;
  constexpr float offsets[]={0.f,1.f/16.f,1.f/8.f,1.f/4.f,1.f/2.f,1.f};
  constants.line[0]=float(line_mode==3 ? g_gxState.pointSize : g_gxState.lineWidth)/6.f;
  constants.line[1]=offsets[std::min(u32(texoff),5u)];
  constants.line[2]=g_gxState.renderViewport.width;constants.line[3]=g_gxState.renderViewport.height;
  constants.viewport[0]=g_gxState.logicalViewport.width;constants.viewport[1]=g_gxState.logicalViewport.height;
  if(line_mode) {
    // Expand exactly the donor's per-instance four corners into triangle
    // vertices. Corner bits share the unused high PNMTXIDX bits; lines also
    // carry their partner position in the two extra UV attribute slots.
    static thread_local std::vector<float> expanded;
    static thread_local std::vector<u16> indices;
    expanded.clear();indices.clear();
    const u32 segments=line_mode==3 ? count : line_mode==1 ? count/2u : count ? count-1u : 0;
    if(segments>UINT16_MAX/4u)return gcnllr::hitch::refuse(GCN_FALLBACK_CAPACITY);
    for(u32 segment=0;segment<segments;++segment) {
      const u32 a=line_mode==1 ? segment*2u : segment;
      const u32 b=line_mode==3 ? a : a+1;
      for(u32 corner=0;corner<4;++corner) {
        const u32 source=corner>=2 ? b : a;
        const u32 partner=corner>=2 ? a : b;
        const auto* v=plan.vertices.data()+source*gcnllr::fallback::vertex_floats;
        const auto* other=plan.vertices.data()+partner*gcnllr::fallback::vertex_floats;
        const auto start=expanded.size();
        expanded.insert(expanded.end(),v,v+gcnllr::fallback::vertex_floats);
        auto* out=expanded.data()+start;
        u32 pn;std::memcpy(&pn,out+gxc::kVertexPosMtxOffset/4,4);pn=(pn&63u)|(corner<<6u);
        std::memcpy(out+gxc::kVertexPosMtxOffset/4,&pn,4);
        if(line_mode!=3) {
          std::memcpy(out+gxc::kVertexFloats,other,12);
          std::memcpy(out+gxc::kVertexFloats+3,other+gxc::kVertexPosMtxOffset/4,4);
        }
      }
      const u16 base=static_cast<u16>(segment*4);
      constexpr u16 corners[]={0,1,3,3,2,0};
      for(u16 i:corners)indices.push_back(base+i);
    }
    plan.vertices.swap(expanded);plan.indices.swap(indices);
  }
  machine_general.pipeline=gfx::gxcore::resident_pipeline_ref(general);
  machine_general.depth_pipeline={};
  if(early) {
    auto depth=general;depth.depthOnly=3;depth.key.early_depth_test=0;
    depth.key.shader.use_dst_alpha=depth.key.shader.ztex_op=0;
    machine_general.depth_pipeline=gfx::gxcore::resident_pipeline_ref(depth);
  }
  const auto vertex_bytes = plan.vertices.size() * sizeof(float);
  const auto index_bytes = plan.indices.size() * sizeof(u16);
  machine_general.vertex_bytes=vertex_bytes;machine_general.index_bytes=index_bytes;
  // Every overlay tile/segment pushes its own copy. Reserve all of them before
  // the first, so a draw is drawn completely by this path or not at all.
  const auto fits=[&] {
    if(copies<=1u)
      return gfx::staging_has_capacity(vertex_bytes,index_bytes,sizeof(constants),sizeof(gxc::UberPixelConstants));
    // Upper bound: each push may pad to the vertex stride, the index alignment
    // and twice to the (at most 256-byte) uniform offset alignment.
    return gfx::staging_has_capacity(size_t(copies)*(vertex_bytes+gcnllr::fallback::vertex_bytes),
        size_t(copies)*(index_bytes+4u),
        size_t(copies)*(sizeof(constants)+sizeof(gxc::UberPixelConstants)+512u));
  };
  if(!fits() && (!gfx::segment_frame() || !fits()))
    return gcnllr::hitch::refuse(GCN_FALLBACK_CAPACITY);
  auto& pixel=machine_general.pixel;
  pixel={};
  pixel.psc = plan.pixel_constants;
  for (u32 i = 0; i < MaxTextures; ++i) {
    pixel.psc.texdims[i][0] = g_gxState.loadedTextures[i].width();
    pixel.psc.texdims[i][1] = g_gxState.loadedTextures[i].height();
  }
  std::memcpy(pixel.key, &plan.pipeline.shader, sizeof(plan.pipeline.shader));
  pixel.extra[0] = 1; // Preserve the retail texmap numbers, including single-map draws.
  pixel.extra[1]=line_mode;
  for(u32 i=0;i<MaxTexCoord;++i)
    if(line_mode==3 ? g_gxState.texCoordScales[i].pointOffset : g_gxState.texCoordScales[i].lineOffset)
      pixel.extra[2]|=1u<<i;
  auto general_info = info;
  // The general module declares all eight texture slots even for an untextured
  // material. The retail helper normally omits that group when none are used;
  // keep a complete group here so the general pipeline never sees an unbound
  // required slot. Unused slots are supplied by its existing empty texture.
  if (!general_info.sampledTextures.any() && !general_info.sampledIndTextures.any())
    general_info.sampledTextures.set(0);
  machine_general.textures = build_bind_groups(general_info).textureBindGroup;
  return true;
}

// Pushes one copy of the prepared draw with the current projection. Staging
// for every copy was reserved by machine_general_prepare.
static void machine_general_submit() {
  const auto& plan = machine_general_plan;
  auto& prepared = machine_general;
  // Use the authoritative retail projection after all camera/UI/raster
  // transforms, rather than rebuilding a second camera from six parameters.
  std::memcpy(prepared.constants.base.projection, &g_gxState.proj, 64);
  gfx::push_draw_command(gfx::gxcore::DrawData{
      .pipeline = prepared.pipeline,
      .depthPipeline=prepared.depth_pipeline,
      .vertRange = gfx::push_verts_strided(reinterpret_cast<const u8*>(plan.vertices.data()), prepared.vertex_bytes, gcnllr::fallback::vertex_bytes),
      .idxRange = gfx::push_indices(reinterpret_cast<const u8*>(plan.indices.data()), prepared.index_bytes, 4),
      .uniformRange = gfx::push_uniform(reinterpret_cast<const u8*>(&prepared.constants), sizeof(prepared.constants)),
      .pixelUniformRange = gfx::push_uniform(reinterpret_cast<const u8*>(&prepared.pixel), sizeof(prepared.pixel)),
      .indexCount = u32(plan.indices.size()),
      .textureBindGroup = prepared.textures,
      .totalFallback = true,
      .tev = true,
  });
  gfx::note_ubershader_draw();
  static bool reported = false;
  if (!reported) { Log.info("General shader fallback active"); reported = true; }
}

// The only draw the retail renderer skips on purpose. The material is valid GX
// that the specialized builder aborts on (retail_recipe_support: GeneralOnly),
// and the general path refused or failed it, so nothing can draw it. The
// alternative to losing this one draw is a process abort; stalling for, or
// substituting, another pipeline is not acceptable either. Both reasons are
// counted per draw; the first sighting of each material (bounded) logs one
// error line and records two hitch events keyed by the material.
static void machine_skip_general_only(const PipelineConfig& config) {
  const u32 general=gcnllr::hitch::refusal;
  // Dynamic refusals (machine_general_prepare) were counted by refuse();
  // static ones (retail_general_reason, no scope) were not.
  if(general!=GCN_FALLBACK_READY && !gcnllr::hitch::refusal_counted)
    gcnllr::hitch::count(GCN_HITCH_REFUSAL,general);
  gcnllr::hitch::count(GCN_HITCH_REFUSAL,GCN_FALLBACK_SPECIALIZED_UNSUPPORTED);
  gcnllr::hitch::refusal_counted=true;
  uint64_t key=1469598103934665603ull;  // FNV-1a over the material bytes
  const auto* bytes=reinterpret_cast<const u8*>(&config);
  for(size_t i=0;i<sizeof(config);++i)key=(key^bytes[i])*1099511628211ull;
  constexpr size_t reported_limit=256;
  static std::mutex mutex;
  static std::unordered_set<uint64_t> reported;
  static bool saturated=false;
  std::lock_guard lock(mutex);
  if(reported.size()>=reported_limit) {
    if(!saturated) {
      saturated=true;
      Log.error("Skipped draws of {} materials nothing can draw; further materials are counted only",reported_limit);
    }
    return;
  }
  if(!reported.insert(key).second)return;
  const auto now=gcnllr::hitch::now();
  gcnllr::hitch::emit(GCN_HITCH_REFUSAL,GCN_FALLBACK_SPECIALIZED_UNSUPPORTED,key,now,now);
  gcnllr::hitch::emit(GCN_HITCH_REFUSAL,general,key,now,now);
  Log.error("Skipping draws of material {:016x}: the specialized builder cannot create it and the general path "
            "refused it (fallback reason {}); see fallback_refusal counters",key,general);
}
