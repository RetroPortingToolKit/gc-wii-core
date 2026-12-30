# SPDX-License-Identifier: MIT
# Share one renderer-owned selector with source-build preflight and receipts.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_LIST_DIR}/recipe_abi.json"
  "${CMAKE_CURRENT_LIST_DIR}/recipe_abi_variants.json"
  "${CMAKE_CURRENT_LIST_DIR}/recipe_abi.py")
set(_recipe_packets OFF)
if(GCNLLR_RETAIL_DRAW_PACKETS)
  set(_recipe_packets ON)
endif()
set(_recipe_abi_path "${CMAKE_BINARY_DIR}/gcnllr-services/renderer-recipe-abi.json")
execute_process(COMMAND "${GCNLLR_PYTHON_EXECUTABLE}" -B
  "${CMAKE_CURRENT_LIST_DIR}/recipe_abi.py"
  --render-pipeline "${GCNLLR_RENDER_PIPELINE}" --gpu-frame-packets "${_recipe_packets}"
  --output "${_recipe_abi_path}" COMMAND_ERROR_IS_FATAL ANY)
file(READ "${_recipe_abi_path}" _recipe_abi)
string(JSON _recipe_endian GET "${_recipe_abi}" endianness)
string(JSON _recipe_types LENGTH "${_recipe_abi}" types)
if(NOT _recipe_endian STREQUAL "little" OR NOT _recipe_types EQUAL 4)
  message(FATAL_ERROR "Renderer recipe ABI metadata must describe the four little-endian recipe types")
endif()
set(_recipe_assertions "")
foreach(_type RANGE 0 3)
  string(JSON _id GET "${_recipe_abi}" types ${_type} type)
  string(JSON _version GET "${_recipe_abi}" types ${_type} config_version)
  string(JSON _size GET "${_recipe_abi}" types ${_type} config_size)
  if(NOT _id EQUAL _type)
    message(FATAL_ERROR "Renderer recipe ABI types must be ordered by their enum ID")
  endif()
  string(APPEND _recipe_assertions "static_assert(recipe_abis()[${_type}].version == ${_version} && recipe_abis()[${_type}].size == ${_size}, \"Configured recipe ABI differs from compiled renderer\");\n")
endforeach()
