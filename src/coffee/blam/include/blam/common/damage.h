#pragma once

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/stl/any_of.h>

#include <algorithm>
#include <memory>
#include <unordered_map>
#include <vector>

/* How Halo 2 and 3 scale damage: by what deals it against what takes it */
namespace blam {

using libc_types::f32;
using libc_types::i16;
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
