#pragma once

#include "../common/projectile.h"
#include "collision.h"
#include "effect.h"
#include "map.h"
#include "objects.h"
#include "physics.h"

#include <algorithm>
#include <vector>

/* Halo 3's side of the firing overloads (see volta/blam_weapon_firing.h):
 * as Halo 2, a trigger fires a barrel, and the barrel holds the rate, rounds
 * and magazine */
namespace blam::elegy {

/*! A trigger and its primary barrel */
struct firing_t
{
    trigger_t const* trigger{nullptr};
    barrel_t const*  barrel{nullptr};
};

/*! The element `index` names, null when unset or out of range */
template<typename T>
inline T const* at(Span<T const> items, i16 index)
{
    return index >= 0 && static_cast<size_t>(index) < items.size() ? &items[static_cast<size_t>(index)]
                                                                     : nullptr;
}

/*! The weapon's triggers that fire a barrel, primary first */
inline std::vector<firing_t> firing_modes(weapon_t const& w, map_container const& map)
{
    std::vector<firing_t> out;
    auto const            barrels = map.span(w.barrels);
    for(auto const& trigger : map.span(w.triggers))
        if(auto const* barrel = at(barrels, trigger.primary_barrel.value()))
            out.push_back({&trigger, barrel});
    return out;
}

inline f32 rate_of_fire(firing_t const& f)
{
    Vecf2 const rate = f.barrel->rounds_per_second.value();
    return rate.y > 0.f ? rate.y : rate.x;
}

/*! Only a spewing trigger fires again while held */
inline bool repeats(firing_t const& f)
{
    return rate_of_fire(f) > 0.f && f.trigger->behavior.value() == trigger_behavior_t::spew;
}

/*! Shots one pull fires: a burst, as the battle rifle's */
inline i16 shots_per_pull(firing_t const& f)
{
    return std::max<i16>(f.barrel->shots_per_fire[1].value(), 1);
}

inline i16 rounds_per_shot(firing_t const& f)
{
    return f.barrel->rounds_per_shot.value();
}

inline f32 charging_time(firing_t const& f)
{
    return f.trigger->behavior.value() == trigger_behavior_t::charge ? f.trigger->charging_time.value()
                                                                     : 0.f;
}

/*! The barrel's second acceleration pair times its error */
inline f32 error_acceleration_time(firing_t const& f)
{
    return f.barrel->error_acceleration_time.value();
}

inline f32 error_deceleration_time(firing_t const& f)
{
    return f.barrel->error_deceleration_time.value();
}

inline f32 illumination_recovery_time(firing_t const& f)
{
    return f.barrel->illumination_recovery_time.value();
}

inline i16 projectiles_per_shot(firing_t const& f)
{
    return f.barrel->projectiles_per_shot.value();
}

/*! Spread in radians, `t` from at rest (0) to fully spread (1); the
 * barrel's second error pair holds it (the first is zero on the rifles) */
inline f32 error_angle(firing_t const& f, f32 t)
{
    f32 const   least = f.barrel->minimum_error_2.value();
    Vecf2 const range = f.barrel->error_angle_2.value();
    return glm::mix(std::max(range.x, least), std::max(range.y, least), std::clamp(t, 0.f, 1.f));
}

inline f32 distribution_angle(firing_t const& f)
{
    return f.barrel->distribution_angle.value();
}

/*! No push yet: jpt! is not decoded for Halo 3 */
inline f32 impact_acceleration(firing_t const&, map_container const&)
{
    return 0.f;
}

/*! The sounds a barrel plays as it fires: its first firing effect's */
inline std::vector<tag_reference<> const*> firing_sounds(firing_t const& f, map_container const& map)
{
    auto const effects = map.span(f.barrel->firing_effects);
    return effects.empty() ? std::vector<tag_reference<> const*>{} : effect_sounds(map, effects[0].firing_effect);
}

/*! What a projectile makes answering so, by material */
inline material_effect_t const* impact_effect_of(projectile_t const& p, map_container const& map, landing_effect_t slot)
{
    auto const foot = map.get<material_effects_t>(p.object.material_effects);
    if(!foot)
        return nullptr;
    auto const effects = map.span(foot->effects);
    auto const index = static_cast<size_t>(slot);
    return index < effects.size() ? &effects[index] : nullptr;
}

/*! A response's sounds: a sound itself, or an effect's */
inline void response_sounds(map_container const& map, material_response_t const& r, std::vector<tag_reference<> const*>& out)
{
    if(r.tag.matches(tag_class_t::snd))
        out.push_back(&r.tag);
    else if(r.tag.matches(tag_class_t::effe))
        for(auto const* sound : effect_sounds(map, r.tag))
            out.push_back(sound);
}

/*! Every sound the barrel's shots can make landing, to load up front */
inline std::vector<tag_reference<> const*> impact_sounds(projectile_t const& p, map_container const& map, landing_effect_t slot)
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
inline std::vector<material_response_t const*> impact_responses(projectile_t const& p, map_container const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<material_response_t const*> out;
    auto const* effect  = impact_effect_of(p, map, slot);
    auto const  globals = map.find<phys::globals_t>();
    if(!effect || !globals)
        return out;
    auto const* m = at(map.span(globals->materials), material);
    for(u32 depth = 0; m && out.empty() && depth < phys::global_material_t::max_lineage; depth++)
    {
        for(auto const* block : {&effect->sounds, &effect->effects})
            for(auto const& r : map.span(*block))
                if(r.material.value() == m->name.value())
                    out.push_back(&r);
        m = m->parent_in(*globals, map.magic());
    }
    return out;
}

/*! What a shot sounds like landing on global material `material` */
inline std::vector<tag_reference<> const*> impact_sounds(projectile_t const& p, map_container const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(p, map, material, slot))
        response_sounds(map, *r, out);
    return out;
}

/*! The effects a shot plays landing on global material `material` */
inline std::vector<tag_reference<> const*> impact_effects(projectile_t const& p, map_container const& map, i16 material, landing_effect_t slot = landing_effect_t::detonate)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(p, map, material, slot))
        if(r->tag.matches(tag_class_t::effe))
            out.push_back(&r->tag);
    return out;
}

/*! Every effect the barrel's shots can play landing, to load up front */
inline std::vector<tag_reference<> const*> impact_effects(projectile_t const& p, map_container const& map, landing_effect_t slot)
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

inline shot_damage_t shot_damage(projectile_t const& p, map_container const& map)
{
    auto const jpt        = map.get<damage_effect_t>(p.impact_damage);
    if(!jpt)
        return {};
    return {jpt->damage_upper_bound.value(), damage_kind_of(*jpt.data)};
}

/*! How much a model takes: body and shield vitality, none when it says nothing */
inline std::optional<Vecf2> vitality(object_t const& object, map_container const& map)
{
    auto const model = map.get<model_t>(object.model);
    auto const info  = model ? map.span(model->damage_info) : Span<model_damage_info_t const>();
    if(info.empty() || info[0].maximum_vitality.value() <= 0.f)
        return std::nullopt;
    return Vecf2(info[0].maximum_vitality.value(), std::max(info[0].maximum_shield_vitality.value(), 0.f));
}

/*! What a model wears against `table`, as its collision materials say */
inline std::shared_ptr<unit_armor_t const> unit_armor(
    object_t const& object, map_container const& map, std::shared_ptr<damage_table_t const> const& table)
{
    auto const model   = map.get<model_t>(object.model);
    auto const globals = map.find<phys::globals_t>();
    if(!model || !globals)
        return nullptr;
    std::vector<u32> names;
    if(auto const coll = map.get<coll::model_t>(model->collision_model))
        for(auto const& material : map.span(coll->materials))
            names.push_back(material.value());
    auto out   = std::make_shared<unit_armor_t>(unit_armor_of(map, *globals.data, *model.data, names));
    out->table = table;
    return out;
}

/*! The map's damage table */
inline std::shared_ptr<damage_table_t const> damage_table(map_container const& map)
{
    auto const globals = map.find<phys::globals_t>();
    return globals ? damage_table_of(map, *globals.data) : nullptr;
}

/*! What a damage effect does around where it goes off, none without a radius */
inline std::optional<detonation_t> blast_of(tag_reference<> const& damage, map_container const& map)
{
    auto const jpt = map.get<damage_effect_t>(damage);
    if(!jpt || jpt->radius.value().y <= 0.f)
        return std::nullopt;
    return detonation_t{jpt->radius.value(), jpt->damage_upper_bound.value(), jpt->instantaneous_acceleration.value(), damage_kind_of(*jpt.data)};
}

/*! The barrel's projectile's detonation damage, none when it only hurts what it strikes */
inline std::optional<detonation_t> detonation(projectile_t const& p, map_container const& map)
{
    return blast_of(p.detonation_damage, map);
}

inline std::optional<detonation_t> response_blast(model_damage_response_t const& response, map_container const& map)
{
    return blast_of(response.transition_damage, map);
}

inline std::array<tag_reference<> const*, 2> response_effects(model_damage_response_t const& response)
{
    return {&response.generic_transition_effect, &response.specific_transition_effect};
}

/*! How an object breaks, null when it does not */
inline std::shared_ptr<breakage_t const> breakage(
    object_t const& object, map_container const& map, std::shared_ptr<damage_table_t const> const& table, u16 game)
{
    auto const model = map.get<model_t>(object.model);
    auto const info  = model ? map.span(model->damage_info) : Span<model_damage_info_t const>();
    return info.empty() ? nullptr : breakage_of(map, info[0], unit_armor(object, map, table), game);
}

/*! How fast the barrel's projectile flies, world units a second; 0 when it
 * has none */
inline f32 projectile_speed(projectile_t const& p, map_container const& map)
{
    return std::max(p.initial_velocity.value(), 0.f);
}

/*! The effects riding on the barrel's projectile as it flies */
inline std::vector<tag_reference<> const*> projectile_effects(projectile_t const& p, map_container const& map)
{
    std::vector<tag_reference<> const*> out;
    for(auto const& attachment : map.span(p.object.attachments))
            if(attachment.type.matches(tag_class_t::effe))
                out.push_back(&attachment.type);
    return out;
}

inline f32 heat_per_round(firing_t const& f)
{
    return f.barrel->heat_generated_per_round.value();
}

inline f32 age_per_round(firing_t const& f)
{
    return f.barrel->age_generated_per_round.value();
}

/*! The magazine a barrel loads from; none for one that loads no rounds */
inline magazine_t const* magazine_of(weapon_t const& w, firing_t const& f, map_container const& map)
{
    auto const* magazine = at(map.span(w.magazines), f.barrel->magazine.value());
    return magazine && magazine->rounds_loaded_maximum.value() > 0 ? magazine : nullptr;
}

inline i16 rounds_loaded_maximum(magazine_t const& magazine)
{
    return magazine.rounds_loaded_maximum.value();
}

/*! Rounds a weapon comes with, past the first magazine */
inline i16 rounds_total_initial(magazine_t const& magazine)
{
    return magazine.rounds_total_initial.value();
}

/*! Rounds that can be carried past the first magazine */
inline i16 rounds_reserved_maximum(magazine_t const& magazine)
{
    return magazine.rounds_inventory_maximum.value();
}

/*! Rounds an ammo pack gives a weapon with this magazine, 0 if it is not for it */
inline i16 rounds_of_pack(magazine_t const& magazine, map_container const& map, u32 pack)
{
    for(auto const& entry : map.span(magazine.equipment))
        if(entry.equipment.tag_id.value() == pack)
            return entry.rounds.value() > 0 ? entry.rounds.value() : magazine.rounds_inventory_maximum.value();
    return 0;
}

/*! The tags give no times, the game types do: this is a guess at theirs */
inline powerup_t powerup_of(equipment_t const& equipment, map_container const& map)
{
    constexpr f32 time = 30.f;
    for(auto const& flavor : map.span(equipment.multiplayer_powerup))
        switch(flavor.value())
        {
        case powerup_flavor_t::red:
            return {powerup_type_t::over_shield, time};
        case powerup_flavor_t::blue:
            return {powerup_type_t::active_camouflage, time};
        default:
            break;
        }
    return {};
}

inline tag_reference<> const& pickup_sound(weapon_t const& weapon)
{
    return weapon.pickup_sound;
}

inline tag_reference<> const& pickup_sound(equipment_t const& equipment)
{
    return equipment.pickup_sound;
}

inline f32 reload_time(magazine_t const& magazine)
{
    return magazine.reload_time.value();
}

/*! Rounds one reload puts in; 0 tops the magazine up */
inline i16 rounds_reloaded(magazine_t const& magazine)
{
    return magazine.rounds_reloaded.value();
}

inline f32 heat_loss_rate(weapon_t const& w)
{
    return w.heat_loss_per_second.value();
}

inline f32 heat_recovery_threshold(weapon_t const& w)
{
    return w.heat_recovery_threshold.value();
}

inline f32 overheated_threshold(weapon_t const& w)
{
    return w.overheated_threshold.value();
}

inline bool stops_at_maximum_age(weapon_t const&)
{
    return false;
}

/*! What a barrel fires, null without one */
inline projectile_t const* projectile_of(firing_t const& f, map_container const& map)
{
    return map.get<projectile_t>(f.barrel->projectile).data;
}

/*! How a projectile flies and lands */
inline projectile_flight_t flight_of(projectile_t const& p, map_container const& map)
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
        .gravity          = p.air_gravity_scale.value(),
        .initial_velocity = p.initial_velocity.value(),
        .final_velocity   = p.final_velocity.value(),
        .maximum_range    = p.maximum_range.value(),
        .guided_velocity  = p.guided_angular_velocity.value().x,
        .timer            = p.timer.value(),
        .oriented         = (p.projectile_flags.value() & projectile_flags_t::oriented_along_velocity) != projectile_flags_t::none,
    };
    using starts_t = projectile_flight_t::timer_starts_t;
    switch(p.detonation_timer_starts.value())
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
        i16 const index = r.material_index.value();
        if(index < 0)
            continue;
        /* Unlike Halo 1's, how often it does apply */
        f32 const chance = r.chance_fraction.value();
        out.list(static_cast<size_t>(index), {
            .response               = response(r.default_response.value()),
            .potential              = response(r.potential_response.value()),
            .conditional            = r.response_flags.value() != response_flags_t::none || r.and_velocity.value().y > 0.f ||
                           r.between_angle.value().y > 0.f || chance > 0.f,
            .only_units             = stl_types::any_flag_of(r.response_flags.value(), response_flags_t::only_against_units),
            .never_units            = stl_types::any_flag_of(r.response_flags.value(), response_flags_t::never_against_units),
            .skip_fraction          = chance > 0.f ? 1.f - chance : 0.f,
            .angle                  = r.between_angle.value(),
            .velocity               = r.and_velocity.value(),
            .parallel_friction      = r.parallel_friction.value(),
            .perpendicular_friction = r.perpendicular_friction.value(),
        });
    }
    if(auto const globals = map.find<phys::globals_t>())
    {
        auto const       materials = map.span(globals->materials);
        std::vector<i32> parents(materials.size(), -1);
        for(size_t i = 0; i < materials.size(); i++)
            if(auto const* parent = materials[i].parent_in(*globals, map.magic()))
                parents[i] = static_cast<i32>(parent - materials.data());
        out.inherit(parents);
    }
    return out;
}

/*! What a projectile plays going off, on the ground or in the air */
inline std::vector<tag_reference<> const*> detonation_effects(projectile_t const& p, map_container const& map, bool grounded)
{
    auto const* own   = &(grounded ? p.ground_detonation_effect : p.airborne_detonation_effect);
    auto const* other = &(grounded ? p.airborne_detonation_effect : p.ground_detonation_effect);
    if(own->matches(tag_class_t::effe))
        return {own};
    if(other->matches(tag_class_t::effe))
        return {other};
    return {};
}

/*! What a projectile stuck in something does to it as it goes off */
inline shot_damage_t attached_damage(projectile_t const& p, map_container const& map)
{
    auto const jpt = map.get<damage_effect_t>(p.attached_detonation_damage);
    if(!jpt)
        return {};
    return {jpt->damage_upper_bound.value(), damage_kind_of(*jpt.data)};
}

/*! The globals' grenades as tagged */
inline auto grenades_of(map_container const& map)
{
    auto const globals = map.find<phys::globals_t>();
    return globals ? map.span(globals->grenades) : decltype(map.span(globals->grenades)){};
}

/*! The globals' grenades, in the order they are carried */
inline std::vector<grenade_kind_t> grenade_kinds(map_container const& map)
{
    std::vector<grenade_kind_t> out;
    for(auto const& grenade : grenades_of(map))
        out.push_back({
            .equipment       = grenade.equipment.tag_id.value(),
            .projectile      = grenade.projectile.tag_id.value(),
            .throwing_effect = grenade.throwing_effect.tag_id.value(),
            .most            = static_cast<u16>(std::max<i16>(grenade.maximum_count.value(), 0)),
        });
    return out;
}

/*! What is held forbids throwing grenades: the flag is not decoded */
inline bool prevents_grenades(weapon_t const&)
{
    return false;
}

} // namespace blam::elegy
