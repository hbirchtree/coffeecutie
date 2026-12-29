#include "game/game_types.h"

#include "game/variants.h"

#include <coffee/core/CDebug>
#include <coffee/core/files/cfiles.h>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>

#include <algorithm>
#include <array>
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

/* The columns of variants::all's rows */
std::span<std::string_view const> rule_spinners(game_type_t type)
{
    static constexpr std::array<std::string_view, 5> slayer{
        "death_bonus_spinner", "kill_in_order_spinner", "kill_penalty_spinner", "kills_to_win_spinner", "team_play_spinner"};
    static constexpr std::array<std::string_view, 8> oddball{
        "trait_with_ball_spinner", "trait_without_ball_spinner", "speed_with_ball_spinner", "ball_type_spinner",
        "random_start_spinner", "ball_spawn_count_spinner", "score_to_win_spinner", "team_play_spinner"};
    static constexpr std::array<std::string_view, 5> ctf{
        "assault_spinner", "single_flag_spinner", "flag_must_reset_spinner", "flag_at_home_spinner", "captures_to_win_spinner"};
    static constexpr std::array<std::string_view, 3> koth{
        "koth_moving_hill_spinner", "koth_score_to_win_spinner", "koth_team_play_spinner"};
    static constexpr std::array<std::string_view, 4> race{
        "team_scoring_spinner", "race_type_spinner", "laps_to_win_spinner", "team_play_spinner"};
    switch(type)
    {
    case game_type_t::oddball:
        return oddball;
    case game_type_t::ctf:
        return ctf;
    case game_type_t::koth:
        return koth;
    case game_type_t::race:
        return race;
    default:
        return slayer;
    }
}
constexpr std::array<std::string_view, 15> common_spinners{
    "number_of_lives_spinner", "maximum_health_spinner", "shields_spinner", "respawn_time_spinner",
    "respawn_time_growth_spinner", "odd_man_out_spinner", "invisible_players_spinner", "suicide_penalty_spinner",
    "item_options_infinite_grenades_spinner", "item_options_vehicle_set_spinner", "item_options_weapon_set_spinner",
    "item_options_starting_equipment_spinner", "indicator_options_radar display_spinner",
    "indicator_options_players_on_radar_spinner", "indicator_options_friends_on_screen_spinner"};

/* INSTANT: no wait past the death camera's, s */
constexpr int instant_respawn = 3;

bool juggernaut(game_type const& def)
{
    return def.type == game_type_t::oddball && def.value("ball_type_spinner") == 2;
}

} // namespace

/* YES/NO spinners pick YES with 0 */
std::vector<spinner_t> const spinners = {
    {"death_bonus_spinner", 1, true, game_type_t::slayer},
    {"kill_penalty_spinner", 1, true, game_type_t::slayer},
    {"kill_in_order_spinner", 1, true, game_type_t::slayer},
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
    {"shields_spinner", 0, true},
    {"respawn_time_spinner", 0, true},
    {"respawn_time_growth_spinner", 0, true},
    {"odd_man_out_spinner", 1, true},
    {"invisible_players_spinner", 1, true},
    {"suicide_penalty_spinner", 0, true},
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
    if(index >= variants::all.size() || variants::all[index].type == game_type_t::infection)
        return def;
    auto const& v = variants::all[index];
    def.type      = v.type;
    auto const rules = rule_spinners(def.type);
    for(size_t i = 0; i < rules.size(); ++i)
        def.values[std::string(rules[i])] = v.rules[i];
    for(size_t i = 0; i < common_spinners.size(); ++i)
        def.values[std::string(common_spinners[i])] = v.common[i];
    return def;
}

void apply(GameSetup& setup, game_type const& def, u16 index)
{
    auto const v      = [&def](std::string_view spinner) { return def.value(spinner); };
    auto const pick   = [](std::span<int const> choices, u16 at) { return choices[std::min<size_t>(at, choices.size() - 1)]; };
    auto const option = [&setup](std::string_view name, auto value) {
        setup.variant_options.emplace_back(std::string(name), fmt::format("{}", value));
    };
    setup.variant   = 0xFFFF;
    setup.custom    = index;
    setup.custom_name = def.name;
    setup.game_type = def.type;
    setup.variant_options.clear();
    setup.start_weapons.clear();
    setup.start_grenades = -1;
    setup.weapon_set.clear();
    auto const score = score_of(def.type);
    /* Juggernaut plays to kills */
    if(juggernaut(def))
        option("kill_limit", pick(score.choices, v(score.spinner)));
    else
        option("score_limit", pick(score.choices, v(score.spinner)) * score.scale);
    setup.team_play = v("team_play_spinner") == yes;
    switch(def.type)
    {
    case game_type_t::ctf: {
        setup.team_play.reset();
        auto const minutes = pick(flag_minutes, v("single_flag_spinner"));
        if(v("assault_spinner") == yes || minutes > 0)
            option("single_flag", "true");
        if(minutes > 0)
            option("single_flag_time", minutes * 60);
        /* NO leaves --ctf-flag-* their say */
        if(v("flag_at_home_spinner") == yes)
            option("flag_at_home", "true");
        if(v("flag_must_reset_spinner") == yes)
            option("flag_must_reset", "true");
        break;
    }
    case game_type_t::koth:
        setup.team_play = v("koth_team_play_spinner") == yes;
        if(v("koth_moving_hill_spinner") == yes)
            option("moving_hill", "true");
        break;
    case game_type_t::oddball:
        option("ball_type", v("ball_type_spinner"));
        /* An invisible juggernaut is Stalker's unseen "it" */
        if(juggernaut(def) && v("trait_with_ball_spinner") == 1)
            option("unseen", 2);
        break;
    case game_type_t::race:
        if(v("race_type_spinner") == 2)
            option("rally", 1);
        break;
    case game_type_t::slayer:
        if(v("kill_in_order_spinner") == yes)
            option("kill_in_order", "true");
        if(v("death_bonus_spinner") == yes)
            option("death_bonus", 1);
        if(v("kill_penalty_spinner") == yes)
            option("kill_penalty", 1);
        break;
    default:
        break;
    }
    /* MOTION TRACKER, NAV POINTS, NONE */
    option("indicator", std::min<u16>(v("indicator_options_radar display_spinner"), 2));
    if(auto const n = pick(lives, v("number_of_lives_spinner")); n > 0)
        option("lives", n);
    if(auto const percent = pick(health_percent, v("maximum_health_spinner")); percent != 100)
        option("health", percent / 100.f);
    auto const delay = pick(seconds, v("respawn_time_spinner"));
    option("respawn_delay", delay > 0 ? delay : instant_respawn);
    option("respawn_growth", pick(seconds, v("respawn_time_growth_spinner")));
    option("suicide_penalty", pick(seconds, v("suicide_penalty_spinner")));
    if(v("odd_man_out_spinner") == yes)
        option("odd_man_out", 1);
    if(v("shields_spinner") == no)
        option("shields", 0);
    if(v("invisible_players_spinner") == yes)
        option("unseen", 1);
    if(v("indicator_options_players_on_radar_spinner") == no)
        option("no_tracker", 1);
    /* ALL, NONE, WARTHOG, GHOST, SCORPION */
    option("vehicle_set", std::min<u16>(v("item_options_vehicle_set_spinner"), 4));
    setup.weapon_set = std::string(weapon_sets[std::min<size_t>(v("item_options_weapon_set_spinner"), weapon_sets.size() - 1)]);
    /* Generic: pistol and assault rifle, or the weapon set's with a pistol; 4 frags */
    if(v("item_options_starting_equipment_spinner") == 1)
    {
        setup.start_weapons = {std::string(variants::pistol), std::string(variants::rifle)};
        if(!setup.weapon_set.empty())
            setup.start_weapons = {setup.weapon_set, std::string(variants::pistol)};
        if(setup.weapon_set == variants::pistol)
            setup.start_weapons.pop_back();
        setup.start_grenades = 4;
    }
}

std::vector<std::string_view> not_played(game_type const& def)
{
    std::vector<std::string_view> out;
    for(auto const& spinner : spinners)
        if((!spinner.type || spinner.type == def.type) && def.value(spinner.name) != spinner.fallback)
            if(!spinner.played)
                out.push_back(spinner.name);
    /* Some choices of played ones, and Stalker's invisible juggernaut */
    if(juggernaut(def) && def.value("trait_with_ball_spinner") == 1)
        std::erase(out, "trait_with_ball_spinner");
    if(def.type == game_type_t::race && def.value("race_type_spinner") == 1)
        out.push_back("race_type_spinner");
    if(auto const set = def.value("item_options_weapon_set_spinner"); set > 0 && set < weapon_sets.size() && weapon_sets[set].empty())
        out.push_back("item_options_weapon_set_spinner");
    return out;
}

std::u16string description(game_type const& def)
{
    constexpr std::array<std::string_view, 5> types{"CAPTURE THE FLAG", "KING OF THE HILL", "SLAYER", "ODDBALL", "RACE"};
    constexpr std::array<std::string_view, 5> units{"CAPTURES", "MINUTES", "KILLS", "MINUTES", "LAPS"};
    auto const type  = std::min<size_t>(static_cast<size_t>(def.type), types.size() - 1);
    auto const score = score_of(def.type);
    auto const unit  = juggernaut(def) ? std::string_view("KILLS") : units[type];
    auto const limit = score.choices[std::min<size_t>(def.value(score.spinner), score.choices.size() - 1)];
    auto const team  = def.type == game_type_t::koth ? def.value("koth_team_play_spinner") : def.value("team_play_spinner");
    auto text = fmt::format("{}\n{} {} TO WIN{}", types[type], limit, unit, def.type != game_type_t::ctf && team == yes ? "\nTEAM PLAY" : "");
    return utf8::utf8to16(text);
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
