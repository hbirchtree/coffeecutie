#pragma once

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/stl/any_of.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

/* How Halo 2 and 3 scale damage: by what deals it against what takes it */
namespace blam {

using libc_types::f32;
using libc_types::i16;
using libc_types::u16;
using libc_types::u32;
using libc_types::u64;

/*! A damage section's flags; Halo 3's are Halo 2's */
enum class damage_section_flags_t : u32
{
    none                             = 0x0,
    absorbs_body_damage              = 0x1,
    takes_full_damage_when_dead      = 0x2,
    cannot_die_with_riders           = 0x4,
    takes_full_damage_when_destroyed = 0x8,
    restored_on_resurrection         = 0x10,
    headshotable                     = 0x80,
    ignores_shields                  = 0x100,
};
C_FLAGS(damage_section_flags_t, u32);

/*! What a jpt! deals, its names as string IDs of its map; 0 names nothing */
struct damage_kind_t
{
    u32  general{0};
    u32  specific{0};
    bool headshots{false};
    bool skips_shields{false};
    bool only_hurts_shields{false};
};

/*! Either game's jpt! */
template<typename Jpt>
inline damage_kind_t damage_kind_of(Jpt const& jpt)
{
    auto flags = [&] {
        if constexpr(requires { jpt.damage_flags.value(); })
            return jpt.damage_flags.value();
        else
            return jpt.damage_flags;
    }();
    using flags_t = decltype(flags);
    return {
        .general            = jpt.general_damage.value(),
        .specific           = jpt.specific_damage.value(),
        .headshots          = stl_types::any_flag_of(flags, flags_t::can_cause_headshots),
        .skips_shields      = stl_types::any_flag_of(flags, flags_t::skips_shields),
        .only_hurts_shields = stl_types::any_flag_of(flags, flags_t::only_hurts_shields),
    };
}

/*! What a global material takes it with */
struct armor_t
{
    u32 general{0};
    u32 specific{0};
};

/*! The globals' damage table: a multiplier per damage and armor */
struct damage_table_t
{
    std::unordered_map<u64, f32> modifiers;

    static u64 key(u32 damage, u32 armor)
    {
        return (static_cast<u64>(damage) << 32) | armor;
    }

    /*! Every entry that applies, multiplied: Halo 3's thin shields take a
     * quarter of bullets, and its players' four times that */
    f32 scale(damage_kind_t const& kind, armor_t const& armor) const
    {
        f32 out = 1.f;
        for(u32 damage : {kind.general, kind.specific})
            for(u32 worn : {armor.general, armor.specific})
                if(auto it = damage && worn ? modifiers.find(key(damage, worn)) : modifiers.end(); it != modifiers.end())
                    out *= it->second;
        return out;
    }
};

/*! What a unit wears, by its model's materials */
struct unit_armor_t
{
    struct part_t
    {
        armor_t                armor;
        damage_section_flags_t flags{damage_section_flags_t::none};
        i16                    section{-1}; /*!< Into the model's damage sections */
    };

    /*! How a shield or body comes back once unhurt for a while */
    struct recharge_t
    {
        f32 stun{0.f}; /*!< s unhurt before it starts */
        f32 time{0.f}; /*!< s from nothing to full, 0 when it never does */
    };

    std::shared_ptr<damage_table_t const> table;
    armor_t                               shield;
    armor_t                               body;  /*!< Where no part is struck, as by a blast */
    std::vector<part_t>                   parts; /*!< By the coll tag's materials */
    recharge_t                            shield_recharge;
    recharge_t                            body_recharge;

    /*! Its shield is a part of its own (a jackal's gate), not over its body */
    bool shield_apart() const
    {
        return std::any_of(parts.begin(), parts.end(), [](part_t const& part) {
            return stl_types::any_flag_of(part.flags, damage_section_flags_t::ignores_shields);
        });
    }

    part_t const* part(i16 material) const
    {
        return material >= 0 && static_cast<size_t>(material) < parts.size() ? &parts[static_cast<size_t>(material)] : nullptr;
    }
};

/*! What an explosion does around where it goes off */
struct detonation_t
{
    typing::vector_types::Vecf2 radius{0.f}; /*!< Full damage within x, none past y */
    typing::vector_types::Vecf2 damage{0.f}; /*!< At the core, its range */
    f32                         push{0.f};   /*!< Speed it throws things at */
    damage_kind_t               kind;
};

/*! Which damage a section's response answers */
enum class damage_response_type_t : u16
{
    all = 0,
    area,
    local,
};

/*! What a damage section's response does. Bit 0x40000 differs: Halo 2
 * destroys all group constraints, Halo 3 fires on creation */
enum class damage_response_flags_t : u32
{
    none                             = 0x0,
    kills_object                     = 0x1,
    inhibits_melee_attack            = 0x2,
    inhibits_weapon_attack           = 0x4,
    inhibits_walking                 = 0x8,
    forces_drop_weapon               = 0x10,
    kills_weapon_primary_trigger     = 0x20,
    kills_weapon_secondary_trigger   = 0x40,
    destroys_object                  = 0x80,
    damages_weapon_primary_trigger   = 0x100,
    damages_weapon_secondary_trigger = 0x200,
    light_damage_left_turn           = 0x400,
    major_damage_left_turn           = 0x800,
    light_damage_right_turn          = 0x1000,
    major_damage_right_turn          = 0x2000,
    light_damage_engine              = 0x4000,
    major_damage_engine              = 0x8000,
    kills_object_no_player_solo      = 0x10000,
    causes_detonation                = 0x20000,
    kills_variant_objects            = 0x80000,
    force_unattached_effects         = 0x100000,
    fires_under_threshold            = 0x200000,
    triggers_special_death           = 0x400000,
    only_on_special_death            = 0x800000,
    only_not_on_special_death        = 0x1000000,
};
C_FLAGS(damage_response_flags_t, u32);

/*! How an object that is not a unit breaks, by its model's damage sections.
 * Holds nothing of the map it was read from */
struct breakage_t
{
    struct effect_t
    {
        u16              game{0}; /*!< Whose tags these are, as the application numbers them */
        u32              tag{0};
        std::vector<u32> sounds; /*!< What its events play */
    };

    struct response_t
    {
        damage_response_type_t      to{damage_response_type_t::all};
        damage_response_flags_t     flags{damage_response_flags_t::none};
        f32                         threshold{0.f}; /*!< Of the section left when it fires */
        f32                         delay{0.f};     /*!< Seconds */
        std::vector<effect_t>       effects;
        std::vector<effect_t>       waiting; /*!< Played as the delay starts */
        std::optional<detonation_t> blast;
    };

    struct section_t
    {
        damage_section_flags_t  flags{damage_section_flags_t::none};
        f32                     share{0.f}; /*!< Its vitality, of the object's */
        std::vector<response_t> responses;
    };

    f32                                 vitality{0.f};
    i16                                 indirect{-1}; /*!< The section blasts hurt */
    std::vector<section_t>              sections;
    std::shared_ptr<unit_armor_t const> armor;
};

/*! Reads how a model breaks, null when nothing comes of hurting it; the
 * response overloads are found by the map's namespace */
template<typename Map, typename Info>
inline std::shared_ptr<breakage_t const> breakage_of(
    Map const& map, Info const& info, std::shared_ptr<unit_armor_t const> armor, u16 game)
{
    auto out      = std::make_shared<breakage_t>();
    out->vitality = info.maximum_vitality;
    out->indirect = info.indirect_damage_section;
    out->armor    = std::move(armor);
    bool breaks   = false;
    auto const effects_of = [&](auto const& refs) {
        std::vector<breakage_t::effect_t> effects;
        for(auto const* ref : refs)
        {
            if(!ref->valid())
                continue;
            auto& effect = effects.emplace_back(breakage_t::effect_t{.game = game, .tag = ref->tag_id.value()});
            for(auto const* sound : effect_sounds(map, *ref))
                effect.sounds.push_back(sound->tag_id.value());
        }
        return effects;
    };
    for(auto const& section : map.span(info.damage_sections))
    {
        auto& to = out->sections.emplace_back(
            breakage_t::section_t{.flags = section.flags, .share = section.vitality_percentage});
        for(auto const& response : map.span(section.responses))
        {
            auto& r = to.responses.emplace_back(breakage_t::response_t{
                .to        = response.type,
                .flags     = response.flags,
                .threshold = response.damage_threshold,
                .delay     = response.delay,
                .effects   = effects_of(response_effects(response)),
                .waiting   = effects_of(std::array{&response.delay_effect}),
                .blast     = response_blast(response, map),
            });
            breaks |= !r.effects.empty() || r.blast ||
                      stl_types::any_flag_of(r.flags, damage_response_flags_t::destroys_object);
        }
    }
    return breaks && out->vitality > 0.f ? out : nullptr;
}

/*! Reads a map's damage table; either game's globals */
template<typename Map, typename Globals>
inline std::shared_ptr<damage_table_t const> damage_table_of(Map const& map, Globals const& globals)
{
    auto out = std::make_shared<damage_table_t>();
    for(auto const& table : map.span(globals.damage_table))
        for(auto const& group : map.span(table.damage_groups))
            for(auto const& modifier : map.span(group.armor_modifiers))
                out->modifiers[damage_table_t::key(group.name.value(), modifier.name.value())] = modifier.damage_multiplier;
    return out;
}

/*! Reads what a model wears: `coll_names` are its coll tag's material names */
template<typename Map, typename Globals, typename Model>
inline unit_armor_t unit_armor_of(
    Map const& map, Globals const& globals, Model const& model, std::vector<u32> const& coll_names)
{
    auto const worn = [&](u32 name) {
        if(name)
            for(auto const& material : map.span(globals.materials))
                if(material.name.value() == name)
                    return armor_t{material.general_armor.value(), material.specific_armor.value()};
        return armor_t{};
    };
    unit_armor_t out;
    auto const   infos     = map.span(model.damage_info);
    auto const   materials = map.span(model.materials);
    if(!infos.empty())
    {
        out.shield = worn(infos[0].shield_material_name.value());
        out.body   = worn(infos[0].indirect_material_name.value());
        out.shield_recharge = {infos[0].shield_stun_time, infos[0].shield_recharge_time};
        out.body_recharge   = {infos[0].stun_time, infos[0].recharge_time};
    }
    for(u32 name : coll_names)
    {
        auto& part = out.parts.emplace_back(unit_armor_t::part_t{.armor = out.body});
        for(auto const& material : materials)
        {
            if(material.name.value() != name)
                continue;
            part.armor        = worn(material.global_material_name.value());
            i16 const section = material.damage_section;
            part.section      = section;
            if(!infos.empty())
                if(auto const sections = map.span(infos[0].damage_sections);
                   section >= 0 && static_cast<size_t>(section) < sections.size())
                    part.flags = sections[static_cast<size_t>(section)].flags;
            break;
        }
    }
    return out;
}

} // namespace blam
