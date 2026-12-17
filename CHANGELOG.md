# Changelog

Consumer-visible changes that require action when bumping this core.

## Shared input and presentation cores (gc-wii-core#24)

- `native/gx` now requires the consumer to add the `recomp-input::core` and
  `retro-runtime::presentation` targets before including
  `native/gx/CMakeLists.txt`. Use each project's pinned
  RetroPortingToolKit/recomp-input-core and recomp-presentation-core, for
  example with `add_subdirectory` while `project()` is active.
- `gamecube_input.hpp` profiles are `std::array<ri_player, 4>`. The v1
  `controllers.cfg` text format is unchanged. Use `device_key()` and
  `set_device_key()` instead of the removed `Port::device`, and
  `connected_devices()` now returns `ri_device` snapshots.
- The final scanout viewport and `image_pointer()` use the core's
  `compute_adaptive_presentation_layout`. The geometry is unchanged.
