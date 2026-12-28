#pragma once

#include "game/game_types.h"
#include "ui/ui_game_setup.h"

#include <array>
#include <optional>
#include <string_view>

/* The built-in game variants, in the order of ui.map's
 * ui\default_multiplayer_game_setting_names; their descriptions follow the
 * ten custom ones in ui\shell\strings\game_variant_descriptions. Each is
 * the Xbox editor's spinners as a real Xbox has them, played as a saved
 * game type */
namespace variants {

using game_type_t = GameSetup::game_type_t;

struct option_t
{
    std::string_view name;
    std::string_view value;
};

/* Choices by spinner, as a real Xbox editor shows them, in its columns:
 * the type's own rules, then the player, item and indicator options */
struct variant_t
{
    std::string_view                key; /*!< --game-variant */
    game_type_t                     type;
    std::array<libc_types::u16, 8>  rules{};
    std::array<libc_types::u16, 15> common{};
    std::u16string_view             name{}; /*!< Ours, past ui.map's list: its own words */
    std::u16string_view             description{};
    std::array<option_t, 1>         options{}; /*!< Rules globals of ours, past the spinners */
};

constexpr std::string_view pistol  = "weapons\\pistol\\pistol";
constexpr std::string_view rifle   = "weapons\\assault rifle\\assault rifle";
constexpr std::string_view rockets = "weapons\\rocket launcher\\rocket launcher";
constexpr std::string_view sniper  = "weapons\\sniper rifle\\sniper rifle";

constexpr libc_types::u16 first_description = 10;

/* YES/NO spinners pick YES with 0 */
constexpr libc_types::u16 Y = 0;
constexpr libc_types::u16 N = 1;

/* Rules columns by type, as gametypes::rule_spinners names them:
 *   slayer:  death bonus, kill in order, kill penalty, kills to win, team play
 *   oddball: trait with ball, trait without, speed with ball, ball type,
 *            random start, ball count, minutes/kills to win, team play
 *   ctf:     assault, single flag, flag must reset, flag at home, captures
 *   koth:    moving hill, minutes to win, team play
 *   race:    team scoring, race type, laps, team play
 * Common: lives, health, shields, respawn, respawn growth, odd man out,
 * invisible, suicide penalty, infinite grenades, vehicle set, weapon set,
 * starting equipment, objective indicator, others on radar, friend indicators */
constexpr std::array<variant_t, 27> all = {{
    {"slayer", game_type_t::slayer, {Y, N, Y, 2, N}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 0, Y, Y}},
    {"slayer_pro", game_type_t::slayer, {N, N, N, 3, N}, {0, 1, Y, 0, 0, N, N, 3, N, 2, 0, 1, 0, Y, Y}},
    {"elimination", game_type_t::slayer, {Y, N, Y, 3, N}, {1, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 0, Y, Y}},
    {"phantoms", game_type_t::slayer, {N, Y, N, 1, N}, {0, 1, Y, 1, 0, N, Y, 1, N, 2, 0, 0, 1, N, Y}},
    {"endurance", game_type_t::slayer, {Y, N, Y, 1, N}, {3, 1, Y, 0, 2, Y, N, 2, N, 2, 0, 0, 0, Y, Y}},
    {"rockets", game_type_t::slayer, {Y, N, Y, 3, N}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 6, 1, 1, N, Y}},
    {"snipers", game_type_t::slayer, {Y, N, Y, 2, N}, {0, 1, Y, 0, 1, N, N, 2, N, 2, 4, 1, 1, N, Y}},
    {"oddball", game_type_t::oddball, {0, 0, 1, 0, N, 0, 1, N}, {0, 1, Y, 1, 0, N, N, 1, N, 1, 0, 0, 1, Y, Y}},
    {"reverse_tag", game_type_t::oddball, {0, 0, 1, 1, N, 0, 1, N}, {0, 1, Y, 1, 0, N, N, 1, N, 1, 0, 0, 1, N, Y}},
    {"accumulate", game_type_t::oddball, {0, 0, 1, 1, N, 15, 2, N}, {0, 1, Y, 1, 0, N, N, 1, N, 1, 0, 0, 2, N, Y}},
    {"juggernaut", game_type_t::oddball, {2, 0, 1, 2, N, 0, 3, N}, {0, 1, Y, 1, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"stalker", game_type_t::oddball, {1, 3, 2, 2, N, 0, 3, N}, {0, 1, Y, 1, 0, N, N, 1, N, 2, 0, 0, 0, N, Y}},
    {"king", game_type_t::koth, {N, 1, N}, {0, 1, Y, 1, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"king_pro", game_type_t::koth, {N, 1, N}, {0, 1, Y, 2, 0, N, N, 3, N, 2, 0, 1, 1, Y, Y}},
    {"crazy_king", game_type_t::koth, {Y, 1, N}, {0, 1, Y, 0, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"race", game_type_t::race, {0, 0, 1, N}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 1, Y, Y}},
    {"rally", game_type_t::race, {0, 2, 4, N}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 1, Y, Y}},
    {"ctf", game_type_t::ctf, {N, 0, N, N, 1}, {0, 1, Y, 2, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"invasion", game_type_t::ctf, {Y, 0, N, N, 1}, {3, 1, Y, 0, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"iron_ctf", game_type_t::ctf, {N, 0, Y, N, 1}, {0, 3, Y, 3, 0, N, N, 1, N, 4, 0, 0, 1, Y, Y}},
    {"ctf_pro", game_type_t::ctf, {N, 0, N, Y, 1}, {0, 1, Y, 2, 0, N, N, 3, N, 2, 0, 1, 1, Y, Y}},
    {"team_race", game_type_t::race, {0, 0, 1, Y}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 1, Y, Y}},
    {"team_rally", game_type_t::race, {0, 2, 2, Y}, {0, 1, Y, 0, 0, N, N, 2, N, 2, 0, 0, 1, Y, Y}},
    {"team_ball", game_type_t::oddball, {0, 0, 1, 0, N, 0, 1, Y}, {0, 1, Y, 2, 0, N, N, 1, N, 1, 0, 0, 1, Y, Y}},
    {"team_king", game_type_t::koth, {Y, 1, Y}, {0, 1, Y, 2, 0, N, N, 1, N, 2, 0, 0, 1, Y, Y}},
    {"team_slayer", game_type_t::slayer, {Y, N, Y, 4, Y}, {0, 1, Y, 2, 0, N, N, 2, N, 2, 0, 0, 0, Y, Y}},
    {"infection",
     game_type_t::infection,
     {},
     {},
     u"Infection",
     u"One player starts\ninfected. The humans\nmust survive till\ntime runs out.\nDon't die!",
     {{{"time_limit", "600"}}}},
}};

/* Played in two teams: capture the flag, Infection (humans and infected),
 * the team_ variants and custom ones that say so */
inline bool team_play(GameSetup const& setup)
{
    if(setup.game_type == game_type_t::ctf || setup.game_type == game_type_t::infection)
        return true;
    if(setup.team_play)
        return *setup.team_play;
    return setup.variant < all.size() && all[setup.variant].key.starts_with("team_") &&
           all[setup.variant].type == setup.game_type;
}

/* Sets the game up as the variant: its spinners played as a saved game
 * type's are, or Infection's own globals */
inline void apply(GameSetup& setup, libc_types::u16 index)
{
    if(index >= all.size())
        return;
    auto const& v = all[index];
    if(v.type != game_type_t::infection)
        gametypes::apply(setup, gametypes::from_variant(index, {}), index);
    else
    {
        setup.game_type = v.type;
        setup.team_play.reset();
        setup.variant_options.clear();
        for(auto const& option : v.options)
            if(!option.name.empty())
                setup.variant_options.emplace_back(std::string(option.name), std::string(option.value));
        setup.start_weapons.clear();
        setup.start_grenades = -1;
        setup.weapon_set.clear();
    }
    setup.variant = index;
    setup.custom.reset();
    setup.custom_name.clear();
}

inline std::optional<libc_types::u16> find(std::string_view key)
{
    for(libc_types::u16 i = 0; i < all.size(); ++i)
        if(all[i].key == key)
            return i;
    return std::nullopt;
}

} // namespace variants
