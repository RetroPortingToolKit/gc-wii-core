# SPDX-License-Identifier: MIT
# Compose AFTER adapt_window/adapt_retail, retaining all existing adaptations.
if(GCNLLR_RENDER_PIPELINE STREQUAL "retail" AND GCNLLR_RETAIL_DRAW_PACKETS)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/total_fallback.py"
    "${CMAKE_CURRENT_LIST_DIR}/total_fallback.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/total_fallback_pipeline.inc"
    "${CMAKE_CURRENT_LIST_DIR}/retail_fallback.inc"
    "${CMAKE_CURRENT_LIST_DIR}/retail_fallback_api.hpp")
  set(_total_dir "${CMAKE_BINARY_DIR}/gcnllr-services/adapted")
  # This one generated header is used by the three composed gfx consumers and
  # native callers. No donor source or header is patched in place.
  foreach(_kind IN ITEMS header core uber draw)
    if(_kind STREQUAL "header")
      # adapt_resident_draw already added the native draw/geometry contract.
      # Extend that header rather than replacing it with the raw donor shape.
      set(_input "${_total_dir}/gxcore_draw.hpp")
      set(_output "${_total_dir}/gxcore_draw.hpp")
    elseif(_kind STREQUAL "core")
      set(_input "${_gcnllr_core_path}")
      set(_output "${_gcnllr_core_path}")
    elseif(_kind STREQUAL "draw")
      set(_input "${_gcnllr_draw_path}")
      set(_output "${_gcnllr_draw_path}")
    else()
      set(_input "${GXRUNTIME_DIR}/graphics/gxcore/src/gxcore_uber.cpp")
      set(_output "${_total_dir}/total_gxcore_uber.cpp")
    endif()
    execute_process(COMMAND "${GCNLLR_PYTHON_EXECUTABLE}" -B
      "${CMAKE_CURRENT_LIST_DIR}/total_fallback.py" --kind "${_kind}"
      --source "${_input}" --output "${_output}" --root "${CMAKE_CURRENT_LIST_DIR}"
      COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
  get_target_property(_total_sources gxruntime_gxcore SOURCES)
  list(FIND _total_sources src/gxcore_uber.cpp _total_uber_index)
  if(_total_uber_index EQUAL -1)
    message(FATAL_ERROR "Pinned GXCore general shader source differs")
  endif()
  list(REMOVE_ITEM _total_sources src/gxcore_uber.cpp)
  list(APPEND _total_sources "${_total_dir}/total_gxcore_uber.cpp")
  set_property(TARGET gxruntime_gxcore PROPERTY SOURCES "${_total_sources}")
  target_include_directories(aurora_gx BEFORE PRIVATE "${_total_dir}")
  target_compile_definitions(aurora_gx PRIVATE
    "GCNLLR_GXCORE_DRAW_HEADER=\"${_total_dir}/gxcore_draw.hpp\"")
  # Source-specific include directories precede target include directories.
  # Keep the donor directories needed by these relocated units, but make the
  # one adapted GXCore declaration authoritative even in included API headers.
  foreach(_source IN ITEMS "${_gcnllr_draw_path}" "${_gcnllr_pipeline_path}" "${_gcnllr_common_path}")
    get_source_file_property(_total_includes "${_source}" TARGET_DIRECTORY aurora_gx INCLUDE_DIRECTORIES)
    if(NOT _total_includes OR _total_includes STREQUAL "NOTFOUND")
      set(_total_includes)
    endif()
    list(PREPEND _total_includes "${_total_dir}")
    list(REMOVE_DUPLICATES _total_includes)
    set_property(SOURCE "${_source}" TARGET_DIRECTORY aurora_gx
      PROPERTY INCLUDE_DIRECTORIES "${_total_includes}")
  endforeach()
endif()
