// SPDX-License-Identifier: MIT
#pragma once
#include "gcnllr/native_gx.h"
#include <retro_presentation/layout.hpp>
#include <algorithm>
#include <climits>
#include <cmath>

namespace gcnllr {
// SDL mouse coordinates are logical window units. Presentation dimensions are
// physical pixels and may include letterboxing or a different display scale.
// The fit and inverse mapping are recomp-presentation-core's adaptive layout,
// the same geometry the renderer uses for its final scanout viewport.
inline GcnllrNativeGxPointer image_pointer(float x,float y,unsigned buttons,
    unsigned width,unsigned height,unsigned pixels_x,unsigned pixels_y,
    unsigned image_x,unsigned image_y) {
    if(!width || !height || !pixels_x || !pixels_y || !image_x || !image_y ||
       pixels_x>INT_MAX || pixels_y>INT_MAX || image_x>INT_MAX || image_y>INT_MAX ||
       !std::isfinite(x) || !std::isfinite(y))return {};
    namespace presentation=retro::presentation;
    const auto layout=presentation::compute_adaptive_presentation_layout(
        int(pixels_x),int(pixels_y),int(image_x),int(image_y));
    float image_px=0,image_py=0;
    if(!presentation::presentation_point_to_logical(layout,int(image_x),int(image_y),
           float(double(x)*pixels_x/width),float(double(y)*pixels_y/height),&image_px,&image_py))
        return {};
    return {1,buttons&7u,uint16_t(std::clamp(std::lround(double(image_px)*65535/image_x),0l,65535l)),
                        uint16_t(std::clamp(std::lround(double(image_py)*65535/image_y),0l,65535l))};
}
}
