# SPDX-License-Identifier: MIT
if(GCNLLR_RENDER_PIPELINE STREQUAL "retail" AND GCNLLR_RETAIL_DRAW_PACKETS)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/retail_fallback_pipeline.inc")
  target_include_directories(aurora_gx PRIVATE "${GXRUNTIME_DIR}/graphics/aurora/lib")
  target_compile_definitions(aurora_gx PRIVATE GCNLLR_SHADER_VALIDATION=$<BOOL:${GCNLLR_DEVELOPMENT}>)
  string(PREPEND _gcnllr_pipeline "#include \"${CMAKE_CURRENT_LIST_DIR}/retail_fallback_api.hpp\"\n")
  # Only the retail caller with a correct ready fallback may queue an exact
  # pipeline asynchronously. Other callers retain first-draw blocking.
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "if (priority == PipelinePriority::Normal) priority = PipelinePriority::Blocking;"
    "if (priority == PipelinePriority::Normal && !queuedNew) priority = PipelinePriority::Blocking;")
  # Build the general shader for every fixed-function state in the known
  # catalog. It must be ready too before initialization publishes completion.
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "    ++acceptedRows;"
    [=[    if constexpr (std::is_same_v<PipelineConfig, gx::PipelineConfig>) {
      if (gx::retail_general_supported(config)) {
        const auto general = gx::retail_general_config(config);
        find_pipeline_impl(ShaderType::GXCore, general,
            [general] { return gxcore::create_pipeline(general); },
            PipelinePriority::Background, 0u);
      }
    }
    ++acceptedRows;]=])
  file(READ "${CMAKE_CURRENT_LIST_DIR}/retail_fallback_pipeline.inc" _retail_fallback_functions)
  string(APPEND _gcnllr_pipeline "\n${_retail_fallback_functions}")
  # Even a new title with no manifest must enter gameplay with the general
  # shader compiled. Known manifests add the other fixed-function states.
  gcnllr_draw_packet_replace(_gcnllr_pipeline
    "  const size_t loadedCount = load_pipeline_cache();"
    [=[  const size_t loadedCount = load_pipeline_cache();
  gx::PipelineConfig initial{};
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
endif()
