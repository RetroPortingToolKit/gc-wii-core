// SPDX-License-Identifier: MIT
// Same translation unit as the pipeline-cache owner. The general material key
// is per draw; only normalized raster state and module variants key pipelines.
namespace aurora::gx {
// Logic operations with a blend equation (adapt_window.cmake maps the same
// set in to_blend_state). Each is exact for channels at zero or full scale,
// the values masks and stencil-like passes write; between those, AND, OR and
// XOR follow Dolphin's blend approximations. GX blend factor numbering:
// 2/3 as a source factor read the destination colour (DSTCLR/INVDSTCLR).
static bool retail_logic_blend(u32 op,u32& src,u32& dst) {
  switch(op) {
  case GX_LO_CLEAR:src=0;dst=0;return true;  // 0
  case GX_LO_AND:src=2;dst=0;return true;    // s*d
  case GX_LO_COPY:src=1;dst=0;return true;   // s
  case GX_LO_NOOP:src=0;dst=1;return true;   // d
  case GX_LO_XOR:src=3;dst=3;return true;    // s(1-d)+d(1-s)
  case GX_LO_OR:src=3;dst=1;return true;     // s(1-d)+d
  default:return false;
  }
}
uint32_t retail_general_reason(const PipelineConfig& config) {
  const auto& shader = config.shaderConfig;
  if(config.dstAlpha!=UINT32_MAX && config.alphaUpdate && !webgpu::g_dualSourceBlendingSupported)
    return GCN_FALLBACK_DST_ALPHA;
  // Match the exact renderer's supported logic-op mapping. Other logic ops
  // are also unsupported by that renderer and stay a named residual class.
  u32 src,dst;
  if(config.blendMode==GX_BM_LOGIC && !retail_logic_blend(config.blendOp,src,dst))return GCN_FALLBACK_LOGIC;
  // Expanded lines carry their partner position in the extra UV slots. Until
  // a storage-input variant exists, never overwrite real UV5/6 on such a line.
  if(shader.lineMode==1 || shader.lineMode==2)
    for(u32 i=GX_VA_TEX5;i<=GX_VA_TEX6;++i)
      if(shader.attrs[i].attrType!=GX_NONE)return GCN_FALLBACK_HIGH_UV;
  return GCN_FALLBACK_READY;
}
bool retail_general_supported(const PipelineConfig& config) {
  return retail_general_reason(config)==GCN_FALLBACK_READY;
}

namespace {
using gcnllr::retail::RecipeSupport;

bool recipe_tev_op(const TevOp& op) {
  const u32 code = op.op;
  return (code <= GX_TEV_SUB || (code >= GX_TEV_COMP_R8_GT && code <= GX_TEV_COMP_RGB8_EQ)) &&
         u32(op.bias) < GX_MAX_TEVBIAS && u32(op.scale) < GX_MAX_TEVSCALE && u32(op.outReg) < GX_MAX_TEVREG;
}

// Mirrors every input the specialized builder rejects by aborting: switch
// defaults (DEFAULT_FATAL/FATAL/Log.fatal) and CHECKs in gx.cpp build_pipeline,
// shader.cpp and shader_info.cpp, plus the std::bitset indices
// build_shader_info sets (an out-of-range index throws inside a noexcept
// function). Fields are checked under the same conditions the builder reads
// them. Invalid: an enum or index no renderer can use. GeneralOnly: a valid
// config the specialized builder cannot create. Not mirrored: the uniform-size
// limit in build_shader_info; every draw already runs build_shader_info before
// a pipeline is requested.
RecipeSupport retail_recipe_support(const PipelineConfig& config) {
  const auto& shader = config.shaderConfig;
  if (u32(config.cullMode) > GX_CULL_ALL || u32(config.blendMode) >= GX_MAX_BLENDMODE)
    return RecipeSupport::Invalid;
  if (config.depthCompare && u32(config.depthFunc) > GX_ALWAYS)
    return RecipeSupport::Invalid;
  if (config.blendMode == GX_BM_BLEND &&
      (u32(config.blendFacSrc) > GX_BL_INVDSTALPHA || u32(config.blendFacDst) > GX_BL_INVDSTALPHA))
    return RecipeSupport::Invalid;
  if (config.blendMode == GX_BM_LOGIC && u32(config.blendOp) > GX_LO_SET)
    return RecipeSupport::Invalid;
  if (shader.tevStageCount > MaxTevStages || shader.numIndStages > MaxIndStages)
    return RecipeSupport::Invalid;
  switch (shader.fogType) {
  case GX_FOG_NONE:
  case GX_FOG_PERSP_LIN:
  case GX_FOG_PERSP_EXP:
  case GX_FOG_PERSP_EXP2:
  case GX_FOG_PERSP_REVEXP:
  case GX_FOG_PERSP_REVEXP2:
  case GX_FOG_ORTHO_LIN:
  case GX_FOG_ORTHO_EXP:
  case GX_FOG_ORTHO_EXP2:
  case GX_FOG_ORTHO_REVEXP:
  case GX_FOG_ORTHO_REVEXP2:
    break;
  default:
    return RecipeSupport::Invalid;
  }
  if (shader.alphaCompare && (u32(shader.alphaCompare.comp0) > GX_ALWAYS ||
                              u32(shader.alphaCompare.comp1) > GX_ALWAYS ||
                              u32(shader.alphaCompare.op) >= GX_MAX_ALPHAOP))
    return RecipeSupport::Invalid;
  for (u32 attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7; ++attr)
    if (shader.attrs[attr].attrType > GX_INDEX16)
      return RecipeSupport::Invalid;
  // fetch_attr: the position is always loaded. NRM/CLR/TEX loads depend on
  // lighting and texgen use and are not mirrored here.
  const auto& position = shader.attrs[GX_VA_POS];
  if (position.attrType != GX_NONE && position.compType > GX_RGBA8)
    return RecipeSupport::Invalid;
  // A config without stages still reads stage 0's output registers.
  if (shader.tevStageCount == 0 && (u32(shader.tevStages[0].colorOp.outReg) >= GX_MAX_TEVREG ||
                                    u32(shader.tevStages[0].alphaOp.outReg) >= GX_MAX_TEVREG))
    return RecipeSupport::Invalid;
  std::bitset<MaxTexCoord> sampled;
  for (u32 i = 0; i < shader.tevStageCount; ++i) {
    const auto& stage = shader.tevStages[i];
    const std::array<u32, 4> colorArgs{u32(stage.colorPass.a), u32(stage.colorPass.b), u32(stage.colorPass.c),
                                       u32(stage.colorPass.d)};
    const std::array<u32, 4> alphaArgs{u32(stage.alphaPass.a), u32(stage.alphaPass.b), u32(stage.alphaPass.c),
                                       u32(stage.alphaPass.d)};
    bool konstColor = false, konstAlpha = false, texture = false, raster = false;
    for (const u32 arg : colorArgs) {
      if (arg > GX_CC_ZERO)
        return RecipeSupport::Invalid;
      konstColor |= arg == GX_CC_KONST;
      texture |= arg == GX_CC_TEXC || arg == GX_CC_TEXA;
      raster |= arg == GX_CC_RASC || arg == GX_CC_RASA;
    }
    for (const u32 arg : alphaArgs) {
      if (arg > GX_CA_ZERO)
        return RecipeSupport::Invalid;
      konstAlpha |= arg == GX_CA_KONST;
      texture |= arg == GX_CA_TEXA;
      raster |= arg == GX_CA_RASA;
    }
    if (!recipe_tev_op(stage.colorOp) || !recipe_tev_op(stage.alphaOp) ||
        u32(stage.tevSwapRas) >= MaxTevSwap || u32(stage.tevSwapTex) >= MaxTevSwap)
      return RecipeSupport::Invalid;
    const u32 kc = stage.kcSel, ka = stage.kaSel;
    if (konstColor && !(kc <= GX_TEV_KCSEL_1_8 || (kc >= GX_TEV_KCSEL_K0 && kc <= GX_TEV_KCSEL_K3_A)))
      return RecipeSupport::Invalid;
    if (konstAlpha && !(ka <= GX_TEV_KASEL_1_8 || (ka >= GX_TEV_KASEL_K0_R && ka <= GX_TEV_KASEL_K3_A)))
      return RecipeSupport::Invalid;
    const u32 map = stage.texMapId, coord = stage.texCoordId, channel = stage.channelId;
    if (texture && map != GX_TEXMAP_NULL) {
      if (map >= MaxTextures || coord >= MaxTexCoord)
        return RecipeSupport::Invalid;
      sampled.set(coord);
    }
    const bool bump = channel == GX_ALPHA_BUMP || channel == GX_ALPHA_BUMPN;
    const bool indirect = stage.indTexStage < shader.numIndStages;
    if (raster) {
      if (bump) {
        if (indirect && stage.indTexAlphaSel != GX_ITBA_OFF &&
            (u32(stage.indTexAlphaSel) > GX_ITBA_U || u32(stage.indTexFormat) > GX_ITF_3))
          return RecipeSupport::Invalid;
      } else if (channel != GX_COLOR_ZERO && channel != GX_COLOR_NULL && channel > GX_COLOR1A1) {
        return RecipeSupport::Invalid;
      }
    }
    const bool matrix = stage.indTexMtxId != GX_ITM_OFF;
    const bool wraps = stage.indTexWrapS != GX_ITW_OFF || stage.indTexWrapT != GX_ITW_OFF;
    const bool tevCoord = matrix || wraps || stage.indTexAddPrev;
    if (indirect) {
      if (tevCoord && coord != GX_TEXCOORD_NULL) {
        if (coord >= MaxTexCoord)
          return RecipeSupport::Invalid;
        sampled.set(coord);
      }
      if (tevCoord && map != GX_TEXMAP_NULL && (matrix || stage.indTexAddPrev) && map >= MaxTextures)
        return RecipeSupport::Invalid;
      if (matrix || bump) {
        const auto& ind = shader.indStages[stage.indTexStage];
        if (u32(ind.texMapId) >= MaxTextures || u32(ind.texCoordId) >= MaxTexCoord ||
            u32(ind.scaleS) > GX_ITS_256 || u32(ind.scaleT) > GX_ITS_256)
          return RecipeSupport::Invalid;
        sampled.set(ind.texCoordId);
      }
    }
    if (tevCoord) {
      if (matrix && indirect && u32(stage.indTexFormat) > GX_ITF_3)
        return RecipeSupport::Invalid;
      if (wraps && coord != GX_TEXCOORD_NULL && map != GX_TEXMAP_NULL &&
          (u32(stage.indTexWrapS) > GX_ITW_0 || u32(stage.indTexWrapT) > GX_ITW_0))
        return RecipeSupport::Invalid;
    }
  }
  // Emboss texgens add their source coordinate, in build_shader_info's order.
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    const auto& tcg = shader.tcgs[i];
    if (!sampled.test(i) || tcg.type < GX_TG_BUMP0 || tcg.type > GX_TG_BUMP7)
      continue;
    if (tcg.embossSrc >= MaxTexCoord)
      return RecipeSupport::Invalid;
    sampled.set(tcg.embossSrc);
  }
  bool specialized = true, normals = false;
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    if (!sampled.test(i))
      continue;
    const auto& tcg = shader.tcgs[i];
    const u32 type = tcg.type, source = tcg.src, post = tcg.postMtx;
    if (type > GX_TG_SRTG || source > GX_MAX_TEXGENSRC)
      return RecipeSupport::Invalid;
    if (post != GX_PTIDENTITY && (post < GX_PTTEXMTX0 || post >= GX_PTTEXMTX0 + 3u * MaxPTTexMtx))
      return RecipeSupport::Invalid;
    const bool emboss = type >= GX_TG_BUMP0 && type <= GX_TG_BUMP7;
    normals |= emboss || source == GX_TG_BINRM || source == GX_TG_TANGENT;
    // shader.cpp: "unhandled tcg src" for texcoord and absent sources.
    if (!emboss && source > GX_TG_TEX7 && source != GX_TG_COLOR0 && source != GX_TG_COLOR1)
      specialized = false;
  }
  // attr_load_nbt_slice: binormal/tangent (and emboss) need NBT normals.
  const auto& normal = shader.attrs[GX_VA_NRM];
  if (normals && (normal.attrType == GX_NONE || normal.cnt != 9))
    specialized = false;
  // vtx_attr: an absent position is an unmapped attribute.
  if (shader.attrs[GX_VA_POS].attrType == GX_NONE)
    specialized = false;
  // to_blend_state: only these logic ops have a blend mapping.
  u32 logic_src, logic_dst;
  if (config.blendMode == GX_BM_LOGIC && !retail_logic_blend(config.blendOp, logic_src, logic_dst))
    specialized = false;
  return specialized ? RecipeSupport::Specialized : RecipeSupport::GeneralOnly;
}
} // namespace

bool retail_config_valid(const PipelineConfig& config) {
  return retail_recipe_support(config) != RecipeSupport::Invalid;
}
bool retail_specialized_supported(const PipelineConfig& config) {
  return retail_recipe_support(config) == RecipeSupport::Specialized;
}

gfx::gxcore::PipelineConfig retail_general_config(const PipelineConfig& config) {
  gfx::gxcore::PipelineConfig general{};
  auto& key = general.key;
  general.depthOnly = 2;
  general.vertexLayout=1;
  general.msaaSamples = config.msaaSamples;
  key.cull_mode = config.cullMode == GX_CULL_FRONT ? 2 : config.cullMode == GX_CULL_BACK ? 1 : 0;
  key.depth_test = config.depthCompare;
  key.depth_func = config.depthFunc;
  key.depth_update = config.depthUpdate;
  key.blend_enable = config.blendMode == GX_BM_BLEND || config.blendMode == GX_BM_SUBTRACT;
  key.blend_subtract = config.blendMode == GX_BM_SUBTRACT;
  key.src_factor = config.blendFacSrc;
  key.dst_factor = config.blendFacDst;
  key.src_factor_alpha = config.blendFacSrc == 2 ? 6 : config.blendFacSrc == 3 ? 7 : config.blendFacSrc;
  key.dst_factor_alpha = config.blendFacDst == 2 ? 4 : config.blendFacDst == 3 ? 5 : config.blendFacDst;
  key.color_update = config.colorUpdate;
  key.alpha_update = config.alphaUpdate;
  key.shader.use_dst_alpha=config.dstAlpha!=UINT32_MAX && config.alphaUpdate;
  general.polygonOffsetBits=config.polygonOffsetBits;
  general.polygonOffsetScaleBits=config.polygonOffsetScaleBits;
  general.polygonOffsetClampBits=config.polygonOffsetClampBits;
  u32 logic_src=0,logic_dst=0;
  if(config.blendMode==GX_BM_LOGIC && retail_logic_blend(config.blendOp,logic_src,logic_dst)) {
    key.blend_enable=true;
    key.src_factor=logic_src;
    key.dst_factor=logic_dst;
    // The alpha component reads alpha where the colour factor reads colour.
    key.src_factor_alpha=logic_src==2 ? 6 : logic_src==3 ? 7 : logic_src;
    key.dst_factor_alpha=logic_dst==2 ? 4 : logic_dst==3 ? 5 : logic_dst;
  }
  if(!key.depth_test){key.depth_func=7;key.depth_update=0;}
  if(!key.blend_enable){key.src_factor=key.src_factor_alpha=1;key.dst_factor=key.dst_factor_alpha=0;}
  if(key.blend_subtract){key.src_factor=key.dst_factor=key.src_factor_alpha=key.dst_factor_alpha=1;}
  if(!key.color_update){key.src_factor=1;key.dst_factor=0;}
  if(!key.alpha_update || key.shader.use_dst_alpha){key.src_factor_alpha=1;key.dst_factor_alpha=0;}
  if(!key.color_update && !key.alpha_update){key.blend_enable=key.blend_subtract=0;}
  return general;
}

// Only variants a draw can request. Early-Z (with its depth-only prepass) and
// Z-texture variants exist only while the depth emulation is enabled.
std::vector<gfx::gxcore::PipelineConfig> retail_general_preparation_variants(const PipelineConfig& config) {
  auto plain=retail_general_config(config);
  if constexpr (!retail_general_depth_emulation) {
    return {plain};
  } else {
    auto early=plain;early.key.early_depth_test=1;
    auto depth=plain;depth.depthOnly=3;depth.key.shader.use_dst_alpha=0;
    auto ztex=plain;ztex.key.shader.ztex_op=1;
    return {plain,early,depth,ztex};
  }
}

bool retail_general_variant_enabled(const gfx::gxcore::PipelineConfig& general) {
  if constexpr (retail_general_depth_emulation) {
    return true;
  } else {
    return !general.key.early_depth_test && general.depthOnly!=3u && !general.key.shader.ztex_op;
  }
}

gfx::PipelineRef retail_pipeline_ref(const PipelineConfig& config, bool fallback, bool* specialized) {
  struct LastMaterial {
    PipelineConfig config{};
    gfx::PipelineRef pipeline{};
    uint32_t generation{};
    bool valid{},ready{},supported{};
  };
  static thread_local LastMaterial last;
  const auto generation=gfx::pipeline_cache_generation();
  if(last.valid && last.generation==generation &&
      std::memcmp(&last.config,&config,sizeof(config))==0) {
    if(specialized)*specialized=last.supported;
    // A general-only material never requests a specialized pipeline, queued or
    // blocking: its builder would abort. Never ask pipeline_ready about the
    // empty ref either: with an empty queue it reports every ref ready.
    if(!last.supported)return {};
    if(last.ready)return last.pipeline;
    last.ready=gfx::pipeline_ready(last.pipeline);
    if(last.ready || fallback)return last.pipeline;
  }
  const auto request=gcnllr::retail::ref_request(retail_recipe_support(config),fallback);
  const bool supported=request!=gcnllr::retail::RefRequest::None;
  if(specialized)*specialized=supported;
  if(!supported) {
    last={config,{},generation,true,false,false};
    return {};
  }
  bool queued = false;
  const bool queue=request==gcnllr::retail::RefRequest::Queue;
  const auto result=gfx::find_pipeline_impl(gfx::ShaderType::GX, config,
      [config] { return create_pipeline(config); },
      queue ? gfx::PipelinePriority::Normal : gfx::PipelinePriority::Blocking,
      std::nullopt, queue ? &queued : nullptr);
  if(queued)gcnllr::hitch::count(GCN_HITCH_ASYNC_QUEUED);
  last={config,result,generation,true,gfx::pipeline_ready(result),supported};
  return result;
}
}
