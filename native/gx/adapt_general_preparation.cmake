# SPDX-License-Identifier: MIT
# Portable recipes describe guest state, not the current device's sample count.
gcnllr_draw_packet_replace(_gcnllr_pipeline
  "  PipelineCacheWrite write{\n      .type = type,\n      .hash = hash,\n      .configVersion = config.version,"
  "  auto portable = config;\n  if constexpr (requires { portable.msaaSamples; }) portable.msaaSamples = 1;\n  PipelineCacheWrite write{\n      .type = type,\n      .hash = xxh3_hash(portable,static_cast<HashType>(type)),\n      .configVersion = portable.version,")
gcnllr_draw_packet_replace(_gcnllr_pipeline
  "  std::memcpy(write.config.data(), &config, sizeof(config));"
  "  std::memcpy(write.config.data(), &portable, sizeof(portable));")

# This boundary precedes the loader but follows find_pipeline_impl.
if(GCNLLR_RENDER_PIPELINE STREQUAL "retail" AND GCNLLR_RETAIL_DRAW_PACKETS)
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "template <typename PipelineConfig, typename CreateFn>\nstatic size_t load_pipeline_cache_entries"
    "#include \"${CMAKE_CURRENT_LIST_DIR}/general_preparation.inc\"\n\ntemplate <typename PipelineConfig, typename CreateFn>\nstatic size_t load_pipeline_cache_entries")
endif()

# GXCore has its sample count after the key. Use the named member, never a
# byte offset shared accidentally with Clear/GX. Keep both the main render
# target and the single-sample offscreen path ready before gameplay starts.
gcnllr_draw_packet_replace(_gcnllr_pipeline
  "    find_pipeline_impl(type, config, [=] { return create(config); }, PipelinePriority::Background, firstFrameUsed);"
  [=[    if constexpr (requires { config.msaaSamples; }) {
      config.msaaSamples=std::max(1u,webgpu::g_graphicsConfig.msaaSamples);
      find_pipeline_impl(type,config,[=]{return create(config);},PipelinePriority::Background,firstFrameUsed);
      if(config.msaaSamples!=1) {
        auto offscreen=config;offscreen.msaaSamples=1;
        find_pipeline_impl(type,offscreen,[=]{return create(offscreen);},PipelinePriority::Background,firstFrameUsed);
      }
    } else {
      find_pipeline_impl(type,config,[=]{return create(config);},PipelinePriority::Background,firstFrameUsed);
    }]=])

# SDK canonical uber selection remains its own policy. Learned retail general
# states are always restored, subject to the actual device's capabilities.
# Only the retail packet renderer inserts that uber skip (adapt_window.cmake).
if(GCNLLR_RENDER_PIPELINE STREQUAL "retail" AND GCNLLR_RETAIL_DRAW_PACKETS)
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "      if (ubershader_mode() == 0 && ubershader_of(config) >= 0)"
    "      const bool retailGeneral=[&]{if constexpr(requires{config.vertexLayout;})return config.vertexLayout==1;else return false;}();\n      if (ubershader_mode() == 0 && !retailGeneral && ubershader_of(config) >= 0)")
endif()
gcnllr_draw_packet_replace(_gcnllr_pipeline
  "      // An ubershader pipeline a draw asked for in an earlier run: its shader"
  "      if(config.key.shader.use_dst_alpha && !webgpu::g_dualSourceBlendingSupported)continue;\n      // An ubershader pipeline a draw asked for in an earlier run: its shader")

if(GCNLLR_RENDER_PIPELINE STREQUAL "retail" AND GCNLLR_RETAIL_DRAW_PACKETS)
  set(_old_general [=[      if (gx::retail_general_supported(config)) {
        const auto general = gx::retail_general_config(config);
        find_pipeline_impl(ShaderType::GXCore, general,
            [general] { return gxcore::create_pipeline(general); },
            PipelinePriority::Background, 0u);
      }]=])
  gcnllr_draw_packet_replace(_gcnllr_pipeline "${_old_general}"
    "      prepare_retail_general(config);")
  set(_old_initial [=[  gx::PipelineConfig initial{};
  initial.msaaSamples = webgpu::g_graphicsConfig.msaaSamples;
  initial.cullMode = GX_CULL_BACK;
  initial.depthFunc = GX_LEQUAL;
  initial.depthCompare = initial.depthUpdate = true;
  initial.colorUpdate = initial.alphaUpdate = true;
  initial.dstAlpha = UINT32_MAX;
  const auto general = gx::retail_general_config(initial);
  find_pipeline_impl(ShaderType::GXCore, general,
      [general] { return gxcore::create_pipeline(general); },
      PipelinePriority::Background, 0u);]=])
  gcnllr_draw_packet_replace(_gcnllr_pipeline "${_old_initial}"
    "  prepare_common_general_states();")
  # Never queue a recipe the specialized builder would abort on. Rows with an
  # enum no renderer can use are dropped; general-only rows prepare only the
  # general shader. Learned general rows for variants no draw requests (the
  # depth emulation is off) are not prepared. All are counted in one line per
  # load; every row stays in the store.
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "    if (config.version != configVersion) {\n      continue;\n    }\n"
    [=[    if (config.version != configVersion) {
      continue;
    }
    if constexpr (std::is_same_v<PipelineConfig, gx::PipelineConfig>) {
      if (!gx::retail_config_valid(config)) {
        ++g_recipeLoadSkips.invalid;
        continue;
      }
      if (!gx::retail_specialized_supported(config)) {
        ++g_recipeLoadSkips.generalOnly;
        prepare_retail_general(config);
        ++acceptedRows;
        continue;
      }
    }
]=])
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "      if(config.key.shader.use_dst_alpha && !webgpu::g_dualSourceBlendingSupported)continue;\n      // An ubershader pipeline"
    [=[      if(config.key.shader.use_dst_alpha && !webgpu::g_dualSourceBlendingSupported)continue;
      if constexpr (requires { config.vertexLayout; }) {
        if (config.vertexLayout == 1 && !gx::retail_general_variant_enabled(config)) {
          ++g_recipeLoadSkips.depthVariants;
          continue;
        }
      }
      // An ubershader pipeline]=])
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "  size_t acceptedRows = 0;\n#ifdef AURORA_ENABLE_RMLUI"
    "  size_t acceptedRows = 0;\n  g_recipeLoadSkips = {};\n#ifdef AURORA_ENABLE_RMLUI")
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "      ShaderType::GXCore, gxcore::GXCorePipelineConfigVersion, gxcore::create_pipeline);\n#endif\n  return acceptedRows;"
    [=[      ShaderType::GXCore, gxcore::GXCorePipelineConfigVersion, gxcore::create_pipeline);
#endif
  if (const auto& skips = g_recipeLoadSkips; skips.invalid || skips.generalOnly || skips.depthVariants) {
    if (skips.invalid || skips.generalOnly)
      Log.warn("Pipeline recipes: skipped {} invalid rows; {} rows prepared for the general shader only; "
               "{} general depth-emulation variant rows not prepared (emulation off)",
               skips.invalid, skips.generalOnly, skips.depthVariants);
    else
      Log.info("Pipeline recipes: skipped 0 invalid rows; 0 rows prepared for the general shader only; "
               "{} general depth-emulation variant rows not prepared (emulation off)", skips.depthVariants);
  }
  return acceptedRows;]=])
endif()
