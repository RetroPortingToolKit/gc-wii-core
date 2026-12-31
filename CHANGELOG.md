# Changelog

Consumer-visible changes that require action when bumping this core.

## Native picture extension

- Optional `gc_wii_native_picture_get_api` (`gcnllr/native_picture.h`): read the
  picture a scanout is about to show at its full size, with depth and overlay,
  with or without waiting for the GPU, and present another picture of any size. No action is needed when bumping; a
  consumer that does not look it up sees no change.

## Widescreen host target

- With widescreen selected (`GCNLLR_DISPLAY_FILL_WINDOW` or
  `GCNLLR_DISPLAY_PIXEL_ASPECT`), the GameCube EFB is rendered at
  round(640 x scale x expansion) by 480 x scale instead of a stretched 4:3
  target. `GCNLLR_DISPLAY_ASPECT` fixes the expansion; otherwise it follows
  the presented window and settles 250 ms after a resize. Rollback builds
  freeze it once the first EFB snapshot exists. Off is unchanged. `GCNLLR_WIDE_TARGET=0` restores
  the stretched target for comparison.
- Guest coordinates, copy sizes and RAM-visible bytes keep their logical
  dimensions. The display copy averages each logical column's host span.
  Owned texture views sample logical centers on a non-integer axis.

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
