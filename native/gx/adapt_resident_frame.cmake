# SPDX-License-Identifier: MIT
# A draw record only contains a raw host pointer. The frame packet owns each
# referenced mesh until its deferred GPU encoding has consumed that record.
set(_resident_packet "struct FramePacket {\n  RenderPassList renderPasses;")
string(FIND "${_gcnllr_common}" "${_resident_packet}" _resident_packet_offset)
if(_resident_packet_offset LESS 0)
  message(FATAL_ERROR "Pinned native frame owner differs")
endif()
string(REPLACE "${_resident_packet}"
  "${_resident_packet}\n#ifdef AURORA_ENABLE_GXCORE\n  std::vector<gxcore::ResidentMesh> residentGeometry;\n#endif"
  _gcnllr_common "${_gcnllr_common}")
set(_resident_retain "void queue_palette_conv(tex_palette_conv::ConvRequest req) {")
string(REPLACE "${_resident_retain}"
  "#ifdef AURORA_ENABLE_GXCORE\nvoid gxcore::retain_resident_geometry(const gxcore::ResidentMesh& geometry) {\n  current_frame_packet().residentGeometry.push_back(geometry);\n}\n#endif\n${_resident_retain}"
  _gcnllr_common "${_gcnllr_common}")

# Independently rasterize the same immutable native job at display resolution.
# Keep the original EFB/copy/cache/CPU route authoritative at all scales.
set(_raster_anchor "void resolve_pass(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,")
string(FIND "${_gcnllr_common}" "${_raster_anchor}" _raster_offset)
if(_raster_offset LESS 0)
  message(FATAL_ERROR "Pinned native raster render boundary differs")
endif()
string(REPLACE "${_raster_anchor}"
  "#include \"${CMAKE_CURRENT_LIST_DIR}/native_raster.inc\"\n${_raster_anchor}"
  _gcnllr_common "${_gcnllr_common}")
# Optional native picture extension: note each recorded draw, then divide a
# pass at its last perspective draw. Neither does anything without a capture.
string(REPLACE "${_raster_anchor}"
  "#include \"${CMAKE_CURRENT_LIST_DIR}/picture_layers.inc\"\n${_raster_anchor}"
  _gcnllr_common "${_gcnllr_common}")
gcnllr_draw_packet_replace(_gcnllr_common "static inline void push_command(CommandType type, const Command::Data& data) {"
  "static void machine_note_draw(const Command& command);\nstatic inline void push_command(CommandType type, const Command::Data& data) {")
gcnllr_draw_packet_replace(_gcnllr_common "  if (type == CommandType::Draw)\n    g_nextDrawFlat = -1;"
  "  if (type == CommandType::Draw) {\n    machine_note_draw(renderPass.commands.back());\n    g_nextDrawFlat = -1;\n  }")
gcnllr_draw_packet_replace(_gcnllr_common "  TextureHandle resolveTarget;"
  "  TextureHandle resolveTarget;\n  TextureHandle rasterCopy;")
gcnllr_draw_packet_replace(_gcnllr_common "  prevPass.resolveFormat = resolveFormat;"
  "  prevPass.resolveFormat = resolveFormat;\n  record_raster_copy(prevPass);")
gcnllr_draw_packet_replace(_gcnllr_common "struct CachedBindGroup {"
  "struct CachedBindGroup {\n  wgpu::BindGroup rasterGroup;")
gcnllr_draw_packet_replace(_gcnllr_common "    g_cachedBindGroups.clear();"
  "    g_cachedBindGroups.clear();\n    rasterCopies.clear();")
gcnllr_draw_packet_replace(_gcnllr_common [=[  const auto id = xxh3_hash(descriptor);
  std::lock_guard lock{g_bindGroupCacheMutex};]=] [=[  auto id = xxh3_hash(descriptor);
  auto display=descriptor;
  std::vector<WGPUBindGroupEntry> storage;
  const bool paired=raster_bindings(display,storage);
  if(paired)id=xxh3_hash(display,id);
  std::lock_guard lock{g_bindGroupCacheMutex};]=])
gcnllr_draw_packet_replace(_gcnllr_common "    g_cachedBindGroups.emplace(id, CachedBindGroup{"
  [=[    wgpu::BindGroup raster;
    if(paired)raster=wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(g_device.Get(),&display));
    g_cachedBindGroups.emplace(id, CachedBindGroup{
                                       .rasterGroup = std::move(raster),]=])
gcnllr_draw_packet_replace(_gcnllr_common "  return it->second.bindGroup;"
  "  if(machineEncodingScale>1 && it->second.rasterGroup)return it->second.rasterGroup;\n  return it->second.bindGroup;")
set(_raster_copy "  if (passInfo.captureDepthSnapshot && !frame_interp::encoding_interpolated()) {")
string(FIND "${_gcnllr_common}" "${_raster_copy}" _raster_offset)
if(_raster_offset LESS 0)
  message(FATAL_ERROR "Pinned native raster snapshot boundary differs")
endif()
string(REPLACE "${_raster_copy}" [=[
  if (machineEncodingScale==1 && machineRasterScale>1 && !passInfo.offscreen &&
      passInfo.colorView.Get()==webgpu::g_frameBuffer.view.Get()) {
    auto enhanced=passInfo;
    enhanced.colorView=machineRasterColor.view;
    enhanced.resolveView=passInfo.msaaSamples>1?machineRasterResolved.view:nullptr;
    enhanced.depthStencilView=machineRasterDepth.view;
    enhanced.copySourceTexture=machineRasterResolved.texture;
    enhanced.copySourceView=machineRasterResolved.view;
    enhanced.copySourceDepthView=machineRasterDepth.view;
    enhanced.targetSize=machineRasterColor.size;
    enhanced.resolveTarget=passInfo.rasterCopy;
    if(enhanced.resolveTarget) {
      enhanced.resolveRect.x*=machineRasterScale;enhanced.resolveRect.y*=machineRasterScale;
      enhanced.resolveRect.width*=machineRasterScale;enhanced.resolveRect.height*=machineRasterScale;
    }
    enhanced.captureDepthSnapshot=false;enhanced.observable=true;
    enhanced.machineClearRect.x*=machineRasterScale;enhanced.machineClearRect.y*=machineRasterScale;
    enhanced.machineClearRect.width*=machineRasterScale;enhanced.machineClearRect.height*=machineRasterScale;
    machineEncodingScale=machineRasterScale;
    render(cmd,frame,enhanced,passIndex);
    machineEncodingScale=1;
  }
  if (passInfo.captureDepthSnapshot && !frame_interp::encoding_interpolated()) {
]=] _gcnllr_common "${_gcnllr_common}")
string(REPLACE "pass.SetViewport(vp.left, vp.top, vp.width, vp.height, minDepth, maxDepth);"
 "pass.SetViewport(vp.left*machineEncodingScale, vp.top*machineEncodingScale, vp.width*machineEncodingScale, vp.height*machineEncodingScale, minDepth, maxDepth);"
 _gcnllr_common "${_gcnllr_common}")
foreach(_raster_coord x y width height)
 string(REPLACE "static_cast<uint32_t>(sc.${_raster_coord})" "static_cast<uint32_t>(sc.${_raster_coord}*machineEncodingScale)"
   _gcnllr_common "${_gcnllr_common}")
endforeach()
