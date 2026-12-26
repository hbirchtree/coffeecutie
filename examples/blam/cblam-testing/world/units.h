#pragma once

#include "../animation/animation.h"
#include "../components.h"
#include "skin.h"

#include <memory>
#include <optional>
#include <string_view>

namespace world {

/*! A placed Halo 2/3 unit's body: a box to the shoulders and its head on
 * top, upright on its feet, so shots find it and tell a headshot */
inline ObjectPhysics standing_body(f32 scale)
{
    auto       geometry = std::make_shared<CollisionGeometry>();
    auto const box      = [&](f32 r, f32 z0, f32 z1, bool head) {
        auto& node = geometry->nodes.emplace_back();
        for(f32 x : {-r, r})
            for(f32 y : {-r, r})
                for(f32 z : {z0, z1})
                    node.points.push_back(Vecf3(x, y, z) * scale);
        node.head = head;
    };
    box(.15f, 0.f, .55f, false);
    box(.1f, .55f, .72f, true);
    return ObjectPhysics{.collision = std::move(geometry), .mass = 100.f, .upright = true};
}

/*! The coll node shots on which are headshots, in every game */
inline constexpr std::string_view head_node = "head";

/*! A unit's body from hulls on its bones: upright, as Halo 1's bipeds, the
 * hulls following the pose its loader feeds; none without hulls */
inline std::optional<ObjectPhysics> hull_body(std::shared_ptr<CollisionGeometry> hulls)
{
    if(!hulls || hulls->nodes.empty())
        return std::nullopt;
    return ObjectPhysics{.collision = std::move(hulls), .mass = 100.f, .upright = true};
}

/*! A body posed by its loader takes `clip` at `seconds`, looping */
inline void pose_body(AnimationPlayback& anim, skin_clip_t const& clip, f32 seconds)
{
    anim.pose.resize(clip.nodes);
    pose_clip(clip, seconds, true, Span<Matf4>(anim.pose.data(), anim.pose.size()));
}

/*! Body points of a unit whose model says none */
inline constexpr f32 default_unit_vitality = 45.f;

/*! A unit's vitality from its model (body, shield), else the default */
inline void arm_unit(BipedStatus& status, std::optional<Vecf2> const& vitality)
{
    status.max_body   = vitality ? vitality->x : default_unit_vitality;
    status.max_shield = vitality ? vitality->y : 0.f;
    status.shield     = status.max_shield > 0.f ? 1.f : 0.f;
}

} // namespace world
