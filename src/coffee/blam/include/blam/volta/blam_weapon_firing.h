#pragma once

#include "../common/projectile.h"
#include "blam_globals.h"
#include "blam_stl.h"
#include "blam_unit.h"

#include <vector>

/* Halo 1's side of the firing overloads: a firing mode is a trigger, which
 * holds its rate, rounds, magazine and heat. Other games overload the same
 * names for their own weapon tags */
namespace blam::scn {

/*! The weapon's triggers, primary first */
template<typename V>
inline semantic::Span<weapon::trigger_t const> firing_modes(
    weapon const& w, map_container<V> const& map)
{
    auto triggers = w.triggers.data(map.magic);
    return triggers.has_value() ? triggers.value() : semantic::Span<weapon::trigger_t const>{};
}

/*! Shots a second; zero fires once a pull */
inline f32 rate_of_fire(weapon::trigger_t const& trigger)
{
    return trigger.maximum_rate_of_fire.y > 0.f ? trigger.maximum_rate_of_fire.y
                                                : trigger.maximum_rate_of_fire.x;
}

/*! Fires again while held */
inline bool repeats(weapon::trigger_t const& trigger)
{
    using flags_t = weapon::trigger_t::flags_t;
    return rate_of_fire(trigger) > 0.f &&
           (trigger.flags & flags_t::does_not_repeat_automatically) == flags_t::none;
}

/*! Shots one pull fires; Halo 1 has no bursts */
inline i16 shots_per_pull(weapon::trigger_t const&)
{
    return 1;
}

inline i16 rounds_per_shot(weapon::trigger_t const& trigger)
{
    return trigger.rounds_per_shot;
}

/*! Seconds held to a full charge, zero when it does not charge */
inline f32 charging_time(weapon::trigger_t const& trigger)
{
    return trigger.charging_time;
}

/*! Seconds held fire takes to spread to its widest, and let go to narrow */
inline f32 error_acceleration_time(weapon::trigger_t const& trigger)
{
    return trigger.error_acceleration_time;
}

inline f32 error_deceleration_time(weapon::trigger_t const& trigger)
{
    return trigger.error_deceleration_time;
}

inline f32 illumination_recovery_time(weapon::trigger_t const& trigger)
{
    return trigger.illumination_recovery_time;
}

inline f32 heat_per_round(weapon::trigger_t const& trigger)
{
    return trigger.heat_generated_per_round;
}

inline f32 age_per_round(weapon::trigger_t const& trigger)
{
    return trigger.age_generated_per_round;
}

/*! The magazine a trigger loads from; none for one that loads no rounds,
 * such as an energy weapon's */
template<typename V>
inline weapon::magazine_t const* magazine_of(
    weapon const& w, weapon::trigger_t const& trigger, map_container<V> const& map)
{
    auto magazines = w.magazines.data(map.magic);
    if(trigger.magazine < 0 || !magazines.has_value() ||
       static_cast<size_t>(trigger.magazine) >= magazines.value().size())
        return nullptr;
    auto const& magazine = magazines.value()[trigger.magazine];
    return magazine.rounds_loaded_maximum > 0 ? &magazine : nullptr;
}

inline i16 rounds_loaded_maximum(weapon::magazine_t const& magazine)
{
    return magazine.rounds_loaded_maximum;
}

inline f32 reload_time(weapon::magazine_t const& magazine)
{
    return magazine.reload_time;
}

/*! Rounds one reload puts in; 0 tops the magazine up */
inline i16 rounds_reloaded(weapon::magazine_t const& magazine)
{
    return magazine.rounds_reloaded;
}

/*! Heat lost a second */
inline f32 heat_loss_rate(weapon const& w)
{
    return w.heat_loss_rate;
}

/*! Heat a vented weapon fires again below */
inline f32 heat_recovery_threshold(weapon const& w)
{
    return w.heat_recovery_threshold;
}

/*! Heat it vents at; zero when it never does */
inline f32 overheated_threshold(weapon const& w)
{
    return w.overheated_threshold;
}

/*! A flat battery stops it */
inline bool stops_at_maximum_age(weapon const& w)
{
    using flags_t = weapon::weapon_flags_t;
    return (w.weapon_flags & flags_t::cannot_fire_at_maximum_age) != flags_t::none;
}

/*! What is held forbids throwing grenades */
inline bool prevents_grenades(weapon const& w)
{
    using flags_t = weapon::weapon_flags_t;
    return (w.weapon_flags & flags_t::prevents_grenade_throwing) != flags_t::none;
}

/*! How a projectile flies and lands; the tag's speeds are per tick */
template<typename V>
inline projectile_flight_t flight_of(projectile const& p, map_container<V> const& map)
{
    using to   = projectile_flight_t::response_t;
    using from = projectile::response_t;
    static constexpr f32 ticks = 30.f;
    auto const response = [](from r) {
        switch(r)
        {
        case from::detonate:
            return to::detonate;
        case from::reflect:
            return to::reflect;
        case from::overpenetrate:
            return to::overpenetrate;
        case from::attach:
            return to::attach;
        default:
            return to::disappear;
        }
    };
    projectile_flight_t out{
        .gravity          = p.air_gravity_scale,
        .initial_velocity = p.initial_velocity * ticks,
        .final_velocity   = p.final_velocity * ticks,
        .maximum_range    = p.maximum_range,
        .guided_velocity  = p.guided_angular_velocity,
        .timer            = p.timer,
        .oriented = (p.projectile_flags & projectile::flags_t::oriented_along_velocity) != projectile::flags_t::none,
    };
    switch(p.detonation_timer_starts)
    {
    case projectile::timer_starts_t::immediately:
        out.timer_starts = projectile_flight_t::timer_starts_t::immediately;
        break;
    case projectile::timer_starts_t::after_first_bounce:
        out.timer_starts = projectile_flight_t::timer_starts_t::after_first_bounce;
        break;
    default:
        out.timer_starts = projectile_flight_t::timer_starts_t::when_at_rest;
        break;
    }
    if(auto responses = p.material_responses.data(map.magic); responses.has_value())
        for(auto const& r : responses.value())
            out.materials.push_back({
                .response               = response(r.default_response),
                .potential              = response(r.potential_response),
                .conditional = r.potential_flags != 0 || r.potential_and.y > 0.f || r.potential_between.y > 0.f ||
                               r.potential_skip_fraction > 0.f,
                .only_units             = (r.potential_flags & 0x1) != 0,
                .never_units            = (r.potential_flags & 0x2) != 0,
                .skip_fraction          = r.potential_skip_fraction,
                .angle                  = r.potential_between,
                .velocity               = r.potential_and * ticks,
                .parallel_friction      = r.parallel_friction,
                .perpendicular_friction = r.perpendicular_friction,
            });
    return out;
}

/*! The globals' grenades, in the order they are carried */
template<typename V>
inline std::vector<grenade_kind_t> grenade_kinds(map_container<V> const& map)
{
    std::vector<grenade_kind_t> out;
    tag_index_view<V>           index(map);
    auto                        tag = index.tag_of("globals\\globals");
    if(!tag.has_value())
        return out;
    auto globals = (*tag)->template data<globals::globals>(map.magic);
    if(!globals.has_value())
        return out;
    auto grenades = globals.value()->grenades.data(map.magic);
    if(!grenades.has_value())
        return out;
    for(auto const& grenade : grenades.value())
        out.push_back({
            .equipment       = grenade.equipment.tag_id.value(),
            .projectile      = grenade.projectile.tag_id.value(),
            .throwing_effect = grenade.throwing_effect.tag_id.value(),
            .most            = static_cast<u16>(std::max<i16>(grenade.maximum_count, 0)),
        });
    return out;
}

} // namespace blam::scn

/* Found by the map's own namespace */
namespace blam {
using scn::grenade_kinds;
} // namespace blam
