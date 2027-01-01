#include "ui/ui_game_setup.h"

#include "loading/blam_files.h"
#include "loading/map_names.h"
#include "components.h"
#include "data.h"
#include "network/networking.h"
#include "selected_version.h"
#include "ui/ui.h"
#include "ui/ui_caching.h"
#include "ui/ui_data.h"
#include "ui/ui_profile.h"
#include "world/map_lifecycle.h"
#include "game/film.h"
#include "game/game_mode.h"
#include "game/game_types.h"
#include "game/save_state.h"
#include "game/variants.h"
#include "audio/sounds.h"

#include <utf8cpp/utf8.h>

#include <coffee/core/CDebug>
#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <span>

#if !defined(COFFEE_WASM) && !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using libc_types::u16;
using platform::url::Path;

namespace {

/* Where a hosted game listens */
constexpr std::string_view host_endpoint = "0.0.0.0:2302";
constexpr std::string_view host_port     = "2302";

/* This machine's address on the network it routes out of: a UDP socket
 * aimed outward picks it, without sending anything */
std::optional<std::string> lan_address()
{
#if !defined(COFFEE_WASM) && !defined(_WIN32)
    int const fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if(fd < 0)
        return std::nullopt;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port   = htons(9);
    ::inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);
    sockaddr_in self{};
    socklen_t   length = sizeof(self);
    bool const  routed = ::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
                        ::getsockname(fd, reinterpret_cast<sockaddr*>(&self), &length) == 0;
    ::close(fd);
    char text[INET_ADDRSTRLEN]{};
    if(!routed || !::inet_ntop(AF_INET, &self.sin_addr, text, sizeof(text)))
        return std::nullopt;
    return std::string(text);
#else
    return std::nullopt;
#endif
}

/* Same order as ui\shell\main_menu\map_list and the sp_levels pictures */
constexpr std::array<std::string_view, 10> campaign_maps = {
    "a10", "a30", "a50", "b30", "b40", "c10", "c20", "c40", "d20", "d40"};

/* Same order as ui\shell\main_menu\mp_map_list and mp_map_grafix, where
 * PC's own follow Xbox's 13 */
constexpr std::array<std::string_view, 19> all_multiplayer_maps = {
    "beavercreek",
    "sidewinder",
    "damnation",
    "ratrace",
    "prisoner",
    "hangemhigh",
    "chillout",
    "carousel",
    "boardingaction",
    "bloodgulch",
    "wizard",
    "putput",
    "longest",
    "icefields",
    "deathisland",
    "dangercanyon",
    "infinity",
    "timberland",
    "gephyrophobia",
};
/* A LobbyGame at or below this is the campaign, less its difficulty */
constexpr libc_types::i32 lobby_coop = -100;
constexpr bool xbox_menus       = std::is_same_v<halo_version, blam::xbox_version_t>;
constexpr libc_types::u16 max_bots = 255;
constexpr std::array<char const*, 4> bot_skills = {"EASY", "NORMAL", "HEROIC", "LEGENDARY"};
constexpr auto multiplayer_maps = std::span(all_multiplayer_maps).first<xbox_menus ? 13 : 19>();

/* Pictures follow game_type_grafix, names ui\multiplayer_game_text */
struct game_type_info_t
{
    GameSetup::game_type_t type;
    u16                    name;
};
constexpr std::array<game_type_info_t, 5> game_types = {{
    {GameSetup::game_type_t::ctf, 3},
    {GameSetup::game_type_t::koth, 6},
    {GameSetup::game_type_t::slayer, 4},
    {GameSetup::game_type_t::oddball, 5},
    {GameSetup::game_type_t::race, 7},
}};

/* One generated list: which table entries the map directory has, and the
 * strings for their names and descriptions */
struct list_source_t
{
    std::vector<u16>            entries;
    std::vector<std::u16string> names;
    std::vector<std::u16string> descriptions;
    /*! Maps past the table, entries from `table` on, by map_ref_t's key */
    std::vector<std::string> custom;
    u16                      table{0};

    std::u16string text(std::string_view widget, u16 item) const
    {
        if(item >= entries.size())
            return {};
        auto const index = entries[item];
        if(table && index >= table)
            return widget.ends_with("_data") || index - table >= custom.size()
                       ? std::u16string{}
                       : utf8::utf8to16(utf8::replace_invalid(map_ref_t::parse(custom[index - table]).title()));
        auto const& from = widget.ends_with("_name") ? names
                           : widget.ends_with("_data") ? descriptions
                                                       : names;
        return index < from.size() ? from[index] : std::u16string{};
    }

    std::string map_name(u16 index) const
    {
        if(table && index >= table)
            return index - table < custom.size() ? custom[index - table] : std::string();
        return std::string(multiplayer_maps[index]);
    }
};

/* PC's column list over an Xbox list's items: each row's text on one line,
 * none for the screen's other text boxes */
/* The mission and difficulty of the checkpoint on disk, if a campaign's */
std::optional<std::pair<std::string, u16>> saved_campaign()
{
    std::ifstream in(SaveState::checkpoint_path());
    auto const    j = nlohmann::json::parse(in, nullptr, false);
    if(!j.is_object() || !j.contains("difficulty") || !j.value("map", nlohmann::json()).is_object())
        return std::nullopt;
    auto name = j["map"].value("name", std::string());
    if(std::ranges::find(campaign_maps, name) == campaign_maps.end())
        return std::nullopt;
    return std::pair{std::move(name), j["difficulty"].get<u16>()};
}

UIDataSource::list_t column_of(UIDataSource::list_t list)
{
    list.text = [text = std::move(list.text)](std::string_view widget, u16 item) {
        bool const own = widget.ends_with("_name") || widget.ends_with("_data") || widget == "list_item_text";
        if(!own || widget == "current_profile_name")
            return std::u16string{};
        auto out = text(widget, item);
        if(widget == "list_item_text")
            std::replace(out.begin(), out.end(), u'\n', u' ');
        return out;
    };
    return list;
}

std::vector<std::u16string> strings_of(
    compo::EntityContainer& e, std::string_view tag_name)
{
    auto& ui = e.subsystem_cast<UIElementCache<halo_version>>();
    for(blam::tag_t const& tag : ui.index)
        if(tag.matches(blam::tag_class_t::unicode_string) && tag.to_name().to_string(ui.magic) == tag_name)
            return ui.strings_of(tag);
    return {};
}

/* Maps missing from the map directory are left out, unless none can be
 * found at all, e.g. where files can't be looked up */
std::vector<u16> available_maps(compo::EntityContainer& e, std::span<std::string_view const> maps)
{
    auto const&      dir = e.subsystem_cast<BlamFiles<halo_version>>().map_directory;
    std::vector<u16> out;
    for(u16 i = 0; i < maps.size(); ++i)
    {
        auto const file = dir / Path(std::string(maps[i])).addExtension("map");
        if(platform::file::file_info(file).has_value())
            out.push_back(i);
    }
    if(out.empty())
        for(u16 i = 0; i < maps.size(); ++i)
            out.push_back(i);
    return out;
}

} // namespace

std::vector<std::u16string> ui_strings(compo::EntityContainer& e, std::string_view tag_name)
{
    return strings_of(e, tag_name);
}

std::optional<std::string_view> next_campaign_map(std::string_view map)
{
    for(size_t i = 0; i + 1 < campaign_maps.size(); i++)
        if(campaign_maps[i] == map)
            return campaign_maps[i + 1];
    return std::nullopt;
}

std::optional<u16> multiplayer_map_index(std::string_view map)
{
    auto const at = std::find(multiplayer_maps.begin(), multiplayer_maps.end(), map);
    return at != multiplayer_maps.end() ? std::optional<u16>(at - multiplayer_maps.begin()) : std::nullopt;
}

namespace {

/* The last word on a rules global: the variant's, then any given on top */
std::optional<int> game_option(GameSetup const& setup, std::string_view name)
{
    std::optional<int> out;
    for(auto const* from : {&setup.variant_options, &setup.options})
        for(auto const& [key, value] : *from)
            if(key == name)
                out = std::atoi(value.c_str());
    return out;
}

} // namespace

/* The rules' own defaults, as each game type program declares them */
std::optional<score_goal_t> score_goal(GameSetup const& setup)
{
    using t          = GameSetup::game_type_t;
    auto const limit = [&setup](int missing, std::string_view name = "score_limit") {
        return game_option(setup, name).value_or(missing);
    };
    switch(setup.game_type)
    {
    case t::ctf:
        return score_goal_t{score_goal_t::captures, limit(3)};
    case t::koth:
        return score_goal_t{score_goal_t::minutes, (limit(120) + 59) / 60};
    case t::oddball:
        if(game_option(setup, "ball_type") == 2) /* Juggernaut */
            return score_goal_t{score_goal_t::frags, limit(15, "kill_limit")};
        return score_goal_t{score_goal_t::minutes, (limit(120) + 59) / 60};
    case t::race:
        return score_goal_t{score_goal_t::laps, limit(3)};
    case t::infection:
        return std::nullopt;
    default:
        return score_goal_t{score_goal_t::frags, limit(25)};
    }
}

namespace {

/* Lines as short as the stock error strings': the error box's text area
 * reaches under its frame on the right, so wrapping to it overflows */
std::u16string break_lines(std::u16string_view text)
{
    constexpr size_t line_length = 24;
    std::u16string   out;
    size_t           line = 0;
    while(!text.empty())
    {
        auto const end  = text.find(u' ');
        auto       word = text.substr(0, end);
        text.remove_prefix(end == std::u16string_view::npos ? text.size() : end + 1);
        while(!word.empty())
        {
            if(line > 0 && line + 1 + word.size() > line_length)
            {
                out += u'\n';
                line = 0;
            } else if(line > 0)
            {
                out += u' ';
                ++line;
            }
            auto const part = word.substr(0, line_length);
            out += part;
            line += part.size();
            word.remove_prefix(part.size());
        }
    }
    return out;
}

/* Their names by player index */
std::map<libc_types::u32, std::string> remote_names(compo::EntityContainer& e)
{
    std::map<libc_types::u32, std::string> found;
    for(auto player : e.select<PlayerInfo>())
        if(auto const& info = player.get<PlayerInfo>(); info.is_remote())
            found[info.player_idx] = info.name;
    return found;
}

/* Who else is in the server's game, its own players first */
std::vector<std::string> remote_players(compo::EntityContainer& e)
{
    std::vector<std::string> out;
    for(auto& [_, name] : remote_names(e))
        out.push_back(std::move(name));
    return out;
}

constexpr size_t xbox_machines = 3; /*!< Other machines its lobby has room for */

/* The joined player the host picked in its lobby, and whether it is asked
 * to remove them */
struct lobby_pick_t
{
    std::optional<libc_types::u32> player;
    bool                           asked{false};

    /* Their row among the joined, if they are still there */
    std::optional<size_t> row(std::map<libc_types::u32, std::string> const& names)
    {
        auto const it = player ? names.find(*player) : names.end();
        if(it != names.end())
            return std::distance(names.begin(), it);
        player.reset();
        asked = false;
        return std::nullopt;
    }

    /* The first of the joined shown, where `rows` fit */
    size_t top(std::map<libc_types::u32, std::string> const& names, size_t rows)
    {
        auto const at = row(names);
        return at && *at >= rows ? *at + 1 - rows : 0;
    }
};

bool in_menu(compo::EntityContainer& e)
{
    auto const* map = e.subsystem_cast<BlamFiles<halo_version>>().container.map;
    return map && map->map_type == blam::maptype_t::ui &&
           !e.subsystem_cast<LoadingStatus>().loading;
}

} // namespace

void GameSetup::leave(std::string message)
{
    if(!message.empty())
        m_error = std::move(message);
    /* Out of the lobby too, as B would */
    if(in_lobby)
    {
        UIEvent      ev{.type = UIEvent::navigation};
        UINavigation back{.action = UINavigation::back};
        m_container.subsystem_cast<UIEventBus>().inject(ev, &back);
    }
    if(!in_menu(m_container))
        start("ui");
}

void GameSetup::start_frame(ContainerProxy&, time_point const&)
{
    if(m_pending && m_container.subsystem_cast<SaveState>().writing())
        return;
    if(m_pending)
    {
        auto const map = *std::exchange(m_pending, std::nullopt);
        auto const ref  = map_ref_t::parse(map);
        auto       name = blam::bl_string::from(ref.name);
        if(!name)
            return;
        Coffee::Logging::cDebug("UI: starting {}", map);
        auto const& types = m_container.subsystem_cast<GameTypes>();
        auto const  def   = custom && *custom < types.saved.size() ? std::optional(types.saved[*custom])
                            : variant < variants::all.size()       ? std::optional(gametypes::from_variant(variant, {}))
                                                                   : std::nullopt;
        if(def && !coop && map != "ui")
            if(auto const unplayed = gametypes::not_played(*def); !unplayed.empty())
                Coffee::Logging::cDebug("Game type {}: not played yet: {}",
                                        custom ? utf8::utf16to8(def->name) : std::string(variants::all[variant].key),
                                        fmt::join(unplayed, ", "));
        /* The profile playing remembers where it got to */
        if(auto at = std::find(campaign_maps.begin(), campaign_maps.end(), map); at != campaign_maps.end())
        {
            auto& profiles = m_container.subsystem_cast<PlayerProfile>();
            if(profiles.selected < profiles.profiles.size())
            {
                auto& playing      = profiles.profiles[profiles.selected];
                playing.level      = static_cast<u16>(at - campaign_maps.begin());
                playing.difficulty = difficulty;
                profiles.save();
            }
        }
        m_container.subsystem_cast<RenderingParameters>().render_ui = false;
        GameEvent          ev{GameEvent::MapLoadByName};
        MapLoadByNameEvent load{.map_name = *name, .game = ref.game};
        m_container.subsystem_cast<GameEventBus>().inject(ev, &load);
        return;
    }
    if(m_open && in_menu(m_container))
    {
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget open{.widget = *std::exchange(m_open, std::nullopt)};
        m_container.subsystem_cast<UIEventBus>().inject(ev, &open);
    }
    if(!m_error || !in_menu(m_container))
        return;
    m_error_text = break_lines(utf8::utf8to16(utf8::replace_invalid(*m_error)));
    m_error.reset();
    UIEvent      ev{.type = UIEvent::open_widget};
    UIOpenWidget open{.widget = "ui\\shell\\error\\error_modal_fullscreen"};
    m_container.subsystem_cast<UIEventBus>().inject(ev, &open);
}

/* Strings of ui\multiplayer_game_text, as the pregame's text boxes index them */
namespace pregame_text {
constexpr libc_types::i32 blank              = 1;
constexpr libc_types::i32 ctf                = 3;
constexpr libc_types::i32 slayer             = 4;
constexpr libc_types::i32 oddball            = 5;
constexpr libc_types::i32 koth               = 6;
constexpr libc_types::i32 race               = 7;
constexpr libc_types::i32 players            = 11;
constexpr libc_types::i32 team_game          = 12;
constexpr libc_types::i32 free_for_all       = 13;
constexpr libc_types::i32 captures           = 22; /*!< then minutes, frags and laps, as score_goal_t */
constexpr libc_types::i32 red_team           = 17;
constexpr libc_types::i32 choose_teams       = 26;
constexpr libc_types::i32 form_two_teams     = 27;
constexpr libc_types::i32 juggernaut         = 32;
constexpr libc_types::i32 waiting_for_player = 35;
} // namespace pregame_text

/* The pregame's line under the players: its multiplayer_game_text string */
libc_types::i32 pregame_directions(compo::EntityContainer& e)
{
    auto const& lobby  = e.subsystem_cast<LocalLobby>();
    auto const& setup  = e.subsystem_cast<GameSetup>();
    auto const  others = remote_players(e).size();
    /* The host is in, seated or not */
    if(std::max<size_t>(lobby.seated_controllers().size(), 1) + others < 2)
        return pregame_text::waiting_for_player;
    if(setup.coop || setup.game_type != GameSetup::game_type_t::ctf || others > 0)
        return pregame_text::blank;
    return lobby.both_teams() ? pregame_text::choose_teams : pregame_text::form_two_teams;
}


namespace {

/* Where players gather for a game: Xbox's menu has a screen for it */
constexpr char const* lobby_screen =
    xbox_menus ? "ui\\shell\\main_menu\\multiplayer_type_select\\connected\\pregame\\connected_pregame_screen" : "lobby";

std::vector<std::u16string> const& lobby_words(compo::EntityContainer& e)
{
    static std::vector<std::u16string> words;
    if(words.empty())
        words = strings_of(e, "ui\\multiplayer_game_text");
    return words;
}

/* What the lobby is for: its map's and game's pictures and names */
struct lobby_game_t
{
    char const*                map_pictures;
    u16                        map_picture;
    std::optional<u16>         game_picture;
    std::u16string             map, game, goal;
};

lobby_game_t lobby_game(compo::EntityContainer& e, UIDataSource const& data, GameSetup const& setup)
{
    using input_t = blam::ui_element::data_function_t;
    static std::vector<std::u16string> maps, levels, difficulties;
    if(maps.empty())
    {
        maps         = strings_of(e, "ui\\shell\\main_menu\\mp_map_list");
        levels       = strings_of(e, "ui\\shell\\main_menu\\map_list");
        difficulties = strings_of(e, "ui\\shell\\main_menu\\player_profiles_select\\difficulty_names");
    }
    auto const at = [](std::vector<std::u16string> const& strings, size_t i) {
        return i < strings.size() ? strings[i] : std::u16string();
    };
    if(setup.coop)
    {
        auto const level = static_cast<size_t>(std::ranges::find(campaign_maps, setup.lobby_map) - campaign_maps.begin());
        return {
            .map_pictures = "ui\\shell\\bitmaps\\sp_levels",
            .map_picture  = static_cast<u16>(level),
            .map          = at(levels, level),
            .game         = at(difficulties, setup.difficulty),
        };
    }
    auto const& words  = lobby_words(e);
    auto const  picked = [&](input_t input) {
        auto const* pick = data.index(input);
        return pick ? (*pick)().value_or(0) : 0;
    };
    /* The variant's name where one is bound, else the game type's word */
    auto const ruleset = [&] {
        auto const* text = data.index_text(input_t::mp_set_textbox_game_ruleset);
        auto        name = text ? (*text)(picked(input_t::mp_set_textbox_game_ruleset)) : std::u16string();
        return name.empty() ? at(words, static_cast<size_t>(picked(input_t::mp_set_textbox_game_ruleset))) : name;
    };
    auto const map  = multiplayer_map_index(setup.lobby_map);
    auto const goal = score_goal(setup);
    return {
        .map_pictures = "ui\\shell\\bitmaps\\mp_map_grafix",
        .map_picture  = map.value_or(static_cast<u16>(multiplayer_maps.size())),
        .game_picture = static_cast<u16>(picked(input_t::mp_set_bitmap_for_ruleset)),
        .map          = map ? at(maps, *map) : utf8::utf8to16(map_ref_t::parse(setup.lobby_map).title()),
        .game         = ruleset(),
        .goal         = goal ? utf8::utf8to16(std::to_string(goal->limit)) + u" " +
                                   at(words, static_cast<size_t>(pregame_text::captures + goal->unit))
                             : std::u16string(),
    };
}

/* The game about to start, in a box at `x, y`: map and game type pictures,
 * then map, game, players and score limit; a level's name takes two lines */
std::vector<UIDataSource::canvas_t::element_t> game_summary(
    compo::EntityContainer& e, UIDataSource const& data, GameSetup const& setup, size_t players, f32 x, f32 y)
{
    auto const& words = lobby_words(e);
    auto const  word  = [&](size_t at) { return at < words.size() ? words[at] : std::u16string(); };
    auto const  count = utf8::utf8to16(std::to_string(players));
    auto const  game  = lobby_game(e, data, setup);
    std::vector<UIDataSource::canvas_t::element_t> out = {
        {.box = {x, y, 312, 274}, .bitmap = "ui\\shell\\bitmaps\\sel_list_desc_bkd", .content = {220, 335}},
        {.box = {x + 12, y + 14, 139, 113}, .bitmap = game.map_pictures, .image = game.map_picture},
    };
    if(game.game_picture)
        out.push_back({.box    = {x + 159, y + 14, 139, 113},
                       .bitmap = "ui\\shell\\bitmaps\\game_type_grafix",
                       .image  = *game.game_picture});
    if(setup.coop)
    {
        out.push_back({.box = {x + 14, y + 136, 284, 48}, .text = game.map, .bright = true});
        out.push_back({.box = {x + 14, y + 188, 145, 80}, .text = u"DIFFICULTY\n" + word(pregame_text::players)});
        out.push_back({.box = {x + 160, y + 188, 150, 80}, .text = game.game + u"\n" + count, .bright = true});
        return out;
    }
    out.push_back({.box  = {x + 14, y + 140, 145, 130},
                   .text = word(10) + u"\n" + word(9) + u"\n" + word(pregame_text::players) + u"\n" + word(14)});
    out.push_back({.box    = {x + 160, y + 140, 150, 130},
                   .text   = game.map + u"\n" + game.game + u"\n" + count + u"\n" + game.goal,
                   .bright = true});
    return out;
}

/* The same in what two joined machines' boxes leave free of their column */
std::vector<UIDataSource::canvas_t::element_t> game_card(
    compo::EntityContainer& e, UIDataSource const& data, GameSetup const& setup)
{
    auto const game = lobby_game(e, data, setup);
    return {
        {.box = {326, 308, 104, 85}, .bitmap = game.map_pictures, .image = game.map_picture, .content = {139, 113}},
        {.box = {438, 306, 150, 44}, .text = game.map, .bright = true},
        {.box = {438, 350, 150, 44}, .text = game.game + u"\n" + game.goal},
    };
}

/* The local seats' profile names, then the remote players' */
std::vector<std::u16string> lobby_players(compo::EntityContainer& e)
{
    std::vector<std::u16string> players;
    auto const&                 lobby    = e.subsystem_cast<LocalLobby>();
    auto const&                 profiles = e.subsystem_cast<PlayerProfile>();
    for(auto seat : lobby.seated_controllers())
        players.push_back(profiles.at(lobby.profile_of(seat)).name);
    if(players.empty())
        players.push_back(profiles.at(0).name);
    for(auto const& name : remote_players(e))
        players.push_back(utf8::utf8to16(utf8::replace_invalid(name)));
    return players;
}

std::u16string picked_name(compo::EntityContainer& e, lobby_pick_t& pick)
{
    auto const names = remote_names(e);
    return pick.row(names) ? utf8::utf8to16(utf8::replace_invalid(names.at(*pick.player))) : std::u16string();
}

std::u16string lobby_hint(compo::EntityContainer& e, lobby_pick_t& pick)
{
    auto const name = picked_name(e, pick);
    return name.empty() ? u"Up and down pick a player" : u"Accept to remove " + name;
}

/* Over a lobby, once its host chose to remove the player picked */
std::vector<UIDataSource::canvas_t::element_t> removal_dialog(compo::EntityContainer& e, lobby_pick_t& pick)
{
    auto const name = picked_name(e, pick);
    if(name.empty() || !pick.asked)
        return {};
    return {
        /* The alert's own pane is see-through */
        {.box = {192, 158, 256, 160}, .bitmap = "ui\\shell\\bitmaps\\list_field", .content = {315, 322}},
        {.box = {192, 158, 256, 160}, .bitmap = "ui\\shell\\bitmaps\\alert_bkd", .content = {238, 158}},
        {.box = {204, 161, 236, 24}, .text = u"REMOVE PLAYER"},
        {.box = {204, 194, 236, 80}, .text = u"Remove " + name + u" from the game?", .bright = true},
        {.box = {204, 291, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\a_butn"},
        {.box = {226, 290, 100, 24}, .text = u"=REMOVE"},
        {.box = {328, 291, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\b_butn"},
        {.box = {350, 290, 96, 24}, .text = u"=CANCEL"},
    };
}

/* PC's lobby, out of its server list's pieces */
std::vector<UIDataSource::canvas_t::element_t> lobby_elements(
    compo::EntityContainer& e, UIDataSource const& data, GameSetup const& setup, bool joined, lobby_pick_t& pick)
{
    auto const& words = lobby_words(e);
    auto const  word  = [&](i32 at) {
        return at >= 0 && static_cast<size_t>(at) < words.size() ? words[static_cast<size_t>(at)] : std::u16string();
    };

    auto const players = lobby_players(e);
    std::vector<UIDataSource::canvas_t::element_t> out = {
        {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\gradient_big"},
        {.box = {35, -10, 363, 59}, .bitmap = "ui\\shell\\main_menu\\multiplayer_type_select\\join_game\\header_internet"},
        {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\join_game_border"},
    };
    std::ranges::move(game_summary(e, data, setup, players.size(), 306, 98), std::back_inserter(out));
    out.push_back(
        {.box  = {30, 405, 580, 24},
         .text = joined ? u"Waiting for the host to start"
                 : players.size() < 2 ? word(pregame_text::waiting_for_player)
                                      : lobby_hint(e, pick)});
    /* This machine's first, and as many of the joined as fit under them */
    constexpr size_t shown  = 9;
    auto const       names  = remote_names(e);
    size_t const     locals = std::min(players.size() - names.size(), shown - 1);
    size_t const     top    = pick.top(names, shown - locals);
    auto const       picked = pick.row(names);
    for(size_t i = 0; i < std::min(players.size(), shown); i++)
    {
        libc_types::f32 const y      = 96.f + 30.f * static_cast<libc_types::f32>(i);
        bool const            remote = i >= locals;
        size_t const          row    = remote ? i - locals + top : 0;
        if(remote && row >= names.size())
            break;
        out.push_back({.box = {24, y, 256, 32}, .bitmap = "ui\\shell\\bitmaps\\option_bkds_sm",
                       .image = static_cast<libc_types::u16>(remote && picked == row)});
        out.push_back({.box = {38, y + 4.f, 240, 24}, .text = players[remote ? players.size() - names.size() + row : i],
                       .bright = true});
    }
    auto const button = [&out, &picked](libc_types::f32 x, std::u16string text) {
        out.push_back({.box = {x, 450, 128, 24}, .bitmap = "ui\\shell\\bitmaps\\text_button_background",
                       .text = std::move(text), .bright = true, .centred = true, .button = !picked});
    };
    if(!joined)
    {
        button(256, u"START");
        button(384, u"SETTINGS");
    }
    button(512, u"BACK");
    std::ranges::move(removal_dialog(e, pick), std::back_inserter(out));
    return out;
}

} // namespace

void alloc_game_setup_provider(compo::EntityContainer& e)
{
    using func_t  = blam::ui_element::function_t;
    using input_t = blam::ui_element::data_function_t;
    using list_t  = UIDataSource::list_t;

    auto& setup = e.register_subsystem_inplace<GameSetup>(std::ref(e));
    auto& data  = e.subsystem_cast<UIDataSource>();

    auto levels     = std::make_shared<list_source_t>();
    auto mp_maps    = std::make_shared<list_source_t>();
    auto game_names = std::make_shared<list_source_t>();
    mp_maps->table  = static_cast<u16>(multiplayer_maps.size());
    /* The map directory's own maps, e.g. Custom Edition's, follow the stock
     * ones under the unknown map's picture */
    auto custom_maps = std::make_shared<std::vector<std::string>>();
    e.subsystem_cast<GameEventBus>().addEventFunction<MapListingEvent>(
        0, [custom_maps](GameEvent&, MapListingEvent* listing) {
            if(listing->game != MapGameEvent::halo1)
                return;
            custom_maps->clear();
            for(auto const& url : listing->maps)
            {
                auto name = url.path().fileBasename().removeExt().internUrl;
                auto lower = name;
                std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return std::tolower(c); });
                bool const stock = std::ranges::find(all_multiplayer_maps, lower) != all_multiplayer_maps.end() ||
                                   std::ranges::find(campaign_maps, lower) != campaign_maps.end() || lower == "ui";
                if(!stock)
                    custom_maps->push_back(std::move(name));
            }
            if(!custom_maps->empty())
                Coffee::Logging::cDebug("UI: {} maps past the stock list", custom_maps->size());
        });

    auto ok = [](UIFunctionCall const&) { return ui_result_t::ok; };

    /* The list widgets' created handlers; the map directory or map may
     * have changed since last time */
    auto init_levels = [&e, &setup, levels](UIFunctionCall const&) {
        levels->entries      = available_maps(e, campaign_maps);
        levels->names        = strings_of(e, "ui\\shell\\main_menu\\map_list");
        levels->descriptions = strings_of(
            e, "ui\\shell\\main_menu\\solo_level_select\\map_data");
        /* As on Xbox, the saved campaign's mission and difficulty are picked */
        if(auto const saved = saved_campaign())
            for(auto const& [i, entry] : stl_types::const_enumerate(levels->entries))
                if(campaign_maps[entry] == saved->first)
                {
                    setup.level      = static_cast<u16>(i);
                    setup.difficulty = saved->second;
                }
        return ui_result_t::ok;
    };
    data.on_function(func_t::initialize_sp_level_list_solo, init_levels);
    data.on_function(func_t::initialize_sp_level_list_coop, init_levels);
    data.on_function(func_t::dispose_sp_level_list, ok);
    data.on_function(func_t::solo_level_set_map, ok);

    data.on_function(func_t::mp_level_list_initialize, [&e, &setup, mp_maps, custom_maps](UIFunctionCall const&) {
        setup.coop            = false;
        mp_maps->entries      = available_maps(e, multiplayer_maps);
        mp_maps->custom       = *custom_maps;
        for(auto const game : {MapGameEvent::halo2, MapGameEvent::halo3})
            for(auto& name : world::multiplayer_maps_of(e, game))
                mp_maps->custom.push_back(map_ref_t{game, std::move(name)}.key());
        for(size_t i = 0; i < mp_maps->custom.size(); i++)
            mp_maps->entries.push_back(static_cast<u16>(mp_maps->table + i));
        mp_maps->names        = strings_of(e, "ui\\shell\\main_menu\\mp_map_list");
        mp_maps->descriptions = strings_of(
            e,
            "ui\\shell\\main_menu\\multiplayer_type_select\\mp_map_select\\map_"
            "data");
        return ui_result_t::ok;
    });
    data.on_function(func_t::mp_level_list_dispose, ok);
    data.on_function(func_t::mp_level_select, ok);

    data.on_function(
        func_t::mp_profiles_list_initialize, [&e, game_names](UIFunctionCall const&) {
            game_names->entries.clear();
            game_names->names        = strings_of(e, "ui\\default_multiplayer_game_setting_names");
            game_names->descriptions = strings_of(e, "ui\\shell\\strings\\game_variant_descriptions");
            return ui_result_t::ok;
        });
    /* PC's multiplayer menu: nothing to update, the OK goes straight on */
    data.on_function(func_t::mp_type_set_mode, ok);
    data.on_function(func_t::checking_for_updates_ok, ok);
    data.on_function(func_t::checking_for_updates_dismiss, ok);
    data.on_function(func_t::mp_profiles_list_dispose, ok);

    /* The difficulty list is a plain column list; its focus is the pick */
    data.on_function(func_t::difficulty_menu_init, ok);
    data.bind_focus_start("difficulty_select_list", [&setup] { return setup.difficulty; });
    data.on_function(func_t::set_difficulty, [&setup](UIFunctionCall const& call) {
        if(call.selected)
            setup.difficulty = *call.selected;
        return ui_result_t::ok;
    });

    auto const campaign_map = [&setup, levels]() -> std::optional<std::string_view> {
        /* A profile with nothing played skips the level list: a new campaign */
        if(levels->entries.empty())
            return campaign_maps[0];
        if(setup.level >= levels->entries.size())
            return std::nullopt;
        return campaign_maps[levels->entries[setup.level]];
    };
    auto const load_campaign = [&e, &setup](std::string const& map) {
        Coffee::Logging::cDebug(
            "UI: campaign {} on difficulty {}", map, setup.difficulty);
        setup.start(map);
        /* The same mission and difficulty go on from its checkpoint */
        if(auto const saved = saved_campaign(); saved && saved->first == map && saved->second == setup.difficulty)
            e.subsystem_cast<SaveState>().load_file(SaveState::checkpoint_path(), SaveState::file_settle_frames, map);
    };
    auto start_campaign = [&e, &setup, campaign_map, load_campaign](UIFunctionCall const& call) {
        /* The controllers that picked a profile play, seated in the order
         * they picked; the one starting at least, first if it picked none */
        auto&      lobby  = e.subsystem_cast<LocalLobby>();
        auto const chosen = std::tuple{lobby.profile, lobby.profile_chosen, lobby.order};
        lobby             = {};
        std::vector<libc_types::u32> seats;
        std::tie(lobby.profile, lobby.profile_chosen, seats) = chosen;
        if(call.seat < lobby.profile.size() && !lobby.profile_chosen[call.seat])
        {
            lobby.profile[call.seat]        = e.subsystem_cast<PlayerProfile>().selected;
            lobby.profile_chosen[call.seat] = true;
            seats.insert(seats.begin(), call.seat);
        }
        for(auto controller : seats)
            if(controller < lobby.profile_chosen.size() && lobby.profile_chosen[controller])
                lobby.join(controller);
        auto const map = campaign_map();
        if(!map)
            return ui_result_t::failed;
        if(!setup.coop)
        {
            load_campaign(std::string(*map));
            return ui_result_t::ok;
        }
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget open{.seat_idx = call.seat, .widget = std::string(lobby_screen)};
        e.subsystem_cast<UIEventBus>().inject(ev, &open);
        return ui_result_t::ok;
    };
    /* Y on the difficulties: start in a lobby others on the network join */
    data.bind_button("difficulty_select_list_screen", UINavigation::option, [&setup](u32) {
        setup.coop = !setup.coop;
        return true;
    });
    data.bind_overlay("difficulty_select_list_screen", [&setup]() -> std::vector<UIDataSource::canvas_t::element_t> {
        return {
            {.box = {66, 415, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\y_butn"},
            {.box = {88, 414, 260, 24}, .text = setup.coop ? u"=CO-OP LOBBY: ON" : u"=CO-OP LOBBY: OFF", .bright = setup.coop},
        };
    });
    data.on_function(func_t::main_menu_switch_to_solo_game, start_campaign);
    data.on_function(func_t::start_new_game, start_campaign);
    /* PC's difficulty rows: picking one starts, as its OK would */
    data.on_function(func_t::difficulty_item_select, [&setup, start_campaign](UIFunctionCall const& call) {
        if(call.selected)
            setup.difficulty = *call.selected;
        return start_campaign(call);
    });

    auto start_multiplayer = [&e, &setup, mp_maps](UIFunctionCall const&) {
            if(setup.mp_map >= mp_maps->entries.size())
                return ui_result_t::failed;
            /* A team game needs someone on each side */
            auto const& lobby = e.subsystem_cast<LocalLobby>();
            if(setup.game_type == GameSetup::game_type_t::ctf && lobby.seated_controllers().size() > 1 &&
               !lobby.both_teams() && remote_players(e).empty())
                return ui_result_t::failed;
            setup.seat_team = lobby.team;
            setup.lobby_map.clear();
            auto const map = mp_maps->map_name(mp_maps->entries[setup.mp_map]);
            Coffee::Logging::cDebug(
                "UI: multiplayer {} ({})",
                map,
                magic_enum::enum_name(setup.game_type));
            setup.start(std::string(map));
            return ui_result_t::ok;
        };
    /* On Halo PC's port */
    auto listen = [&e, &setup] {
        GameEvent          ev{GameEvent::ServerConnect};
        ServerConnectEvent connect{
            .type        = ServerConnectEvent::Listen,
            .remote      = std::string(host_endpoint),
            .server_name = setup.server_name,
            .password    = setup.server_password,
        };
        connect.relay_only = e.subsystem_cast<NetworkConfig>().relay_only;
        e.subsystem_cast<NetworkConfig>().register_with_gateway(connect);
#if defined(COFFEE_WASM)
        /* A page cannot open a port: it hosts on the gateway its join screen lists */
        if(auto const& gateway = e.subsystem_cast<NetworkConfig>().gateway_url; !gateway.empty())
            connect.remote = gateway;
#endif
        e.subsystem_cast<GameEventBus>().inject(ev, &connect);
    };
    auto const start_lobby = [&setup, start_multiplayer, load_campaign] {
        if(setup.coop)
            load_campaign(std::exchange(setup.lobby_map, {}));
        else
            start_multiplayer({});
    };
    /* System link's pregame is a lobby: the host's takes players in as it
     * opens, a joined one's waits for the host to start. The split screen
     * one shares its functions */
    auto const joined_lobby = [&e] {
        return e.subsystem_cast<NetworkState>().client_state != NetworkState::ClientState::None;
    };
    auto const enter_lobby = [&e, &setup, mp_maps, campaign_map, listen, joined_lobby](UIFunctionCall const&) {
        setup.in_lobby = true;
        if(joined_lobby() || (!setup.coop && setup.mp_map >= mp_maps->entries.size()))
            return ui_result_t::ok;
        setup.lobby_map = setup.coop ? std::string(campaign_map().value_or(campaign_maps[0]))
                                     : std::string(mp_maps->map_name(mp_maps->entries[setup.mp_map]));
        /* Back from a game, or a new map picked: still serving, its players
         * are only told what the lobby is for now */
        if(e.subsystem_cast<NetworkState>().server_state == NetworkState::ServerState::Listening)
        {
            GameEvent         ev{.type = GameEvent::ServerStateUpdate};
            ServerStateUpdate count{.type = ServerStateUpdate::PlayerCount};
            e.subsystem_cast<GameEventBus>().inject(ev, &count);
            return ui_result_t::ok;
        }
        listen();
        return ui_result_t::ok;
    };
    data.on_function(func_t::net_server_accept_conx, enter_lobby);
    /* A system link start counts down from 10, the host's A again cuts it
     * to 3, and X calls it off; the menu cursor sound ticks the seconds (the
     * Xbox shell has no countdown beep), and its players see it too */
    struct countdown_t
    {
        std::optional<std::chrono::steady_clock::time_point> until;
        i32                                                  shown{-1};
        blam::tagref_t                                       beep{};
    };
    auto countdown = std::make_shared<countdown_t>();
    auto announce  = [&e](i32 seconds) {
        GameEvent         ev{.type = GameEvent::ServerStateUpdate};
        ServerStateUpdate update{.type = ServerStateUpdate::LobbyCountdown};
        update.num_field = seconds;
        e.subsystem_cast<GameEventBus>().inject(ev, &update);
    };
    auto beep = [&e, countdown] {
        if(!countdown->beep.valid())
        {
            auto& ui = e.subsystem_cast<UIElementCache<halo_version>>();
            for(blam::tag_t const& tag : ui.index)
                if(tag.matches(blam::tag_class_t::snd) &&
                   tag.to_name().to_string(ui.magic) == "sound\\sfx\\ui\\cursor")
                    countdown->beep = tag.as_ref();
        }
        auto* bus = e.service<comp_app::EventBus<SoundEvent>>();
        if(!bus || !countdown->beep.valid())
            return;
        SoundEvent     ev{.type = SoundEvent::play_sound};
        PlaySoundEvent play{.sound = &countdown->beep, .relative = true};
        bus->inject(ev, &play);
    };
    data.on_function(func_t::net_game_speed_start, [countdown, joined_lobby](UIFunctionCall const&) {
        if(joined_lobby())
            return ui_result_t::failed;
        auto const now  = std::chrono::steady_clock::now();
        auto const soon = now + std::chrono::seconds(countdown->until ? 3 : 10);
        countdown->until = countdown->until ? std::min(*countdown->until, soon) : soon;
        return ui_result_t::ok;
    });
    auto const call_off = [countdown, announce] {
        if(!countdown->until)
            return false;
        countdown->until.reset();
        countdown->shown = -1;
        announce(-1);
        return true;
    };
    /* Leaving the lobby calls off its countdown */
    auto const leave_lobby = [&e, &setup, call_off, joined_lobby](UIFunctionCall const&) {
        call_off();
        if(joined_lobby())
            setup.coop = false;
        if(!std::exchange(setup.in_lobby, false))
            return ui_result_t::ok;
        setup.lobby_map.clear();
        GameEvent             ev{GameEvent::ServerDisconnect};
        ServerDisconnectEvent disconnect{};
        e.subsystem_cast<GameEventBus>().inject(ev, &disconnect);
        return ui_result_t::ok;
    };
    data.on_function(func_t::net_game_unjoin_player, leave_lobby);
    /* A joined player's X asks the host to call it off */
    data.on_function(func_t::net_game_delay_start, [&e, &setup, call_off, joined_lobby](UIFunctionCall const&) {
        if(!joined_lobby())
            return call_off() ? ui_result_t::ok : ui_result_t::failed;
        if(setup.lobby_countdown < 0)
            return ui_result_t::failed;
        GameEvent       ev{.type = GameEvent::LobbyDelay};
        LobbyDelayEvent delay{};
        e.subsystem_cast<GameEventBus>().inject(ev, &delay);
        return ui_result_t::ok;
    });
    e.subsystem_cast<GameEventBus>().addEventFunction<LobbyDelayEvent>(0, [call_off, joined_lobby](GameEvent&, LobbyDelayEvent*) {
        if(!joined_lobby())
            call_off();
    });
    /* Up and down pick a joined player in the host's, accept removes them
     * once it is confirmed */
    auto const pick = std::make_shared<lobby_pick_t>();
    data.bind_grab(
        xbox_menus ? std::string_view(lobby_screen).substr(std::string_view(lobby_screen).rfind('\\') + 1)
                   : std::string_view(lobby_screen),
        [&e, pick, joined_lobby, call_off](u32 action) {
            auto const names = joined_lobby() ? std::map<u32, std::string>() : remote_names(e);
            auto const at    = pick->row(names);
            auto const move  = [&](size_t row) { pick->player = std::next(names.begin(), static_cast<std::ptrdiff_t>(row))->first; };
            if(pick->asked)
            {
                if(action == UINavigation::accept)
                {
                    GameEvent       ev{GameEvent::KickPlayer};
                    KickPlayerEvent kick{.player_idx = *pick->player};
                    e.subsystem_cast<GameEventBus>().inject(ev, &kick);
                    *pick = {};
                } else if(action == UINavigation::back)
                    pick->asked = false;
                return true;
            }
            switch(action)
            {
            case UINavigation::down:
                if(!names.empty())
                    move(at ? std::min(*at + 1, names.size() - 1) : 0);
                return !names.empty();
            case UINavigation::up:
                if(at && *at > 0)
                    move(*at - 1);
                else
                    pick->player.reset();
                return at.has_value();
            case UINavigation::accept:
                if(at)
                {
                    call_off();
                    pick->asked = true;
                }
                return at.has_value();
            case UINavigation::back:
                pick->player.reset();
                return at.has_value();
            default:
                pick->player.reset();
                return false;
            }
        });
    /* The host's says who it still waits for, as the split screen one does,
     * or how long until the start; the clock runs while it is shown */
    data.bind_text("choose_teams_text",
                   [&e, &setup, joined_lobby, countdown, announce, beep, start_lobby, pick](std::u16string_view) {
                       auto const seconds = [](i32 left) {
                           return utf8::utf8to16(fmt::format("Game starts in {}", left));
                       };
                       if(joined_lobby())
                           return setup.lobby_countdown >= 0 ? seconds(setup.lobby_countdown)
                                                             : std::u16string(u"Waiting for the host to start");
                       if(countdown->until)
                       {
                           auto const left = std::chrono::ceil<std::chrono::seconds>(
                                                 *countdown->until - std::chrono::steady_clock::now())
                                                 .count();
                           if(left <= 0)
                           {
                               countdown->until.reset();
                               countdown->shown = -1;
                               start_lobby();
                               return std::u16string();
                           }
                           if(left != countdown->shown)
                           {
                               countdown->shown = static_cast<i32>(left);
                               announce(countdown->shown);
                               beep();
                           }
                           return seconds(static_cast<i32>(left));
                       }
                       if(setup.in_lobby && !remote_names(e).empty())
                           return lobby_hint(e, *pick);
                       auto const words = strings_of(e, "ui\\multiplayer_game_text");
                       auto const at    = static_cast<size_t>(pregame_directions(e));
                       return at < words.size() ? words[at] : std::u16string();
                   });
    /* No teams to select in co-op */
    data.bind_shown("header_select_teams", [&setup] { return !(setup.in_lobby && setup.coop); });
    /* Only the host starts the game; a joined player may leave, and delay a
     * countdown */
    for(auto const* key : {"a_butn", "=start_game"})
        data.bind_shown(key, [&setup, joined_lobby] { return !(setup.in_lobby && joined_lobby()); });
    for(auto const* key : {"x_butn", "=delay_game"})
        data.bind_shown(key, [&setup, joined_lobby] {
            return !(setup.in_lobby && joined_lobby()) || setup.lobby_countdown >= 0;
        });
    /* A server still in its menu has its players wait in the lobby */
    e.subsystem_cast<GameEventBus>().addEventFunction<MapLoadByNameEvent>(
        0, [&setup, countdown](GameEvent&, MapLoadByNameEvent* load) {
            setup.in_lobby        = false;
            setup.coop            = false;
            setup.lobby_countdown = -1;
            countdown->until.reset();
            countdown->shown = -1;
            if(load->origin != MapLoadEvent::Remote)
                return;
            setup.lobby_map.clear();
            if(load->map_name.str() == "ui")
                setup.open_in_menu(lobby_screen);
        });
    /* Whoever joins is told what the lobby is for */
    auto& game_bus = e.subsystem_cast<GameEventBus>();
    game_bus.addEventFunction<ServerStateUpdate>(
        0, [&game_bus, &setup, joined_lobby](GameEvent&, ServerStateUpdate* update) {
            if(joined_lobby())
            {
                if(update->type == ServerStateUpdate::LobbyMap)
                    setup.lobby_map = std::string(update->string_field.str());
                else if(update->type == ServerStateUpdate::LobbyCountdown)
                    setup.lobby_countdown = update->num_field;
                else if(update->type == ServerStateUpdate::LobbyGame &&
                        (setup.coop = update->num_field <= lobby_coop))
                    setup.difficulty = static_cast<u16>(std::clamp(lobby_coop - update->num_field, 0, 3));
                else if(update->type == ServerStateUpdate::LobbyGame && update->num_field >= 0)
                    variants::apply(setup, static_cast<u16>(std::min(update->num_field, 0xFFFF)));
                else if(update->type == ServerStateUpdate::LobbyGame)
                    setup.game_type = magic_enum::enum_cast<GameSetup::game_type_t>(static_cast<u16>(-1 - update->num_field))
                                          .value_or(GameSetup::game_type_t::slayer);
                return;
            }
            if(update->type != ServerStateUpdate::PlayerCount || setup.lobby_map.empty())
                return;
            GameEvent         ev{.type = GameEvent::ServerStateUpdate};
            ServerStateUpdate map{.type = ServerStateUpdate::LobbyMap};
            map.string_field = blam::bl_string::from(setup.lobby_map).value_or(blam::bl_string{});
            game_bus.inject(ev, &map);
            ServerStateUpdate game{.type = ServerStateUpdate::LobbyGame};
            game.num_field = setup.coop ? lobby_coop - setup.difficulty
                             : setup.variant < variants::all.size() ? setup.variant : -1 - static_cast<i32>(setup.game_type);
            game_bus.inject(ev, &game);
        });
    /* PC's lobby, opened by its server setup: every controller plugged in
     * plays */
    data.on_function(func_t::ss_start_game, [&e, &data, enter_lobby](UIFunctionCall const& call) {
        if(auto* pads = e.service<comp_app::ControllerInput>())
            for(u32 i = 0; i < pads->count(); ++i)
                data.call(UIFunctionCall{.function = func_t::join_controller_to_mp_game, .seat = i});
        enter_lobby(call);
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget open{.widget = std::string(lobby_screen)};
        e.subsystem_cast<UIEventBus>().inject(ev, &open);
        return ui_result_t::ok;
    });
    data.bind_canvas(
        "lobby",
        {
            .elements = [&e, &data, &setup, joined_lobby, pick] { return lobby_elements(e, data, setup, joined_lobby(), *pick); },
            .press =
                [&e, start_lobby, joined_lobby](u16 button) {
                    if(button == 0 && !joined_lobby())
                    {
                        start_lobby();
                        return;
                    }
                    if(button == 1 && !joined_lobby())
                    {
                        UIEvent      ev{.type = UIEvent::open_widget};
                        UIOpenWidget open{.widget = "bots"};
                        e.subsystem_cast<UIEventBus>().inject(ev, &open);
                        return;
                    }
                    UIEvent      ev{.type = UIEvent::navigation};
                    UINavigation back{.action = UINavigation::back};
                    e.subsystem_cast<UIEventBus>().inject(ev, &back);
                },
            .leave = [leave_lobby] { leave_lobby({}); },
        });
    data.on_function(func_t::server_settings_init, ok);
    /* Typed on the keyboard its rows bring up */
    data.on_function(func_t::ss_edit_server_name, [&setup](UIFunctionCall const& call) {
        setup.server_name = utf8::utf16to8(call.text);
        return ui_result_t::ok;
    });
    data.on_function(func_t::ss_edit_server_password, [&e, &setup](UIFunctionCall const& call) {
        setup.server_password = utf8::utf16to8(call.text);
        GameEvent           ev{GameEvent::ServerPassword};
        ServerPasswordEvent change{.password = setup.server_password};
        e.subsystem_cast<GameEventBus>().inject(ev, &change);
        return ui_result_t::ok;
    });
    /* Unnamed, it lists as the host player's profile */
    data.bind_text("server_name_value_label", [&e, &setup](std::u16string_view) {
        if(!setup.server_name.empty())
            return std::u16string(utf8::utf8to16(setup.server_name));
        auto const& profile = e.subsystem_cast<PlayerProfile>();
        return profile.at(profile.selected).name;
    });
    /* Where players will find it once it starts */
    using lan_t = std::pair<std::chrono::steady_clock::time_point, std::optional<std::string>>;
    data.bind_text("server_ip_value_label", [&e, lan = std::make_shared<lan_t>()](std::u16string_view) {
        auto const& net = e.subsystem_cast<NetworkConfig>();
        if(net.relay_only && !net.gateway_url.empty())
            return std::u16string(u"GATEWAY RELAY");
        /* Asked again every few seconds, not every frame */
        if(auto const now = std::chrono::steady_clock::now(); now >= lan->first)
            *lan = {now + std::chrono::seconds(5), lan_address()};
        return lan->second ? utf8::utf8to16(*lan->second + ":" + std::string(host_port)) : std::u16string(u"UNKNOWN");
    });
    data.bind_text("server_password_value_label", [&setup](std::u16string_view) {
        return setup.server_password.empty() ? std::u16string(u"NONE")
                                             : std::u16string(utf8::utf8to16(setup.server_password).size(), u'*');
    });

    /* QUIT / LEAVE GAME: disconnect, then load ui.map; a campaign is saved
     * first, where F7 and --checkpoint last find it */
    auto leave_game = [&e, &setup](UIFunctionCall const&) {
        if(e.subsystem_cast<GameState>().kind == GameState::kind_t::campaign &&
           e.subsystem_cast<NetworkState>().client_state == NetworkState::ClientState::None)
            e.subsystem_cast<SaveState>().save_file(SaveState::checkpoint_path());
        GameEvent             ev{GameEvent::ServerDisconnect};
        ServerDisconnectEvent disconnect{};
        e.subsystem_cast<GameEventBus>().inject(ev, &disconnect);
        setup.start("ui");
        return ui_result_t::ok;
    };
    data.on_function(func_t::pause_game_return_to_main_menu, leave_game);
    /* The carnage report's buttons: B back to the menu and out of a network
     * game, A on to another. A host keeps its players: they follow it back
     * to its lobby, where RB picks the next map */
    e.subsystem_cast<GameEventBus>().addEventFunction<PostgameChoiceEvent>(
        0, [&e, &setup](GameEvent&, PostgameChoiceEvent* choice) {
            auto const& net     = e.subsystem_cast<NetworkState>();
            bool const  hosting = net.server_state == NetworkState::ServerState::Listening;
            if(choice->pick_game && net.client_state != NetworkState::ClientState::None)
                return;
            if(!choice->pick_game || !hosting)
            {
                GameEvent             ev{GameEvent::ServerDisconnect};
                ServerDisconnectEvent disconnect{};
                e.subsystem_cast<GameEventBus>().inject(ev, &disconnect);
            }
            if(choice->pick_game)
                setup.open_in_menu(
                    hosting && xbox_menus
                        ? lobby_screen
                        : "ui\\shell\\main_menu\\multiplayer_type_select\\split_screen\\splitscreen_map_select_postgame_wrapper");
            setup.start("ui");
        });
    data.on_function(func_t::mp_game_player_quit, leave_game);

    /* Joined by a link or the command line, a server may want a password */
    auto rejoin = std::make_shared<ServerConnectEvent>();
    data.on_function(join_password_function, [&e, rejoin](UIFunctionCall const& call) {
        if(call.text.empty())
            return ui_result_t::failed;
        rejoin->password = utf8::utf16to8(call.text);
        GameEvent ev{GameEvent::ServerConnect};
        auto      connect = *rejoin;
        e.subsystem_cast<GameEventBus>().inject(ev, &connect);
        return ui_result_t::ok;
    });
    /* Out of a network game: back to the menu, with a dialog saying why
     * unless the host simply left */
    e.subsystem_cast<GameEventBus>().addEventFunction<ServerDisconnectedEvent>(
        0, [&setup, rejoin](GameEvent&, ServerDisconnectedEvent* gone) {
            using reason_t = ServerDisconnectedEvent::reason_t;
            if(gone->wants_password)
            {
                *rejoin = std::move(*gone->wants_password);
                setup.open_in_menu({});
                setup.leave({});
                return;
            }
            std::string message = gone->message;
            if(message.empty())
                switch(gone->reason)
                {
                case reason_t::closed:
                    message = "The server closed the connection.";
                    break;
                case reason_t::connection_lost:
                    message = "Lost the connection to the server.";
                    break;
                case reason_t::join_failed:
                    message = "Couldn't join the game.";
                    break;
                case reason_t::hosting_failed:
                    message = "Couldn't host the game.";
                    break;
                case reason_t::host_left:
                    message = "The host left the game.";
                    break;
                }
            setup.leave(std::move(message));
        });
    data.bind_text("error_text_box", [&setup](std::u16string_view text) {
        return setup.error_text().empty() ? std::u16string(text)
                                          : setup.error_text();
    });

    /* The selection lives in GameSetup, the lists only page through it */
    auto clamp_to = [](std::shared_ptr<list_source_t> const& src, u16 value) {
        return src->entries.empty()
                   ? u16(0)
                   : std::min<u16>(value, static_cast<u16>(src->entries.size() - 1));
    };
    auto const level_list = [&setup, levels, clamp_to] {
        return list_t{
            .count = [levels] { return static_cast<u16>(levels->entries.size()); },
            .get   = [&setup] { return setup.level; },
            .set   = [&setup, levels, clamp_to](
                       u16 value) { setup.level = clamp_to(levels, value); },
            .text  = [levels](std::string_view widget, u16 item) {
                return levels->text(widget, item);
            },
            .image = [levels](u16 item) { return levels->entries.at(item); },
        };
    };
    data.bind_list(input_t::solo_level_select_update, level_list());
    data.bind_list(input_t::solo_map_list_update, column_of(level_list()));
    auto const mp_map_list = list_t{
            .count = [mp_maps] { return static_cast<u16>(mp_maps->entries.size()); },
            .get   = [&setup] { return setup.mp_map; },
            .set   = [&setup, mp_maps, clamp_to](
                       u16 value) { setup.mp_map = clamp_to(mp_maps, value); },
            .text  = [mp_maps](std::string_view widget, u16 item) {
                return mp_maps->text(widget, item);
            },
            .image = [mp_maps](u16 item) { return std::min(mp_maps->entries.at(item), mp_maps->table); },
        };
    data.bind_list(input_t::mp_level_select_update, list_t(mp_map_list));
    data.bind_list(input_t::mp_map_list_update, column_of(mp_map_list));
    /* The saved game types, then the built-in variants */
    auto const& types        = e.subsystem_cast<GameTypes>();
    auto const  variant_list = list_t{
            .count = [&types] { return static_cast<u16>(types.saved.size() + variants::all.size()); },
            .get   = [&setup, &types] {
                auto const saved = static_cast<u16>(types.saved.size());
                if(setup.custom && *setup.custom < saved)
                    return *setup.custom;
                if(setup.variant < variants::all.size())
                    return static_cast<u16>(saved + setup.variant);
                for(u16 i = 0; i < variants::all.size(); ++i)
                    if(variants::all[i].type == setup.game_type)
                        return static_cast<u16>(saved + i);
                return saved;
            },
            .set  = [&setup, &types](u16 value) {
                if(value < types.saved.size())
                    gametypes::apply(setup, types.saved[value], value);
                else
                    variants::apply(setup, static_cast<u16>(value - types.saved.size()));
            },
            .text = [game_names, &types](std::string_view widget, u16 item) {
                bool const data = widget.ends_with("_data");
                if(item < types.saved.size())
                    return data ? gametypes::description(types.saved[item]) : types.saved[item].name;
                item -= static_cast<u16>(types.saved.size());
                if(item < variants::all.size() && !variants::all[item].name.empty())
                    return std::u16string(data ? variants::all[item].description : variants::all[item].name);
                auto const& from = data ? game_names->descriptions : game_names->names;
                auto const  at   = widget.ends_with("_data") ? item + variants::first_description : item;
                return at < from.size() ? from[at] : std::u16string{};
            },
            /* game_type_grafix by the variant's type */
            .image = [&types](u16 item) {
                using t         = GameSetup::game_type_t;
                auto const saved = types.saved.size();
                auto const type  = item < saved                         ? types.saved[item].type
                                   : item - saved < variants::all.size() ? variants::all[item - saved].type
                                                                         : t::slayer;
                for(u16 i = 0; i < game_types.size(); ++i)
                    if(game_types[i].type == (type == t::infection ? t::slayer : type))
                        return i;
                return u16(0);
            },
        };
    /* Accepted as it came up highlighted, nothing has picked it yet; a
     * server's rules from a past game are not a pick */
    data.on_function(func_t::mp_profile_set_for_game, [&setup, &types, variant_list](UIFunctionCall const&) {
        if(setup.variant >= variants::all.size() && (!setup.custom || *setup.custom >= types.saved.size()))
            variant_list.set(variant_list.get());
        return ui_result_t::ok;
    });
    data.bind_list(input_t::mp_profile_list_update, list_t(variant_list));
    data.bind_list(input_t::gt_select_list_update, column_of(variant_list));

    /* The pregame screen's summary of the game about to start: its text
     * boxes pick from ui\multiplayer_game_text by their game data input */
    auto const& lobby    = e.subsystem_cast<LocalLobby>();
    auto const& profiles = e.subsystem_cast<PlayerProfile>();
    auto const juggernaut = [&setup] { return game_option(setup, "ball_type") == 2; };
    using t = GameSetup::game_type_t;
    data.bind_index(input_t::mp_set_textbox_game_ruleset, [&setup, juggernaut]() -> std::optional<i32> {
        switch(setup.game_type)
        {
        case t::ctf:
            return pregame_text::ctf;
        case t::slayer:
        case t::infection: /* no words of its own in the game's strings */
            return pregame_text::slayer;
        case t::oddball:
            return juggernaut() ? pregame_text::juggernaut : pregame_text::oddball;
        case t::koth:
            return pregame_text::koth;
        case t::race:
            return pregame_text::race;
        }
        return std::nullopt;
    });
    /* Rockets, Snipers and the like by their own name, not their type's */
    data.bind_index_text(input_t::mp_set_textbox_game_ruleset, [&setup, variant_list](i32) {
        if(setup.custom)
            return setup.custom_name;
        return setup.variant < variants::all.size() ? variant_list.text("", variant_list.get()) : std::u16string();
    });
    data.bind_index(input_t::mp_set_textbox_teams_noteams, [&setup]() -> std::optional<i32> {
        return setup.game_type == t::ctf || setup.team_play.value_or(false) ? pregame_text::team_game
                                                                            : pregame_text::free_for_all;
    });
    data.bind_index(input_t::mp_set_textbox_score_limit_type, [&setup]() -> std::optional<i32> {
        auto const goal = score_goal(setup);
        return goal ? pregame_text::captures + goal->unit : pregame_text::blank;
    });
    data.bind_index(input_t::mp_game_directions, [&e]() -> std::optional<i32> { return pregame_directions(e); });
    data.bind_text("score_limit_value_text_box", [&setup](std::u16string_view) {
        auto const goal = score_goal(setup);
        auto const text = goal ? std::to_string(goal->limit) : std::string();
        return std::u16string(text.begin(), text.end());
    });
    data.bind_text("number_of_players_text_box", [&lobby, &setup](std::u16string_view) {
        auto text = std::to_string(std::max<size_t>(lobby.seated_controllers().size(), 1));
        if(setup.bots > 0)
            text += fmt::format(" + {} {} BOTS", setup.bots, bot_skills[std::min<size_t>(setup.bot_skill, 3)]);
        return std::u16string(text.begin(), text.end());
    });
    /* Y in the host's lobby opens the bots' settings, a screen the map lacks,
     * calling off a countdown */
    auto const open_bots = [&e, joined_lobby, call_off](u32) {
        if(joined_lobby())
            return false;
        call_off();
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget open{.widget = "bots"};
        e.subsystem_cast<UIEventBus>().inject(ev, &open);
        return true;
    };
    data.bind_button(std::string_view(lobby_screen).substr(std::string_view(lobby_screen).rfind('\\') + 1),
                     UINavigation::option, open_bots);
    /* X on the multiplayer menu lists the films kept, newest first */
    auto film_focus = std::make_shared<u16>(0);
    auto play_film  = [&e, &setup](film::entry_t const& film) {
        if(film.unplayable)
            return;
        film::play(e, film, [&setup] {
            setup.start("ui");
            setup.open_in_menu("films");
        });
        /* The film's controllers take the seats, in its order */
        auto& lobby  = e.subsystem_cast<LocalLobby>();
        lobby.joined = {};
        lobby.order.clear();
        lobby.keyboard_apart = false;
        lobby.keyboard_slot.reset();
        for(auto controller : film::controllers(e))
            lobby.join(controller);
        setup.start(film.map);
    };
    auto const film_text = [](std::string const& line) { return utf8::utf8to16(utf8::replace_invalid(line)); };
    data.bind_button("multiplayer_type_select_screen", UINavigation::option_2, [&e, &data, film_focus, play_film, film_text](u32 seat) {
        *film_focus = 0;
        if constexpr(xbox_menus)
        {
            /* The Xbox menus' own look: a page on the multiplayer menu, of
             * the films there are now, as many as its panel holds */
            constexpr size_t                       shown = 9;
            std::vector<UIDataSource::extra_row_t> rows;
            auto                                   films = film::list();
            films.resize(std::min(films.size(), shown));
            for(auto const& film : films)
                rows.push_back({
                    .label = film_text(film.unplayable && !film.game.empty() ? fmt::format("{} [{}]", film.map, film.game) : film.map),
                    .get   = [] { return u16(0); },
                    .set   = [](u16) {},
                    .press = [film, play_film] { play_film(film); },
                });
            data.bind_page("films", {
                                        .title  = u"FILMS",
                                        .screen = "ui\\shell\\main_menu\\multiplayer_type_select\\multiplayer_type_select_screen",
                                        .list   = "multiplayer_type_select_list",
                                        .rows   = std::move(rows),
                                        .focus  = [film_focus](u16 row) { *film_focus = row; },
                                        /* A film it cannot play has nothing to accept */
                                        .hidden = [film_focus, films](std::string_view widget) {
                                            return (widget == "a_butn" || widget == "=accept") &&
                                                   *film_focus < films.size() && films[*film_focus].unplayable;
                                        },
                                    });
        }
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget open{.seat_idx = seat, .widget = "films"};
        e.subsystem_cast<UIEventBus>().inject(ev, &open);
        return true;
    });
    data.bind_overlay("multiplayer_type_select_screen", [] -> std::vector<UIDataSource::canvas_t::element_t> {
        /* PC's corner holds the profile's name */
        f32 const x = xbox_menus ? 40.f : 200.f;
        return {
            {.box = {x, 444, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\x_butn"},
            {.box = {x + 22, 444, 138, 24}, .text = u"=FILMS"},
        };
    });
    /* A saved pick is only asked for again when a map fails to load: X picks another */
    if constexpr(compile_info::platform::is_android)
        if(e.service<comp_app::FilePicker>())
        {
            data.bind_button("main_menu", UINavigation::option_2, [&e](u32) {
                e.service<comp_app::FilePicker>()->open_directory();
                return true;
            });
            data.bind_overlay("main_menu", [] -> std::vector<UIDataSource::canvas_t::element_t> {
                f32 const x = xbox_menus ? 40.f : 200.f;
                return {
                    {.box = {x, 444, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\x_butn"},
                    {.box = {x + 22, 444, 180, 24}, .text = u"=MAPS FOLDER"},
                };
            });
        }
    /* Beside the Xbox page's rows, the focused film, on the backdrop of the
     * screen's own description panel, which a page leaves out */
    if constexpr(xbox_menus)
        data.bind_overlay("films", [film_focus, film_text] -> std::vector<UIDataSource::canvas_t::element_t> {
            UIDataSource::canvas_t::element_t const backdrop{
                .box = {275, 78, 320, 322}, .bitmap = "ui\\shell\\bitmaps\\list_field"};
            auto const films = film::list();
            if(films.empty())
                return {backdrop, {.box = {290, 110, 280, 60}, .text = u"No films yet. F8 records one in a game."}};
            auto const& film = films[std::min<size_t>(*film_focus, films.size() - 1)];
            std::vector<UIDataSource::canvas_t::element_t> out = {
                backdrop,
                {.box = {290, 110, 280, 24}, .text = film_text(film.map), .bright = true, .marquee = true},
                {.box = {290, 136, 280, 24}, .text = film_text(film.recorded.empty() ? "Recorded before films kept a date" : film.recorded)},
            };
            if(film.unplayable)
                out.push_back({.box = {290, 300, 280, 90}, .text = film_text(*film.unplayable + ", so it cannot be played here.")});
            return out;
        });
    else
    data.bind_canvas(
        "films",
        {
            .elements =
                [film_focus] {
                    using element_t = UIDataSource::canvas_t::element_t;
                    auto const text = [](std::string const& line) { return utf8::utf8to16(utf8::replace_invalid(line)); };
                    std::vector<element_t> out = {
                        {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\gradient_big"},
                        {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\join_game_border"},
                        {.box = {40, 40, 560, 40}, .text = u"FILMS", .bright = true},
                        {.box = {40, 444, 560, 24}, .text = u"A=PLAY  B=BACK"},
                    };
                    auto const films = film::list();
                    if(films.empty())
                    {
                        out.push_back({.box = {40, 120, 560, 60}, .text = u"No films yet. F8 records one in a game."});
                        return out;
                    }
                    /* Rows scroll to keep the focus in view; those out of it
                     * stay buttons, drawn as nothing */
                    constexpr size_t shown = 7;
                    size_t const     focus = std::min<size_t>(*film_focus, films.size() - 1);
                    size_t const     first = std::min(focus - std::min(focus, shown / 2), films.size() - std::min(films.size(), shown));
                    for(size_t i = 0; i < films.size(); i++)
                    {
                        auto const& film = films[i];
                        if(i < first || i >= first + shown)
                        {
                            out.push_back({.box = {0, 0, 0, 0}, .button = true});
                            continue;
                        }
                        auto const label = film.unplayable && !film.game.empty() ? fmt::format("{} [{}]", film.map, film.game) : film.map;
                        out.push_back({.box = {40, 100 + f32(i - first) * 40, 260, 32}, .bitmap = "ui\\shell\\bitmaps\\option_bkds_sm",
                                       .text = text(label), .bright = i == focus, .marquee = true, .button = true});
                    }
                    /* The focused film; the thumbnail goes in the frame above its details */
                    auto const& film = films[focus];
                    out.push_back({.box = {322, 96, 290, 300}, .bitmap = "ui\\shell\\bitmaps\\sel_list_desc_bkd", .content = {220, 335}});
                    out.push_back({.box = {340, 230, 260, 24}, .text = text(film.map), .bright = true, .marquee = true});
                    out.push_back({.box = {340, 256, 260, 24}, .text = text(film.recorded.empty() ? "Recorded before films kept a date" : film.recorded)});
                    if(film.unplayable)
                        out.push_back({.box = {340, 290, 260, 96}, .text = text(*film.unplayable + ", so it cannot be played here.")});
                    if(first > 0)
                        out.push_back({.box = {40, 76, 260, 24}, .text = u"...", .centred = true});
                    if(first + shown < films.size())
                        out.push_back({.box = {40, 100 + f32(shown) * 40, 260, 24}, .text = u"...", .centred = true});
                    return out;
                },
            .press =
                [play_film](u16 button) {
                    auto const films = film::list();
                    if(button < films.size())
                        play_film(films[button]);
                },
            .leave = [] {},
            .focus = [film_focus](u16 button) { *film_focus = button; },
        });
    data.bind_button("splitscreen_pregame_screen", UINavigation::option, open_bots);
    /* LB (C on a keyboard) in the host's lobby copies the join string to
     * hand out; without a clipboard it is shown instead */
    auto copied    = std::make_shared<std::optional<std::chrono::steady_clock::time_point>>();
    auto copy_join = [&e, joined_lobby, copied](u32) {
        auto const& join = e.subsystem_cast<NetworkState>().join_string;
        if(joined_lobby() || !join)
            return false;
        if(auto* clipboard = e.service<comp_app::Clipboard>())
            clipboard->push(*join);
        *copied = std::chrono::steady_clock::now();
        return true;
    };
    data.bind_button(std::string_view(lobby_screen).substr(std::string_view(lobby_screen).rfind('\\') + 1),
                     UINavigation::copy, copy_join);
    data.bind_button("splitscreen_pregame_screen", UINavigation::copy, copy_join);
    /* RB (M on a keyboard) in the host's lobby picks another map and game */
    if constexpr(xbox_menus)
        data.bind_button(std::string_view(lobby_screen).substr(std::string_view(lobby_screen).rfind('\\') + 1),
                         UINavigation::pick_map, [&e, &setup, joined_lobby](u32 seat) {
                             if(joined_lobby())
                                 return false;
                             UIEvent      ev{.type = UIEvent::open_widget};
                             UIOpenWidget open{
                                 .seat_idx = seat,
                                 .widget   = setup.coop ? "ui\\shell\\main_menu\\solo_level_select\\solo_level_select_screen"
                                                        : "ui\\shell\\main_menu\\multiplayer_type_select\\connected\\"
                                                          "connected_map_select_wrapper",
                             };
                             e.subsystem_cast<UIEventBus>().inject(ev, &open);
                             return true;
                         });
    /* The host's hints for these, under the screen's own */
    for(auto const* screen : {"connected_pregame_screen", "splitscreen_pregame_screen"})
        data.bind_overlay(screen, [&e, &data, &setup, joined_lobby, copied, screen, pick]()
                                      -> std::vector<UIDataSource::canvas_t::element_t> {
            /* Beside Xbox's player list, the game about to start */
            std::vector<UIDataSource::canvas_t::element_t> out;
            if(xbox_menus && std::string_view(screen) == "connected_pregame_screen")
            {
                auto const others = remote_players(e).size();
                if(others == 0)
                    out = game_summary(e, data, setup, lobby_players(e).size(), 322, 115);
                else if(others < 3)
                    out = game_card(e, data, setup);
                if(setup.coop)
                    out.push_back({.box    = {35, 11, 363, 59},
                                   .bitmap = "ui\\shell\\main_menu\\multiplayer_type_select\\header_multiplayer"});
            }
            if(joined_lobby())
                return out;
            if(auto const names = remote_names(e); xbox_menus && std::string_view(screen) == "connected_pregame_screen")
                if(auto const row = pick->row(names))
                {
                    libc_types::f32 const y = 119.f + 97.f * static_cast<libc_types::f32>(*row - pick->top(names, xbox_machines));
                    out.push_back({.box = {326, y, 132, 26}, .bitmap = "ui\\shell\\bitmaps\\option_bkds", .image = 1, .content = {512, 32}});
                    out.push_back({.box = {334, y + 2, 124, 24}, .text = picked_name(e, *pick).substr(0, 13), .bright = true});
                }
            out.push_back({.box = {130, 444, 22, 22}, .bitmap = "ui\\shell\\bitmaps\\y_butn"});
            out.push_back({.box = {152, 444, 120, 24}, .text = u"=SETTINGS"});
            auto const& join = e.subsystem_cast<NetworkState>().join_string;
            if(!join)
            {
                std::ranges::move(removal_dialog(e, *pick), std::back_inserter(out));
                return out;
            }
            bool const shown = *copied && std::chrono::steady_clock::now() - **copied < std::chrono::seconds(4);
            out.push_back({.box = {290, 444, 150, 24}, .text = shown ? u"COPIED" : u"LB=COPY JOIN"});
            if constexpr(xbox_menus)
                out.push_back({.box = {450, 444, 180, 24}, .text = u"RB=CHANGE MAP"});
            if(shown && !e.service<comp_app::Clipboard>())
                out.push_back({.box = {20, 386, 600, 24}, .text = utf8::utf8to16(*join), .bright = true});
            std::ranges::move(removal_dialog(e, *pick), std::back_inserter(out));
            return out;
        });
    /* Forge: the free camera and spawning, for clients and the host's own
     * seats alike; leaving it puts free cameras back in their bodies */
    auto const set_forge = [&e](bool on) {
        e.subsystem_cast<NetworkState>().allow_freecam = on;
        for(auto player : e.select<PlayerInfo>())
        {
            auto& info = player.get<PlayerInfo>();
            if(info.is_remote() || info.bot)
                continue;
            info.permissions.freecam = on;
            info.permissions.spawn   = on && !info.permissions.spectator;
            if(!on && !info.permissions.spectator)
                info.mode.physics = true;
        }
    };
    auto const ask_password = [&e] {
        UIEvent      ev{.type = UIEvent::open_widget};
        UIOpenWidget ask{.ask = func_t::ss_edit_server_password};
        e.subsystem_cast<UIEventBus>().inject(ev, &ask);
    };
    if constexpr(xbox_menus)
    {
        /* The Xbox menus' own look: a page on the advanced controls screen */
        using row_t = UIDataSource::extra_row_t;
        std::vector<std::u16string> counts, skills;
        for(u16 i = 0; i <= max_bots; i++)
            counts.push_back(utf8::utf8to16(std::to_string(i)));
        for(auto const* skill : bot_skills)
            skills.push_back(utf8::utf8to16(std::string(skill)));
        data.bind_page(
            "bots",
            {
                .title  = u"HOST SETTINGS",
                .screen = "ui\\shell\\main_menu\\settings_select\\player_setup\\player_profile_edit\\advanced_controls\\"
                          "advanced_controls_screen",
                .list   = "advanced_controls_menu",
                .rows   = {
                    row_t{
                        .label  = u"BOTS",
                        .values = std::move(counts),
                        .get    = [&setup] { return setup.bots; },
                        .set    = [&setup](u16 value) { setup.bots = value; },
                    },
                    row_t{
                        .label  = u"SKILL",
                        .values = std::move(skills),
                        .get    = [&setup] { return setup.bot_skill; },
                        .set    = [&setup](u16 value) { setup.bot_skill = value; },
                    },
                    row_t{
                        .label  = u"FORGE",
                        .values = {u"OFF", u"ON"},
                        .get    = [&e] { return u16(e.subsystem_cast<NetworkState>().allow_freecam ? 1 : 0); },
                        .set    = [set_forge](u16 value) { set_forge(value != 0); },
                    },
                    row_t{
                        .label  = u"PASSWORD",
                        .values = {u"NONE", u"SET"},
                        .get    = [&setup] { return u16(setup.server_password.empty() ? 0 : 1); },
                        .set    = [](u16) {},
                        .press  = ask_password,
                    },
                },
            });
    } else
        data.bind_canvas(
            "bots",
            {
                .elements =
                    [&e, &setup] {
                        using element_t = UIDataSource::canvas_t::element_t;
                        auto const text = [](std::string const& line) { return std::u16string(line.begin(), line.end()); };
                        std::vector<element_t> out = {
                            {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\gradient_big"},
                            {.box = {0, 0, 640, 480}, .bitmap = "ui\\shell\\bitmaps\\join_game_border"},
                            {.box = {40, 40, 560, 40}, .text = u"HOST SETTINGS", .bright = true},
                            {.box = {40, 340, 560, 60}, .text = u"Bots are server-side players played by the AI. Forge lets players leave their bodies to place objects."},
                        };
                        auto const row = [&out](libc_types::f32 y, std::u16string label) {
                            out.push_back({.box = {160, y, 320, 32}, .bitmap = "ui\\shell\\bitmaps\\option_bkds_sm",
                                           .text = std::move(label), .bright = true, .centred = true, .button = true});
                        };
                        row(160, text(fmt::format("BOTS: {}", setup.bots)));
                        row(200, text(fmt::format("SKILL: {}", bot_skills[std::min<size_t>(setup.bot_skill, 3)])));
                        row(240, text(fmt::format("FORGE: {}", e.subsystem_cast<NetworkState>().allow_freecam ? "ON" : "OFF")));
                        row(280, setup.server_password.empty() ? u"PASSWORD: NONE" : u"PASSWORD: SET");
                        out.push_back({.box = {256, 450, 128, 24}, .bitmap = "ui\\shell\\bitmaps\\text_button_background",
                                       .text = u"DONE", .bright = true, .centred = true, .button = true});
                        return out;
                    },
                .press =
                    [&e, &setup, set_forge, ask_password](u16 button) {
                        if(button == 0)
                        {
                            /* One at a time to 16, then in bigger steps up to the cap */
                            u16 const step = setup.bots < 16 ? 1 : setup.bots < 64 ? 8 : 32;
                            setup.bots     = setup.bots >= max_bots ? 0 : std::min<u16>(setup.bots + step, max_bots);
                        } else if(button == 1)
                            setup.bot_skill = static_cast<u16>((setup.bot_skill + 1) % 4);
                        else if(button == 2)
                            set_forge(!e.subsystem_cast<NetworkState>().allow_freecam);
                        else if(button == 3)
                            ask_password();
                        else
                        {
                            UIEvent      ev{.type = UIEvent::navigation};
                            UINavigation back{.action = UINavigation::back};
                            e.subsystem_cast<UIEventBus>().inject(ev, &back);
                        }
                    },
                .leave = [] {},
            });
    /* game_type_grafix: CTF, KOTH, Slayer, Oddball, Race */
    data.bind_index(input_t::mp_set_bitmap_for_ruleset, [&setup]() -> std::optional<i32> {
        switch(setup.game_type)
        {
        case t::ctf:
            return 0;
        case t::koth:
            return 1;
        case t::slayer:
        case t::infection:
            return 2;
        case t::oddball:
            return 3;
        case t::race:
            return 4;
        }
        return std::nullopt;
    });
    /* The chosen map, by its place in mp_map_list and mp_map_grafix */
    auto const chosen_map = [&setup, mp_maps]() -> std::optional<i32> {
        if(setup.mp_map >= mp_maps->entries.size())
            return std::nullopt;
        return static_cast<i32>(std::min(mp_maps->entries[setup.mp_map], mp_maps->table));
    };
    /* A custom map by its own name, not the list's unknown level; its
     * picture the unknown map's */
    data.bind_index(input_t::mp_set_textbox_map_name, [&setup, mp_maps]() -> std::optional<i32> {
        if(setup.mp_map >= mp_maps->entries.size())
            return std::nullopt;
        return static_cast<i32>(mp_maps->entries[setup.mp_map]);
    });
    data.bind_index_text(input_t::mp_set_textbox_map_name, [mp_maps](i32 index) {
        return index >= mp_maps->table ? utf8::utf8to16(utf8::replace_invalid(
                                             map_ref_t::parse(mp_maps->map_name(static_cast<u16>(index))).title()))
                                       : std::u16string{};
    });
    data.bind_index(input_t::mp_set_bitmap_for_map, chosen_map);
    /* No countdown to start: its label stays hidden */
    data.bind_text("autostart_label", [](std::u16string_view) { return std::u16string{}; });
    /* The pregame's players: one row a joined controller, with its profile;
     * teams only in a team game */
    auto const joined = [&lobby](u16 row) -> std::optional<u32> {
        auto const seats = lobby.seated_controllers();
        return row < seats.size() ? std::optional<u32>(seats[row]) : std::nullopt;
    };
    auto const game_text   = std::make_shared<std::vector<std::u16string>>();
    auto const player_rows = [&e, &setup, &profiles, &lobby, joined, game_text, pick] {
        return UIDataSource::list_t{
            .count = [&e, &lobby] {
                return static_cast<u16>(std::max({lobby.seated_controllers().size(), remote_players(e).size(), size_t(1)}));
            },
            .get   = [] { return u16(0); },
            .set   = [](u16) {},
            .text  = [&e, &setup, &profiles, &lobby, joined, game_text, pick](std::string_view widget, u16 row) -> std::u16string {
                if(widget == "remote_machine_name")
                {
                    auto const others = remote_players(e);
                    row += static_cast<u16>(pick->top(remote_names(e), xbox_machines));
                    /* As much as fits beside the controller */
                    return row < others.size() ? utf8::utf8to16(utf8::replace_invalid(others[row])).substr(0, 13)
                                               : std::u16string();
                }
                auto const seat = joined(row).value_or(0);
                if(widget == "local_player_name")
                    return profiles.at(lobby.profile_of(seat)).name;
                if(widget == "team_spinner")
                {
                    if(setup.game_type != t::ctf)
                        return u" ";
                    if(game_text->empty())
                        *game_text = strings_of(e, "ui\\multiplayer_game_text");
                    auto const at = static_cast<size_t>(pregame_text::red_team + (lobby.team[seat] & 1));
                    return at < game_text->size() ? (*game_text)[at] : std::u16string{};
                }
                return {};
            },
            /* controller_graphic: 0 is the empty port */
            .image = [](u16) { return u16(1); },
            /* The console is there, not being looked for */
            .picture = [](std::string_view widget, u16) {
                return widget == "xbox_graphic" ? std::optional<i32>(1) : std::nullopt;
            },
            /* System link's other machines, shown as a player each */
            .has = [&e, &lobby](std::string_view widget, u16 row) {
                if(widget == "remote_machine_status")
                    return row < remote_players(e).size();
                if(widget == "controller_graphic")
                    return row == 0;
                return row < std::max<size_t>(lobby.seated_controllers().size(), 1);
            },
        };
    };
    data.bind_list(input_t::splitscreen_pregame_status_update, player_rows());
    /* System link shows this machine's players the same way */
    data.bind_list(input_t::network_pregame_status_update, player_rows());
    /* Each quadrant names the profile its controller picked */
    data.bind_seat_text("qtr_screen_profile_selected_name", [&lobby, &profiles](std::u16string_view, u32 seat) {
        return profiles.at(lobby.profile_of(seat)).name;
    });
    data.bind_seat_text("local_player_name", [&lobby, &profiles](std::u16string_view, u32 seat) {
        return profiles.at(lobby.profile_of(seat)).name;
    });
}
