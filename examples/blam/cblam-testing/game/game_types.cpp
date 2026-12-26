#include "game/game_types.h"

#include "game/variants.h"

#include <coffee/core/CDebug>
#include <coffee/core/files/cfiles.h>
#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <span>

using namespace Coffee::resource_literals;
using libc_types::u16;

namespace gametypes {

namespace {

/* What each spinner's choices stand for, in their order */
constexpr std::array<int, 5> kills{5, 10, 15, 25, 50};
constexpr std::array<int, 5> captures{1, 3, 5, 10, 15};
constexpr std::array<int, 5> minutes{1, 2, 5, 10, 15};
constexpr std::array<int, 6> laps{1, 3, 5, 10, 15, 25};
constexpr std::array<int, 6> flag_minutes{0, 1, 2, 3, 5, 10};
constexpr std::array<int, 4> lives{0, 1, 3, 5};
constexpr std::array<int, 6> health_percent{50, 100, 150, 200, 300, 400};
constexpr std::array<int, 4> seconds{0, 5, 10, 15};
constexpr std::string_view    shotgun = "weapons\\shotgun\\shotgun";
constexpr std::array<std::string_view, 10> weapon_sets{
    "", variants::pistol, variants::rifle, "", variants::sniper, "", variants::rockets, shotgun, "", ""};
constexpr u16 yes = 0;
constexpr u16 no  = 1;

/* The spinner a type's score limit is on, its choices and seconds per unit */
struct score_t
{
    std::string_view     spinner;
    std::span<int const> choices;
    int                  scale{1};
};
score_t score_of(game_type_t type)
{
    switch(type)
    {
    case game_type_t::ctf:
        return {"captures_to_win_spinner", captures};
    case game_type_t::koth:
        return {"koth_score_to_win_spinner", minutes, 60};
    case game_type_t::oddball:
        return {"score_to_win_spinner", minutes, 60};
    case game_type_t::race:
        return {"laps_to_win_spinner", laps};
    default:
        return {"kills_to_win_spinner", kills};
    }
}

u16 nearest(std::span<int const> choices, int value)
{
    u16 best = 0;
    for(u16 i = 0; i < choices.size(); ++i)
        if(std::abs(choices[i] - value) < std::abs(choices[best] - value))
            best = i;
    return best;
}

} // namespace

/* YES/NO spinners pick YES with 0 */
std::vector<spinner_t> const spinners = {
    {"death_bonus_spinner", 1, false, game_type_t::slayer},
    {"kill_penalty_spinner", 1, false, game_type_t::slayer},
    {"kill_in_order_spinner", 1, false, game_type_t::slayer},
    {"kills_to_win_spinner", 3, true, game_type_t::slayer}, /* 25 */
    {"team_play_spinner", 1, true},                         /* slayer, oddball and race */
    {"assault_spinner", 1, true, game_type_t::ctf},
    {"single_flag_spinner", 0, true, game_type_t::ctf},
    {"flag_must_reset_spinner", 1, true, game_type_t::ctf},
    {"flag_at_home_spinner", 1, true, game_type_t::ctf},
    {"captures_to_win_spinner", 1, true, game_type_t::ctf}, /* 3 */
    {"koth_moving_hill_spinner", 1, true, game_type_t::koth},
    {"koth_score_to_win_spinner", 1, true, game_type_t::koth}, /* 2 minutes */
    {"koth_team_play_spinner", 1, true, game_type_t::koth},
    {"trait_with_ball_spinner", 0, false, game_type_t::oddball},
    {"trait_without_ball_spinner", 0, false, game_type_t::oddball},
    {"speed_with_ball_spinner", 0, false, game_type_t::oddball},
    {"ball_type_spinner", 0, true, game_type_t::oddball},
    {"random_start_spinner", 1, false, game_type_t::oddball},
    {"ball_spawn_count_spinner", 0, false, game_type_t::oddball},
    {"score_to_win_spinner", 1, true, game_type_t::oddball}, /* 2 minutes */
    {"race_type_spinner", 0, true, game_type_t::race},
    {"team_scoring_spinner", 0, false, game_type_t::race},
    {"laps_to_win_spinner", 1, true, game_type_t::race}, /* 3 */
    {"number_of_lives_spinner", 0, true},
    {"maximum_health_spinner", 1, true}, /* 100% */
    {"shields_spinner", 0, false},
    {"respawn_time_spinner", 0, true},
    {"respawn_time_growth_spinner", 0, false},
    {"odd_man_out_spinner", 1, false},
    {"invisible_players_spinner", 1, true},
    {"suicide_penalty_spinner", 0, false},
    {"item_options_infinite_grenades_spinner", 1, false},
    {"item_options_vehicle_set_spinner", 0, true},
    {"item_options_weapon_set_spinner", 0, true},
    {"item_options_starting_equipment_spinner", 0, true},
    {"indicator_options_radar display_spinner", 0, false},
    {"indicator_options_players_on_radar_spinner", 0, true},
    {"indicator_options_friends_on_screen_spinner", 0, false},
};

u16 game_type::value(std::string_view spinner) const
{
    if(auto it = values.find(spinner); it != values.end())
        return it->second;
    auto const at = std::ranges::find(spinners, spinner, &spinner_t::name);
    return at != spinners.end() ? at->fallback : u16(0);
}

game_type from_variant(u16 index, std::u16string name)
{
    game_type def{.name = std::move(name)};
    if(index >= variants::all.size())
        return def;
    auto const& v = variants::all[index];
    def.type      = v.type == game_type_t::infection ? game_type_t::slayer : v.type;
    auto set      = [&def](std::string_view spinner, u16 choice) { def.values[std::string(spinner)] = choice; };
    for(auto const& [key, text] : v.options)
    {
        auto const number = text == "true" ? 1.f : std::strtof(std::string(text).c_str(), nullptr);
        auto const n      = static_cast<int>(number);
        if(key == "score_limit")
        {
            auto const score = score_of(def.type);
            set(score.spinner, nearest(score.choices, (n + score.scale / 2) / score.scale));
        } else if(key == "lives")
            set("number_of_lives_spinner", nearest(lives, n));
        else if(key == "unseen" && n == 1)
            set("invisible_players_spinner", yes);
        else if(key == "no_tracker" && n != 0)
            set("indicator_options_players_on_radar_spinner", no);
        else if(key == "health")
            set("maximum_health_spinner", nearest(health_percent, static_cast<int>(number * 100.f)));
        else if(key == "rally" && n != 0)
            set("race_type_spinner", 2);
        else if(key == "ball_type")
            set("ball_type_spinner", static_cast<u16>(std::clamp(n, 0, 2)));
        else if(key == "moving_hill" && n != 0)
            set("koth_moving_hill_spinner", yes);
        else if(key == "single_flag" && n != 0)
            set("assault_spinner", yes);
        else if(key == "flag_at_home" && n != 0)
            set("flag_at_home_spinner", yes);
        else if(key == "respawn_delay")
            set("respawn_time_spinner", nearest(seconds, n));
        else if(key == "scorpions" && n != 0)
            set("item_options_vehicle_set_spinner", 4);
    }
    if(auto at = std::ranges::find(weapon_sets, v.weapon_set); !v.weapon_set.empty() && at != weapon_sets.end())
        set("item_options_weapon_set_spinner", static_cast<u16>(at - weapon_sets.begin()));
    if(v.weapons[0] == variants::pistol && v.weapons[1] == variants::rifle && v.grenades == 2)
        set("item_options_starting_equipment_spinner", 1);
    if(v.key.starts_with("team_"))
        set(def.type == game_type_t::koth ? "koth_team_play_spinner" : "team_play_spinner", yes);
    return def;
}

} // namespace gametypes

void GameTypes::load()
{
    auto file = "gametypes.json"_config;
    if(!Coffee::FilePull(file))
        return;
    auto const doc = nlohmann::json::parse(file.data(), nullptr, false);
    if(!doc.is_object() || !doc.contains("game_types") || !doc["game_types"].is_array())
        return;
    saved.clear();
    for(auto const& entry : doc["game_types"])
    {
        if(!entry.is_object())
            continue;
        gametypes::game_type def;
        auto const           name = entry.value("name", std::string("Game type"));
        def.name                  = utf8::utf8to16(utf8::replace_invalid(name));
        def.type = magic_enum::enum_cast<gametypes::game_type_t>(entry.value("type", std::string("slayer")))
                       .value_or(gametypes::game_type_t::slayer);
        if(auto values = entry.find("values"); values != entry.end() && values->is_object())
            for(auto const& [spinner, choice] : values->items())
                if(choice.is_number_unsigned())
                    def.values[spinner] = choice.get<u16>();
        saved.push_back(std::move(def));
    }
}

void GameTypes::save() const
{
    nlohmann::json doc{{"game_types", nlohmann::json::array()}};
    for(auto const& def : saved)
    {
        nlohmann::json values = nlohmann::json::object();
        for(auto const& [spinner, choice] : def.values)
            values[spinner] = choice;
        doc["game_types"].push_back({
            {"name", utf8::utf16to8(def.name)},
            {"type", magic_enum::enum_name(def.type)},
            {"values", std::move(values)},
        });
    }
    auto text = doc.dump(2);
    auto file = "gametypes.json"_config;
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(file.resource()).parent_path(), ignored);
    file.data_ro = semantic::SpanOver(text);
    if(!Coffee::FileCommit(file))
        Coffee::Logging::cWarning("Failed to save game types to {}", file.resource());
}

void alloc_game_types(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<GameTypes>().load();
}
