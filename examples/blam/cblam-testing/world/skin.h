#pragma once

#include "placement.h"

#include <vector>

namespace world {

/*! An animation baked to skinning matrices per frame, frame-major */
struct skin_clip_t
{
    u32                frames{0};
    u32                nodes{0};
    f32                rate{30.f}; /*!< Frames a second */
    std::vector<Matf4> palette;
};

/*! The most nodes a skinned draw takes (bones[] in fragments/skin.glsl) */
inline constexpr u32 max_skin_nodes = 64;

/*! `clip`'s skinning matrices `seconds` into it, looping or held on its
 * last frame, between frames blended */
inline void pose_clip(skin_clip_t const& clip, f32 seconds, bool loop, Span<Matf4> out)
{
    if(clip.frames == 0)
        return;
    auto const [f0, f1, t] = loop ? loop_frame(seconds * clip.rate, clip.frames)
                                  : once_frame(seconds * clip.rate, clip.frames);
    u32 const n = std::min<u32>(clip.nodes, static_cast<u32>(out.size()));
    for(u32 i = 0; i < n; i++)
        out[i] = clip.palette[f0 * clip.nodes + i] * (1.f - t) + clip.palette[f1 * clip.nodes + i] * t;
}

} // namespace world
