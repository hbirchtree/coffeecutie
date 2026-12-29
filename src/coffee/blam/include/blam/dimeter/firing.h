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

/*! The material effect a projectile makes landing (impact_bullet_medium and
 * the like); the same slot in Halo 2 and 3 */
inline constexpr size_t impact_effect_index = 15;

/*! What the barrel's projectile makes landing, by material */
template<typename V>
inline material_effect_t const* impact_effect_of(firing_t const& f, map_container<V> const& map)
{
    auto const projectile = map.template get<projectile_t>(f.barrel->projectile.tag_id);
    if(!projectile)
        return nullptr;
    auto const foot = map.template get<material_effects_t>(projectile->material_effects.tag_id);
    if(!foot)
        return nullptr;
    auto const effects = map.span(foot->effects);
    return effects.size() > impact_effect_index ? &effects[impact_effect_index] : nullptr;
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
inline std::vector<tag_reference<> const*> impact_sounds(firing_t const& f, map_container<V> const& map)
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
template<typename V>
inline std::vector<material_response_t const*> impact_responses(
    firing_t const& f, map_container<V> const& map, i16 material)
{
    std::vector<material_response_t const*> out;
    auto const* effect  = impact_effect_of(f, map);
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
inline std::vector<tag_reference<> const*> impact_sounds(firing_t const& f, map_container<V> const& map, i16 material)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(f, map, material))
        response_sounds(map, *r, out);
    return out;
}

/*! The effects a shot plays landing on global material `material` */
template<typename V>
inline std::vector<tag_reference<> const*> impact_effects(firing_t const& f, map_container<V> const& map, i16 material)
{
    std::vector<tag_reference<> const*> out;
    for(auto const* r : impact_responses(f, map, material))
        if(r->tag.matches(tag_class_t::effe))
            out.push_back(&r->tag);
    return out;
}

/*! Every effect the barrel's shots can play landing, to load up front */
template<typename V>
inline std::vector<tag_reference<> const*> impact_effects(firing_t const& f, map_container<V> const& map)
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

template<typename V>
inline shot_damage_t shot_damage(firing_t const& f, map_container<V> const& map)
{
    auto const projectile = map.template get<projectile_t>(f.barrel->projectile.tag_id);
    auto const jpt = projectile ? map.template get<damage_effect_t>(projectile->impact_damage.tag_id) : decltype(map.template get<damage_effect_t>(datum_index{})){};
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

/*! What a projectile's detonation does around where it lands */
struct detonation_t
{
    Vecf2 radius{0.f}; /*!< Full damage within x, none past y */
    Vecf2 damage{0.f}; /*!< At the core, its range */
    f32   push{0.f};   /*!< Speed it throws things at */
    damage_kind_t kind;
};

/*! The barrel's projectile's detonation damage, none when it only hurts what it strikes */
template<typename V>
inline std::optional<detonation_t> detonation(firing_t const& f, map_container<V> const& map)
{
    auto const projectile = map.template get<projectile_t>(f.barrel->projectile.tag_id);
    auto const jpt = projectile ? map.template get<damage_effect_t>(projectile->detonation_damage.tag_id) : decltype(map.template get<damage_effect_t>(datum_index{})){};
    if(!jpt || jpt->radius.y <= 0.f)
        return std::nullopt;
    return detonation_t{jpt->radius, jpt->damage_upper_bound, jpt->instantaneous_acceleration, damage_kind_of(*jpt.data)};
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
inline f32 projectile_speed(firing_t const& f, map_container<V> const& map)
{
    auto const projectile = map.template get<projectile_t>(f.barrel->projectile.tag_id);
    return projectile ? std::max(projectile->initial_velocity, 0.f) : 0.f;
}

/*! The effects, contrails and light volumes riding on the barrel's projectile */
template<typename V>
inline std::vector<tag_reference<> const*> projectile_effects(firing_t const& f, map_container<V> const& map)
{
    std::vector<tag_reference<> const*> out;
    if(auto const projectile = map.template get<projectile_t>(f.barrel->projectile.tag_id))
        for(auto const& attachment : map.span(projectile->attachments))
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
