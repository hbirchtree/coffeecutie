#include "game/game_types.h"

#include <coffee/core/CDebug>
#include <coffee/core/files/cfiles.h>
#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>

#include <algorithm>
#include <filesystem>

using namespace Coffee::resource_literals;
using libc_types::u16;

namespace gametypes {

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
