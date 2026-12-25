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

/*! Two skinning matrices blended as rotation, scale and offset, so a node
 * that turns far between frames (a windmill's 5-frame turn) keeps its size */
inline Matf4 blend_pose(Matf4 const& a, Matf4 const& b, f32 t)
{
    if(t <= 0.f)
        return a;
    if(t >= 1.f)
        return b;
    auto linear = [&] { return a * (1.f - t) + b * t; };
    Matf3 const ma(a), mb(b);
    Vecf3 const sa(glm::length(ma[0]), glm::length(ma[1]), glm::length(ma[2]));
    Vecf3 const sb(glm::length(mb[0]), glm::length(mb[1]), glm::length(mb[2]));
    /* Mirrored or collapsed nodes have no rotation to take apart */
    if(std::min({sa.x, sa.y, sa.z, sb.x, sb.y, sb.z}) < 1e-6f || glm::determinant(ma) < 0.f ||
       glm::determinant(mb) < 0.f)
        return linear();
    auto const ra = glm::quat_cast(Matf3(ma[0] / sa.x, ma[1] / sa.y, ma[2] / sa.z));
    auto const rb = glm::quat_cast(Matf3(mb[0] / sb.x, mb[1] / sb.y, mb[2] / sb.z));
    if(std::abs(glm::dot(ra, rb)) > 0.9999f)
        return linear();
    Matf4       out = glm::mat4_cast(glm::slerp(ra, rb, t));
    Vecf3 const s   = glm::mix(sa, sb, t);
    out[0] *= s.x;
    out[1] *= s.y;
    out[2] *= s.z;
    out[3] = glm::mix(a[3], b[3], t);
    return out;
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
        out[i] = blend_pose(clip.palette[f0 * clip.nodes + i], clip.palette[f1 * clip.nodes + i], t);
}

/*! One node's skinning matrix `seconds` into `clip`, as pose_clip has it */
inline Matf4 pose_node(skin_clip_t const& clip, f32 seconds, bool loop, u32 node)
{
    if(clip.frames == 0 || node >= clip.nodes)
        return Matf4(1.f);
    auto const [f0, f1, t] = loop ? loop_frame(seconds * clip.rate, clip.frames)
                                  : once_frame(seconds * clip.rate, clip.frames);
    return blend_pose(clip.palette[f0 * clip.nodes + node], clip.palette[f1 * clip.nodes + node], t);
}

/*! Seconds on the clock units are posed by: an hour's wrap keeps f32 precise */
inline f32 pose_seconds(compo::time_point const& now)
{
    return std::fmod(std::chrono::duration<f32>(now.time_since_epoch()).count(), 3600.f);
}

} // namespace world
