#pragma once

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

/*! The material effect a projectile makes landing (impact_bullet_medium and
 * the like); the same slot in Halo 2 and 3 */
inline constexpr size_t impact_effect_index = 15;

/*! What the barrel's projectile makes landing, by material */
inline material_effect_t const* impact_effect_of(firing_t const& f, map_container const& map)
{
    auto const projectile = map.get<object_t>(f.barrel->projectile);
    if(!projectile)
        return nullptr;
    auto const foot = map.get<material_effects_t>(projectile->material_effects);
    if(!foot)
        return nullptr;
    auto const effects = map.span(foot->effects);
    return effects.size() > impact_effect_index ? &effects[impact_effect_index] : nullptr;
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
inline std::vector<tag_reference<> const*> impact_sounds(firing_t const& f, map_container const& map)
{
    std::vector<tag_reference<> const*> out;
    if(auto const* effect = impact_effect_of(f, map))
        for(auto const* block : {&effect->sounds, &effect->effects})
            for(auto const& r : map.span(*block))
                response_sounds(map, r, out);
    return out;
}

/*! How a shot answers landing on global material `material`: that
 * material's responses, else its nearest parent's */
inline std::vector<material_response_t const*> impact_responses(firing_t const& f, map_container const& map, i16 material)
{
    std::vector<material_response_t const*> out;
    auto const* effect  = impact_effect_of(f, map);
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
inline std::vector<tag_reference<> const*> impact_sounds(firing_t const& f, map_container const& map, i16 material)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(f, map, material))
        response_sounds(map, *r, out);
    return out;
}

/*! The effects a shot plays landing on global material `material` */
inline std::vector<tag_reference<> const*> impact_effects(firing_t const& f, map_container const& map, i16 material)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(f, map, material))
        if(r->tag.matches(tag_class_t::effe))
            out.push_back(&r->tag);
    return out;
}

/*! Every effect the barrel's shots can play landing, to load up front */
inline std::vector<tag_reference<> const*> impact_effects(firing_t const& f, map_container const& map)
{
    std::vector<tag_reference<> const*> out;
    if(auto const* effect = impact_effect_of(f, map))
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

inline shot_damage_t shot_damage(firing_t const& f, map_container const& map)
{
    auto const projectile = map.get<projectile_t>(f.barrel->projectile);
    auto const jpt        = projectile ? map.get<damage_effect_t>(projectile->impact_damage) : tagged<damage_effect_t>{};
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

/*! What a projectile's detonation does around where it lands */
struct detonation_t
{
    Vecf2 radius{0.f}; /*!< Full damage within x, none past y */
    Vecf2 damage{0.f}; /*!< At the core, its range */
    f32   push{0.f};   /*!< Speed it throws things at */
    damage_kind_t kind;
};

/*! The barrel's projectile's detonation damage, none when it only hurts what it strikes */
inline std::optional<detonation_t> detonation(firing_t const& f, map_container const& map)
{
    auto const projectile = map.get<projectile_t>(f.barrel->projectile);
    auto const jpt        = projectile ? map.get<damage_effect_t>(projectile->detonation_damage) : tagged<damage_effect_t>{};
    if(!jpt || jpt->radius.value().y <= 0.f)
        return std::nullopt;
    return detonation_t{jpt->radius.value(), jpt->damage_upper_bound.value(), jpt->instantaneous_acceleration.value(), damage_kind_of(*jpt.data)};
}

/*! How fast the barrel's projectile flies, world units a second; 0 when it
 * has none */
inline f32 projectile_speed(firing_t const& f, map_container const& map)
{
    auto const projectile = map.get<projectile_t>(f.barrel->projectile);
    return projectile ? std::max(projectile->initial_velocity.value(), 0.f) : 0.f;
}

/*! The effects riding on the barrel's projectile as it flies */
inline std::vector<tag_reference<> const*> projectile_effects(firing_t const& f, map_container const& map)
{
    std::vector<tag_reference<> const*> out;
    if(auto const projectile = map.get<projectile_t>(f.barrel->projectile))
        for(auto const& attachment : map.span(projectile->object.attachments))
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

} // namespace blam::elegy
