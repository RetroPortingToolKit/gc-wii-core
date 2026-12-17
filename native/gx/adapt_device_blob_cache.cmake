# SPDX-License-Identifier: MIT
# Compose the maintained SQLite persistence codec with a bounded decoded layer
# and batched writer. Keep Dawn's driver/backend key and the existing DB schema.
# The donor load/store callbacks are replaced whole; its schema, statements,
# prune and shutdown are retained under internal names.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/device_blob_cache.inc")
string(FIND "${_gcnllr_device_cache}" "size_t load_from_cache(" _load)
string(FIND "${_gcnllr_device_cache}" "void store_to_cache(" _store)
string(FIND "${_gcnllr_device_cache}" "void cache_prune() {" _prune)
if(_load LESS 0 OR _store LESS _load OR _prune LESS _store)
  message(FATAL_ERROR "Pinned device blob cache boundaries differ")
endif()
string(SUBSTRING "${_gcnllr_device_cache}" 0 ${_load} _prefix)
string(SUBSTRING "${_gcnllr_device_cache}" ${_prune} -1 _tail)
gcnllr_draw_packet_replace(_tail "void cache_prune() {" "static void prune_device_blobs() {")
gcnllr_draw_packet_replace(_tail "void cache_shutdown() {" "static void shutdown_device_blobs() {")
file(READ "${CMAKE_CURRENT_LIST_DIR}/device_blob_cache.inc" _layer)
gcnllr_draw_packet_replace(_tail "} // namespace aurora::webgpu"
  "${_layer}\n} // namespace aurora::webgpu")
set(_gcnllr_device_cache "${_prefix}${_tail}")
string(PREPEND _gcnllr_device_cache "#include <gcnllr/worker_clock.hpp>\n#include <algorithm>\n#include <condition_variable>\n#include <deque>\n#include <filesystem>\n#include <fstream>\n#include <memory>\n#include <thread>\n#include <unordered_map>\n#include \"${CMAKE_CURRENT_LIST_DIR}/hitch_sink.hpp\"\n")
target_include_directories(aurora_core PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../include")
