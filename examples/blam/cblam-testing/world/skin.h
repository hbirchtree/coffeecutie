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

/*! Skinning matrices as the shaders take them: three rows each, as Halo 1's
 * legacy shader does, so 64 nodes fit in 256 vertex uniform vectors */
inline void bone_rows(Span<Matf4 const> bones, Span<Vecf4> out)
{
    for(size_t b = 0; b < bones.size() && b * 3 + 2 < out.size(); b++)
        for(u32 r = 0; r < 3; r++)
            out[b * 3 + r] = Vecf4(bones[b][0][r], bones[b][1][r], bones[b][2][r], bones[b][3][r]);
}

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

/*! One node's skinning matrix `seconds` into `clip`, as pose_clip has it */
inline Matf4 pose_node(skin_clip_t const& clip, f32 seconds, bool loop, u32 node)
{
    if(clip.frames == 0 || node >= clip.nodes)
        return Matf4(1.f);
    auto const [f0, f1, t] = loop ? loop_frame(seconds * clip.rate, clip.frames)
                                  : once_frame(seconds * clip.rate, clip.frames);
    return clip.palette[f0 * clip.nodes + node] * (1.f - t) + clip.palette[f1 * clip.nodes + node] * t;
}

/*! Seconds on the clock units are posed by: an hour's wrap keeps f32 precise */
inline f32 pose_seconds(compo::time_point const& now)
{
    return std::fmod(std::chrono::duration<f32>(now.time_since_epoch()).count(), 3600.f);
}

} // namespace world
