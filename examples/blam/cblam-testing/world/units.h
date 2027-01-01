#pragma once

#include "../animation/animation.h"
#include "../components.h"
#include "skin.h"

#include <algorithm>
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

/*! A dead unit lies as its fall leaves it, `since` seconds in */
inline void pose_fallen(AnimationPlayback& anim, skin_clip_t const& clip, f32 since)
{
    anim.pose.resize(clip.nodes);
    pose_clip(clip, since, false, Span<Matf4>(anim.pose.data(), anim.pose.size()));
}

/*! Body points of a unit whose model says none */
inline constexpr f32 default_unit_vitality = 45.f;

/*! The material most of a piece's surfaces are, -1 without any */
inline i16 common_material(std::vector<i16> materials)
{
    std::sort(materials.begin(), materials.end());
    i16    out  = -1;
    size_t most = 0;
    for(size_t i = 0, n = 0; i < materials.size(); i += n)
    {
        n = static_cast<size_t>(std::upper_bound(materials.begin() + static_cast<std::ptrdiff_t>(i), materials.end(), materials[i]) - materials.begin()) - i;
        if(n > most)
            most = n, out = materials[i];
    }
    return out;
}

/*! Marks the hulls a headshot lands on: those its model says, else by node name */
inline void mark_heads(CollisionGeometry& hulls, blam::unit_armor_t const* armor)
{
    using flags_t = blam::damage_section_flags_t;
    if(armor && std::any_of(armor->parts.begin(), armor->parts.end(), [](auto const& part) {
           return stl_types::any_flag_of(part.flags, flags_t::headshotable);
       }))
        for(auto& hull : hulls.nodes)
        {
            auto const* part = armor->part(hull.material);
            hull.head        = part && stl_types::any_flag_of(part->flags, flags_t::headshotable);
        }
}

/*! A unit's vitality from its model (body, shield), else the default, and what it wears */
inline void arm_unit(
    BipedStatus& status, std::optional<Vecf2> const& vitality, std::shared_ptr<blam::unit_armor_t const> armor)
{
    status.armor      = std::move(armor);
    status.max_body   = vitality ? vitality->x : default_unit_vitality;
    status.max_shield = vitality ? vitality->y : 0.f;
    status.shield     = status.max_shield > 0.f ? 1.f : 0.f;
}

/*! Every effect a breaking object can play, for its loader to have ready */
template<typename Fn>
inline void each_effect(blam::breakage_t const* breakage, Fn&& fn)
{
    if(breakage)
        for(auto const& section : breakage->sections)
            for(auto const& response : section.responses)
                for(auto const* effects : {&response.effects, &response.waiting})
                    for(auto const& effect : *effects)
                        fn(effect);
}

} // namespace world
