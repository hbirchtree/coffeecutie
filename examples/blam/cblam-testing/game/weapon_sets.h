#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

/* A game type's weapon set: the only weapons its map and its players'
 * starting equipment may hold. As the Xbox editor words them, in the order
 * of its spinner */
namespace weapon_sets {

struct set_t
{
    std::string_view                key; /*!< GameSetup::weapon_set */
    std::array<std::string_view, 8> weapons{}; /*!< Its own first; none for any */

    bool holds(std::string_view weapon) const
    {
        return weapons[0].empty() || std::ranges::find(weapons, weapon) != weapons.end();
    }

    size_t size() const
    {
        return static_cast<size_t>(std::ranges::find(weapons, std::string_view{}) - weapons.begin());
    }
};

constexpr std::string_view pistol        = "weapons\\pistol\\pistol";
constexpr std::string_view rifle         = "weapons\\assault rifle\\assault rifle";
constexpr std::string_view shotgun       = "weapons\\shotgun\\shotgun";
constexpr std::string_view sniper        = "weapons\\sniper rifle\\sniper rifle";
constexpr std::string_view rockets       = "weapons\\rocket launcher\\rocket launcher";
constexpr std::string_view flamethrower  = "weapons\\flamethrower\\flamethrower";
constexpr std::string_view plasma_rifle  = "weapons\\plasma rifle\\plasma rifle";
constexpr std::string_view plasma_pistol = "weapons\\plasma pistol\\plasma pistol";
constexpr std::string_view needler       = "weapons\\needler\\needler";

constexpr std::array<set_t, 10> all{{
    {"", {}},
    {"pistols", {pistol}},
    {"rifles", {rifle, plasma_rifle}},
    {"plasma", {plasma_rifle, plasma_pistol}},
    {"sniper", {sniper, pistol}}, /* "weapons with sniper scopes" */
    {"no_sniping", {rifle, shotgun, plasma_rifle, plasma_pistol, needler, rockets, flamethrower}},
    {"rockets", {rockets}},
    {"shotguns", {shotgun}},
    {"short_range", {shotgun, rifle, plasma_rifle, plasma_pistol, needler, flamethrower}},
    {"human", {rifle, pistol, shotgun, sniper, rockets, flamethrower}},
}};

inline set_t const& of(std::string_view key)
{
    auto const it = std::ranges::find(all, key, &set_t::key);
    return it != all.end() ? *it : all[0];
}

/* Starting weapons as the set has them: those it holds, its own ahead of
 * them when it was not among them */
inline std::vector<std::string> loadout(set_t const& set, std::vector<std::string_view> const& wanted)
{
    std::vector<std::string> out;
    for(auto const& weapon : wanted)
        if(set.holds(weapon))
            out.emplace_back(weapon);
    if(!set.weapons[0].empty() && std::ranges::find(wanted, set.weapons[0]) == wanted.end())
        out.emplace(out.begin(), set.weapons[0]);
    if(out.size() > 2)
        out.resize(2);
    return out;
}

} // namespace weapon_sets
