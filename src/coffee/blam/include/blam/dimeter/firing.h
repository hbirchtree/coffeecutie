#pragma once

#include "effect.h"
#include "map.h"
#include "objects.h"

#include <algorithm>
#include <vector>

/* Halo 2's side of the firing overloads (see volta/blam_weapon_firing.h):
 * Halo 1's trigger is split into a trigger and the barrel it fires, and the
 * barrel holds the rate, rounds and magazine */
namespace blam::dimeter::obj {

/*! A trigger and its primary barrel */
struct firing_t
{
    trigger_t const* trigger{nullptr};
    barrel_t const*  barrel{nullptr};
};

/*! The weapon's triggers that fire a barrel, primary first */
template<typename V>
inline std::vector<firing_t> firing_modes(weapon_t const& w, map_container<V> const& map)
{
    std::vector<firing_t> out;
    auto const            barrels = map.span(w.barrels);
    for(auto const& trigger : map.span(w.triggers))
        if(auto const* barrel = trigger.primary_barrel.resolve(barrels))
            out.push_back({&trigger, barrel});
    return out;
}

inline f32 rate_of_fire(firing_t const& f)
{
    f32 const most = from_le(f.barrel->rounds_per_second.y);
    return most > 0.f ? most : from_le(f.barrel->rounds_per_second.x);
}

/*! Only a spewing trigger fires again while held */
inline bool repeats(firing_t const& f)
{
    return rate_of_fire(f) > 0.f &&
           static_cast<trigger_behavior_t>(from_le(static_cast<u16>(f.trigger->behavior))) ==
               trigger_behavior_t::spew;
}

/*! Shots one pull fires: a burst, as the battle rifle's */
inline i16 shots_per_pull(firing_t const& f)
{
    return std::max<i16>(from_le(f.barrel->shots_per_fire[1]), 1);
}

inline i16 rounds_per_shot(firing_t const& f)
{
    return f.barrel->rounds_per_shot();
}

inline f32 charging_time(firing_t const& f)
{
    bool const charges =
        static_cast<trigger_behavior_t>(from_le(static_cast<u16>(f.trigger->behavior))) ==
        trigger_behavior_t::charge;
    return charges ? from_le(f.trigger->charging_time) : 0.f;
}

/*! The barrel's second acceleration pair times its error */
inline f32 error_acceleration_time(firing_t const& f)
{
    return from_le(f.barrel->acceleration_time_2);
}

inline f32 error_deceleration_time(firing_t const& f)
{
    return from_le(f.barrel->deceleration_time_2);
}

inline f32 illumination_recovery_time(firing_t const& f)
{
    return from_le(f.barrel->illumination_recovery_time);
}

inline i16 projectiles_per_shot(firing_t const& f)
{
    return f.barrel->projectiles_per_shot();
}

/*! Spread in radians, `t` from at rest (0) to fully spread (1) */
inline f32 error_angle(firing_t const& f, f32 t)
{
    f32 const least = from_le(f.barrel->minimum_error);
    return glm::mix(
        std::max(from_le(f.barrel->error_angle.x), least),
        std::max(from_le(f.barrel->error_angle.y), least),
        std::clamp(t, 0.f, 1.f));
}

/*! How far apart a shot's projectiles go, radians */
inline f32 distribution_angle(firing_t const& f)
{
    return from_le(f.barrel->distribution_angle);
}

/*! What a hit pushes the struck along the shot by, from the barrel's
 * damage effect */
template<typename V>
inline f32 impact_acceleration(firing_t const& f, map_container<V> const& map)
{
    auto const jpt = map.template get<damage_effect_t>(f.barrel->damage_effect);
    return jpt ? from_le(jpt->instantaneous_acceleration) : 0.f;
}

/*! The sounds a barrel plays as it fires: its first firing effect's */
template<typename V>
inline std::vector<tag_reference<> const*> firing_sounds(firing_t const& f, map_container<V> const& map)
{
    auto const effects = map.span(f.barrel->firing_effects);
    return effects.empty() ? std::vector<tag_reference<> const*>{} : effect_sounds(map, effects[0].firing_effect);
}

inline f32 heat_per_round(firing_t const& f)
{
    return from_le(f.barrel->heat_generated_per_round);
}

inline f32 age_per_round(firing_t const& f)
{
    return from_le(f.barrel->age_generated_per_round);
}

/*! The magazine a barrel loads from; none for one that loads no rounds */
template<typename V>
inline magazine_t const* magazine_of(
    weapon_t const& w, firing_t const& f, map_container<V> const& map)
{
    auto const* magazine = f.barrel->magazine.resolve(map.span(w.magazines));
    return magazine && magazine->rounds_loaded_maximum() > 0 ? magazine : nullptr;
}

inline i16 rounds_loaded_maximum(magazine_t const& magazine)
{
    return magazine.rounds_loaded_maximum();
}

inline f32 reload_time(magazine_t const& magazine)
{
    return from_le(magazine.reload_time);
}

/*! Rounds one reload puts in; 0 tops the magazine up */
inline i16 rounds_reloaded(magazine_t const& magazine)
{
    return from_le(magazine.rounds_reloaded_raw);
}

inline f32 heat_loss_rate(weapon_t const& w)
{
    return from_le(w.heat_loss_per_second);
}

inline f32 heat_recovery_threshold(weapon_t const& w)
{
    return from_le(w.heat_recovery_threshold);
}

inline f32 overheated_threshold(weapon_t const& w)
{
    return from_le(w.overheated_threshold);
}

inline bool stops_at_maximum_age(weapon_t const&)
{
    return false;
}

} // namespace blam::dimeter::obj
