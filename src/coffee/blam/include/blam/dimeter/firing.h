#pragma once

#include "../common/projectile.h"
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

/*! What a projectile makes answering so, by material */
template<typename V>
inline material_effect_t const* impact_effect_of(projectile_t const& p, map_container<V> const& map, landing_effect_t slot)
{
    auto const foot = map.template get<material_effects_t>(p.material_effects.tag_id);
    if(!foot)
        return nullptr;
    auto const effects = map.span(foot->effects);
    auto const index = static_cast<size_t>(slot);
    return index < effects.size() ? &effects[index] : nullptr;
}

/*! A response's sounds: a sound itself, or an effect's */
template<typename V>
inline void response_sounds(
    map_container<V> const& map, material_response_t const& r, std::vector<tag_reference<> const*>& out)
{
    if(r.tag.matches(tag_class_t::snd))
        out.push_back(&r.tag);
    else if(r.tag.matches(tag_class_t::effe))
        for(auto const* sound : effect_sounds(map, r.tag))
            out.push_back(sound);
}

/*! Every sound the barrel's shots can make landing, to load up front */
template<typename V>
inline std::vector<tag_reference<> const*> impact_sounds(projectile_t const& p, map_container<V> const& map, landing_effect_t slot)
{
    std::vector<tag_reference<> const*> out;
    if(auto const* effect = impact_effect_of(p, map, slot))
        for(auto const* block : {&effect->sounds, &effect->effects})
            for(auto const& r : map.span(*block))
                response_sounds(map, r, out);
    return out;
}

/*! How a shot answers landing on global material `material`: that
 * material's responses, else its nearest parent's */
template<typename V>
inline std::vector<material_response_t const*> impact_responses(
    projectile_t const& p, map_container<V> const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<material_response_t const*> out;
    auto const* effect  = impact_effect_of(p, map, slot);
    auto const  globals = map.template find<matg::globals_t>();
    if(!effect || !globals)
        return out;
    auto const  materials = map.span(globals->materials);
    auto const* m         = material >= 0 && static_cast<size_t>(material) < materials.size()
                                ? &materials[static_cast<size_t>(material)]
                                : nullptr;
    for(u32 depth = 0; m && out.empty() && depth < 8; depth++)
    {
        for(auto const* block : {&effect->sounds, &effect->effects})
            for(auto const& r : map.span(*block))
                if(r.material.value() == m->name.value())
                    out.push_back(&r);
        auto const parent = m->parent_name.value();
        m                 = nullptr;
        for(auto const& candidate : materials)
            if(parent && candidate.name.value() == parent)
                m = &candidate;
    }
    return out;
}

/*! What a shot sounds like landing on global material `material` */
template<typename V>
inline std::vector<tag_reference<> const*> impact_sounds(projectile_t const& p, map_container<V> const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(p, map, material, slot))
        response_sounds(map, *r, out);
    return out;
}

/*! The effects a shot plays landing on global material `material` */
template<typename V>
inline std::vector<tag_reference<> const*> impact_effects(projectile_t const& p, map_container<V> const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(p, map, material, slot))
        if(r->tag.matches(tag_class_t::effe))
            out.push_back(&r->tag);
    return out;
}

/*! Every effect the barrel's shots can play landing, to load up front */
template<typename V>
inline std::vector<tag_reference<> const*> impact_effects(projectile_t const& p, map_container<V> const& map, landing_effect_t slot)
{
    std::vector<tag_reference<> const*> out;
    if(auto const* effect = impact_effect_of(p, map, slot))
        for(auto const& r : map.span(effect->effects))
            if(r.tag.matches(tag_class_t::effe))
                out.push_back(&r.tag);
    return out;
}

/*! What a shot does to what it hits: how much, its range, and of what kind */
struct shot_damage_t
{
    Vecf2         damage{0.f};
    damage_kind_t kind;
};

template<typename V>
inline shot_damage_t shot_damage(projectile_t const& p, map_container<V> const& map)
{
    auto const jpt = map.template get<damage_effect_t>(p.impact_damage.tag_id);
    if(!jpt)
        return {};
    return {jpt->damage_upper_bound, damage_kind_of(*jpt.data)};
}

/*! What a model wears against `table`, as its collision materials say */
template<typename V>
inline std::shared_ptr<unit_armor_t const> unit_armor(
    object_t const& object, map_container<V> const& map, std::shared_ptr<damage_table_t const> const& table)
{
    auto const  model       = map.template get<hlmt_t>(object.model.tag_id);
    auto const* globals_tag = map.globals();
    auto const* globals     = globals_tag ? globals_tag->template data<matg::globals_t>(map.magic()) : nullptr;
    if(!model || !globals)
        return nullptr;
    std::vector<u32> names;
    if(auto const coll = map.template get<coll::model_t>(model->collision_model.tag_id))
        for(auto const& material : map.span(coll->materials))
            names.push_back(material.name.value());
    auto out   = std::make_shared<unit_armor_t>(unit_armor_of(map, *globals, *model.data, names));
    out->table = table;
    return out;
}

/*! The map's damage table */
template<typename V>
inline std::shared_ptr<damage_table_t const> damage_table(map_container<V> const& map)
{
    auto const* tag     = map.globals();
    auto const* globals = tag ? tag->template data<matg::globals_t>(map.magic()) : nullptr;
    return globals ? damage_table_of(map, *globals) : nullptr;
}

/*! What a damage effect does around where it goes off, none without a radius */
template<typename V, typename Id>
inline std::optional<detonation_t> blast_of(Id const& damage, map_container<V> const& map)
{
    auto const jpt = map.template get<damage_effect_t>(damage);
    if(!jpt || jpt->radius.y <= 0.f)
        return std::nullopt;
    return detonation_t{jpt->radius, jpt->damage_upper_bound, jpt->instantaneous_acceleration, damage_kind_of(*jpt.data)};
}

/*! What a response's damage effect does around the object, none without a radius */
template<typename V>
inline std::optional<detonation_t> response_blast(model_damage_response_t const& response, map_container<V> const& map)
{
    return blast_of(response.transition_damage.tag_id, map);
}

inline std::array<tag_reference<> const*, 1> response_effects(model_damage_response_t const& response)
{
    return {&response.transition_effect};
}

/*! How an object breaks, null when it does not */
template<typename V>
inline std::shared_ptr<breakage_t const> breakage(
    object_t const& object, map_container<V> const& map, std::shared_ptr<damage_table_t const> const& table, u16 game)
{
    auto const model = map.template get<hlmt_t>(object.model.tag_id);
    auto const info  = model ? map.span(model->damage_info) : decltype(map.span(model->damage_info)){};
    return info.empty() ? nullptr : breakage_of(map, info[0], unit_armor(object, map, table), game);
}

/*! The barrel's projectile's detonation damage, none when it only hurts what it strikes */
template<typename V>
inline std::optional<detonation_t> detonation(projectile_t const& p, map_container<V> const& map)
{
    return blast_of(p.detonation_damage.tag_id, map);
}

/*! How much a model takes: body and shield vitality, none when it says nothing */
template<typename V>
inline std::optional<Vecf2> vitality(object_t const& object, map_container<V> const& map)
{
    auto const model = map.template get<hlmt_t>(object.model.tag_id);
    auto const info  = model ? map.span(model->damage_info) : decltype(map.span(model->damage_info)){};
    if(!model || info.empty() || info[0].maximum_vitality <= 0.f)
        return std::nullopt;
    return Vecf2(info[0].maximum_vitality, std::max(info[0].maximum_shield_vitality, 0.f));
}

/*! How fast the barrel's projectile flies, world units a second; 0 when it
 * has none */
template<typename V>
inline f32 projectile_speed(projectile_t const& p, map_container<V> const& map)
{
    return std::max(p.initial_velocity, 0.f);
}

/*! The effects, contrails and light volumes riding on the barrel's projectile */
template<typename V>
inline std::vector<tag_reference<> const*> projectile_effects(projectile_t const& p, map_container<V> const& map)
{
    std::vector<tag_reference<> const*> out;
    for(auto const& attachment : map.span(p.attachments))
            if(attachment.type.matches(tag_class_t::effe) || attachment.type.matches(tag_class_t::cont) ||
               attachment.type.matches(tag_class_t::MGS2))
                out.push_back(reinterpret_cast<tag_reference<> const*>(&attachment.type));
    return out;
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

/*! Rounds a weapon comes with, past the first magazine */
inline i16 rounds_total_initial(magazine_t const& magazine)
{
    return magazine.rounds_total_initial();
}

/*! Rounds that can be carried past the first magazine */
inline i16 rounds_reserved_maximum(magazine_t const& magazine)
{
    return magazine.rounds_inventory_maximum();
}

/*! Rounds an ammo pack gives a weapon with this magazine, 0 if it is not for it */
template<typename V>
inline i16 rounds_of_pack(magazine_t const& magazine, map_container<V> const& map, u32 pack)
{
    for(auto const& entry : map.span(magazine.equipment))
        if(entry.equipment.tag_id.value() == pack)
            return from_le(entry.rounds_raw);
    return 0;
}

template<typename V>
inline powerup_t powerup_of(equipment_t const& equipment, map_container<V> const&)
{
    return {equipment.powerup_type(), from_le(equipment.powerup_time)};
}

inline tag_reference<> const& pickup_sound(weapon_t const& weapon)
{
    return weapon.pickup_sound.untyped();
}

inline tag_reference<> const& pickup_sound(equipment_t const& equipment)
{
    return equipment.pickup_sound.untyped();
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

/*! What a barrel fires, null without one */
template<typename V>
inline projectile_t const* projectile_of(firing_t const& f, map_container<V> const& map)
{
    return map.template get<projectile_t>(f.barrel->projectile.tag_id).data;
}

/*! How a projectile flies and lands */
template<typename V>
inline projectile_flight_t flight_of(projectile_t const& p, map_container<V> const& map)
{
    using to   = projectile_flight_t::response_t;
    using from = projectile_response_t;
    auto const response = [](from r) {
        switch(r)
        {
        case from::impact_detonate:
            return to::detonate;
        case from::overpenetrate:
            return to::overpenetrate;
        case from::attach:
            return to::attach;
        case from::bounce:
        case from::bounce_dud:
        case from::turn_physical:
            return to::reflect;
        default:
            return to::disappear;
        }
    };
    projectile_flight_t out{
        .gravity          = from_le(p.air_gravity_scale),
        .initial_velocity = from_le(p.initial_velocity),
        .final_velocity   = from_le(p.final_velocity),
        .maximum_range    = from_le(p.maximum_range),
        .guided_velocity  = p.guided_angular_velocity.x,
        .timer            = p.timer,
        .oriented         = (p.projectile_flags & projectile_flags_t::oriented_along_velocity) != projectile_flags_t::none,
    };
    using starts_t = projectile_flight_t::timer_starts_t;
    switch(p.detonation_timer_starts)
    {
    case detonation_timer_t::immediately:
        out.timer_starts = starts_t::immediately;
        break;
    case detonation_timer_t::after_first_bounce_off_floor:
        out.timer_starts = starts_t::after_first_bounce_off_floor;
        break;
    case detonation_timer_t::after_first_bounce_off_any_surface:
        out.timer_starts = starts_t::after_first_bounce;
        break;
    default:
        out.timer_starts = starts_t::when_at_rest;
        break;
    }
    for(auto const& r : map.span(p.material_responses))
    {
        i16 const index = from_le(r.material_index);
        if(index < 0)
            continue;
        /* Unlike Halo 1's, how often it does apply */
        f32 const chance = from_le(r.chance_fraction);
        out.list(static_cast<size_t>(index), {
            .response               = response(r.default_response),
            .potential              = response(r.potential_response),
            .conditional            = r.response_flags != response_flags_t::none || r.and_velocity.y > 0.f ||
                           r.between_angle.y > 0.f || chance > 0.f,
            .only_units             = stl_types::any_flag_of(r.response_flags, response_flags_t::only_against_units),
            .never_units            = stl_types::any_flag_of(r.response_flags, response_flags_t::never_against_units),
            .skip_fraction          = chance > 0.f ? 1.f - chance : 0.f,
            .angle                  = r.between_angle,
            .velocity               = r.and_velocity,
            .parallel_friction      = from_le(r.parallel_friction),
            .perpendicular_friction = from_le(r.perpendicular_friction),
        });
    }
    if(auto const globals = map.template find<matg::globals_t>())
    {
        auto const       materials = map.span(globals->materials);
        std::vector<i32> parents(materials.size(), -1);
        for(size_t i = 0; i < materials.size(); i++)
            for(size_t j = 0; j < materials.size() && materials[i].parent_name.value(); j++)
                if(materials[j].name.value() == materials[i].parent_name.value())
                    parents[i] = static_cast<i32>(j);
        out.inherit(parents);
    }
    return out;
}

/*! What a projectile plays going off, on the ground or in the air */
template<typename V>
inline std::vector<tag_reference<> const*> detonation_effects(projectile_t const& p, map_container<V> const& map, bool grounded)
{
    auto const* own   = &(grounded ? p.ground_detonation_effect : p.airborne_detonation_effect).untyped();
    auto const* other = &(grounded ? p.airborne_detonation_effect : p.ground_detonation_effect).untyped();
    if(own->matches(tag_class_t::effe))
        return {own};
    if(other->matches(tag_class_t::effe))
        return {other};
    return {};
}

/*! What a projectile stuck in something does to it as it goes off */
template<typename V>
inline shot_damage_t attached_damage(projectile_t const& p, map_container<V> const& map)
{
    auto const jpt = map.template get<damage_effect_t>(p.attached_detonation_damage.tag_id);
    if(!jpt)
        return {};
    return {jpt->damage_upper_bound, damage_kind_of(*jpt.data)};
}

/*! The globals' grenades as tagged */
template<typename V>
inline auto grenades_of(map_container<V> const& map)
{
    auto const globals = map.template find<matg::globals_t>();
    return globals ? map.span(globals->grenades) : decltype(map.span(globals->grenades)){};
}

/*! The globals' grenades, in the order they are carried */
template<typename V>
inline std::vector<grenade_kind_t> grenade_kinds(map_container<V> const& map)
{
    std::vector<grenade_kind_t> out;
    for(auto const& grenade : grenades_of(map))
        out.push_back({
            .equipment       = grenade.equipment.tag_id.value(),
            .projectile      = grenade.projectile.tag_id.value(),
            .throwing_effect = grenade.throwing_effect.tag_id.value(),
            .most            = static_cast<u16>(std::max<i16>(from_le(grenade.maximum_count_raw), 0)),
        });
    return out;
}

/*! What is held forbids throwing grenades */
inline bool prevents_grenades(weapon_t const& w)
{
    return stl_types::any_flag_of(w.weapon_flags, weapon_flags_t::prevents_grenade_throwing);
}

} // namespace blam::dimeter::obj

/* Found by the map's own namespace */
namespace blam::dimeter {
using obj::effect_sounds;
using obj::grenade_kinds;
using obj::grenades_of;
} // namespace blam::dimeter
