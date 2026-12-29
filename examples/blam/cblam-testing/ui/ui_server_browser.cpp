#include "ui/ui_server_browser.h"
#include "data.h"

#include "game_events.h"
#include "loading/map_names.h"
#include "network/network_events.h"
#include "selected_version.h"
#include "ui/ui_data.h"
#include "ui/ui_game_setup.h"

#include <coffee/core/CDebug>
#include <coffee/core/task_queue/task.h>
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>

#if defined(__EMSCRIPTEN__)
#include <cstring>
#include <emscripten/fetch.h>
#endif
#if defined(FEATURE_ENABLE_Net)
#include <coffee/net/net_resource.h>
#endif

namespace {

using Coffee::Logging::cDebug;
using Coffee::Logging::cWarning;
using libc_types::u16;
using libc_types::u32;

struct server_t
{
    std::string id;
    std::string name; /*!< What the host calls it; the id when it doesn't say */
    std::string key;  /*!< Ed25519 public key, base64 */
    std::string map;
    std::string game_type; /*!< GameSetup::game_type_t's name; empty from older servers, as what follows */
    std::string score_type;
    u32         score_limit{0};
    bool        teams{false};
    u32         players{0};
    u32         players_max{0};
    bool        locked{false};
    bool        relayed{false}; /*!< Only reached through the gateway */
    u32         protocol{0};    /*!< Its network protocol; 0 from servers older than the field */

    bool incompatible() const
    {
        return protocol != 0 && protocol != net_messages::protocol_version;
    }
};

struct server_list_t
{
    std::vector<server_t> servers;
    std::string           announcement; /*!< The gateway's word to everyone */
};

std::u16string to_u16(std::string_view text)
{
    std::u16string out;
    utf8::unchecked::utf8to16(text.begin(), text.end(), std::back_inserter(out));
    return out;
}

/* The gateway's websocket address, as the HTTP one its list is served on */
std::optional<std::string> list_url(std::string const& gateway)
{
    for(auto [from, to] : {std::pair{"wss://", "https://"}, std::pair{"ws://", "http://"}})
        if(gateway.starts_with(from))
            return to + gateway.substr(std::string_view(from).size()) + "/server-list";
    if(gateway.starts_with("http://") || gateway.starts_with("https://"))
        return gateway + "/server-list";
    return std::nullopt;
}

/* A game type's place in the game's own lists: game_type_grafix, the names
 * in ui\multiplayer_game_text and the short ones of the PC join screen */
struct type_place_t
{
    std::string_view type;
    u16              picture, text, short_text;
};
constexpr std::array<type_place_t, 5> type_places = {{
    {"ctf", 0, 3, 1},
    {"koth", 1, 6, 4},
    {"slayer", 2, 4, 2},
    {"oddball", 3, 5, 3},
    {"race", 4, 7, 5},
}};

type_place_t const* place_of(std::string_view type)
{
    auto const at = std::find_if(
        type_places.begin(), type_places.end(), [type](type_place_t const& place) { return place.type == type; });
    return at != type_places.end() ? &*at : nullptr;
}

std::u16string string_at(std::vector<std::u16string> const& strings, size_t at)
{
    return at < strings.size() ? strings[at] : std::u16string();
}

/* Servers write their own metadata: a field of another type reads as missing */
template<typename T>
T field(nlohmann::json const& from, char const* name, T missing)
{
    auto const it = from.find(name);
    if(it == from.end())
        return missing;
    if constexpr(std::is_same_v<T, std::string>)
        return it->is_string() ? it->template get<T>() : missing;
    else if constexpr(std::is_same_v<T, bool>)
        return it->is_boolean() ? it->template get<T>() : missing;
    else
        return it->is_number_unsigned() ? it->template get<T>() : missing;
}

server_list_t parse(std::string_view body)
{
    server_list_t out;
    auto const json = nlohmann::json::parse(body, nullptr, false);
    if(!json.is_object() || !json.contains("servers") || !json["servers"].is_array())
        return out;
    out.announcement = field(json, "announcement", std::string());
    for(auto const& entry : json["servers"])
    {
        if(!entry.is_object())
            continue;
        server_t server{
            .id     = field(entry, "name", std::string()),
            .key    = field(entry, "key", std::string()),
            .locked = field(entry, "private", false),
        };
        if(server.id.empty())
            continue;
        if(auto meta = entry.find("metadata"); meta != entry.end() && meta->is_object())
        {
            /* Older servers don't say */
            if(auto const version = field(*meta, "game_version", std::string());
               !version.empty() && version != halo_version_name)
                continue;
            server.name        = field(*meta, "server_name", std::string());
            server.map         = field(*meta, "map", std::string());
            server.game_type   = field(*meta, "game_type", std::string());
            server.score_type  = field(*meta, "score_type", std::string());
            server.score_limit = field(*meta, "score_limit", 0u);
            server.teams       = field(*meta, "teams", false);
            server.relayed     = field(*meta, "relayed", false);
            server.players     = field(*meta, "player_count", 0u);
            server.players_max = field(*meta, "player_count_max", 0u);
            server.protocol    = field(*meta, "protocol", 0u);
        }
        out.servers.push_back(std::move(server));
    }
    return out;
}

} // namespace

/* The PC join screen's list, from the gateway's /server-list */
struct ServerBrowser : compo::SubsystemBase
{
    using type = ServerBrowser;

    std::string           gateway;
    std::vector<server_t> servers;
    std::u16string announcement; /*!< The gateway's, scrolled where too wide */
    u16                   selected{0};
    bool                  fetching{false};
    std::chrono::steady_clock::time_point fetched{};
    std::vector<std::u16string> short_types, game_text, map_names, search_text; /*!< ui.map's */

    std::u16string short_type(std::string_view type) const
    {
        if(auto const* place = place_of(type); place && place->short_text < short_types.size())
            return short_types[place->short_text];
        std::string out(type);
        if(!out.empty())
            out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
        return to_u16(out);
    }

    /* A text box of the Xbox list and the panel beside it; a blank keeps
     * the tag's own text away */
    std::u16string system_link_text(std::string_view widget, u16 row) const
    {
        if(row >= servers.size())
            return widget == "looking_for_servers_text" ? string_at(search_text, 1) : u" ";
        auto const& server = servers[row];
        if(widget.starts_with("server_list_item"))
            return (server.locked ? std::u16string(1, UIDataSource::padlock_char) : std::u16string()) +
                   (server.incompatible() ? u"(other version) " : u"") +
                   to_u16(server.name.empty() ? server.id : server.name);
        if(widget == "mp_game_description_labels")
            return {};
        if(widget == "var_game_status" && server.incompatible())
            return u"Other game version";
        if(widget == "var_game_status")
            return string_at(game_text, server.players < server.players_max ? 20 : 19); /* Accepting players, closed */
        if(widget == "var_number_of_players")
            return to_u16(fmt::format("{}/{}", server.players, server.players_max));
        if(widget == "var_map")
        {
            auto const at = multiplayer_map_index(server.map);
            return at ? string_at(map_names, *at) : to_u16(server.map.empty() ? " " : map_ref_t::parse(server.map).title());
        }
        if(server.game_type.empty())
            return u" ";
        if(widget == "var_game_rules")
        {
            auto const* place = place_of(server.game_type);
            return place ? string_at(game_text, place->text) : short_type(server.game_type);
        }
        if(widget == "var_mode")
            return string_at(game_text, server.teams ? 12 : 13);
        constexpr std::array<std::string_view, 4> units = {"captures", "minutes", "frags", "laps"};
        auto const unit = static_cast<size_t>(std::find(units.begin(), units.end(), server.score_type) - units.begin());
        if(widget == "var_score_limit" && unit < units.size())
            return to_u16(std::to_string(server.score_limit));
        if(widget == "var_score_limit_type" && unit < units.size())
            return string_at(game_text, 22 + unit);
        return u" ";
    }

    /* The panel's pictures; each has one for what isn't known */
    std::optional<libc_types::i32> system_link_picture(std::string_view widget, u16 row) const
    {
        auto const* server = row < servers.size() ? &servers[row] : nullptr;
        if(widget == "mp_map_graphic")
            return server ? multiplayer_map_index(server->map).value_or(13) : 13;
        if(widget == "game_type_graphic")
        {
            auto const* place = server ? place_of(server->game_type) : nullptr;
            return place ? place->picture : 5;
        }
        return std::nullopt;
    }

#if defined(FEATURE_ENABLE_Net)
    rq::runtime_queue*                                  worker{};
    std::function<void(std::shared_ptr<server_list_t>)> on_fetched;
#endif

    void refresh()
    {
#if defined(FEATURE_ENABLE_Net)
        auto url = list_url(gateway);
        if(!url || fetching || !worker)
            return;
        fetching = true;
        fetched  = std::chrono::steady_clock::now();
        [[maybe_unused]] auto queued = rq::runtime_queue::QueueImmediate(
            worker, rq::detail::duration(), [url = *url, done = on_fetched] {
                auto found = std::make_shared<server_list_t>();
#if defined(__EMSCRIPTEN__)
                /* net::Resource's browser fetch is asynchronous and never
                 * fills its response; this runs on a worker, so wait here */
                emscripten_fetch_attr_t attrs;
                emscripten_fetch_attr_init(&attrs);
                std::strcpy(attrs.requestMethod, "GET");
                attrs.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY | EMSCRIPTEN_FETCH_SYNCHRONOUS;
                if(auto* fetch = emscripten_fetch(&attrs, url.c_str()); fetch && fetch->status == 200)
                {
                    *found = parse(std::string_view(fetch->data, fetch->numBytes));
                    emscripten_fetch_close(fetch);
                } else
                {
                    cWarning("Server list: no answer from {} ({})", url, fetch ? fetch->status : 0);
                    if(fetch)
                        emscripten_fetch_close(fetch);
                }
#else
                net::Resource list(net::create_curl_context(), net::MkUrl(url));
                if(auto error = list.fetch(); !error.has_value() && list.data().has_value())
                {
                    auto const data = list.data().value();
                    *found          = parse(std::string_view(reinterpret_cast<char const*>(data.view.data()), data.view.size()));
                } else
                    cWarning("Server list: no answer from {}", url);
#endif
                done(std::move(found));
            });
#endif
    }

    /* Joined through the gateway, pinned to the key it listed; asks for the
     * password a server wants */
    ui_result_t join(compo::EntityContainer& e, u16 row, std::u16string_view password)
    {
        if(row >= servers.size())
            return ui_result_t::failed;
        auto const& server = servers[row];
        /* The server would refuse it once connected */
        if(server.incompatible())
        {
            e.subsystem_cast<GameSetup>().leave(fmt::format(
                "This server runs another version of the game (network protocol {}, yours {}).", server.protocol,
                net_messages::protocol_version));
            return ui_result_t::failed;
        }
        if(server.locked && password.empty())
            return ui_result_t::password;
        std::string remote = gateway + "#" + server.id;
        if(!server.key.empty())
            remote += ";auth=ed25519:" + server.key;
        GameEvent          ev{GameEvent::ServerConnect};
        ServerConnectEvent connect{
            .type     = ServerConnectEvent::Server,
            .remote   = std::move(remote),
            .password = utf8::utf16to8(password),
        };
        connect.relay_only = e.subsystem_cast<NetworkConfig>().relay_only;
        e.subsystem_cast<GameEventBus>().inject(ev, &connect);
        return ui_result_t::ok;
    }
};

void alloc_server_browser(compo::EntityContainer& e, std::string gateway, rq::runtime_queue* queue)
{
    using func_t  = blam::ui_element::function_t;
    using input_t = blam::ui_element::data_function_t;

    auto& browser   = e.register_subsystem_inplace<ServerBrowser>();
    browser.gateway = std::move(gateway);
    while(browser.gateway.ends_with('/'))
        browser.gateway.pop_back();
#if defined(FEATURE_ENABLE_Net)
    if(!browser.gateway.empty())
    {
        browser.worker     = queue;
        browser.on_fetched = rq::runtime_queue::BindToQueue(
            std::function<void(std::shared_ptr<server_list_t>)>(
                [&browser](std::shared_ptr<server_list_t> found) {
                    browser.fetching = false;
                    /* The same server stays selected, e.g. while its password is typed */
                    auto const id    = browser.selected < browser.servers.size() ? browser.servers[browser.selected].id
                                                                                 : std::string();
                    browser.servers  = std::move(found->servers);
                    browser.announcement = to_u16(found->announcement);
                    auto const at    = std::find_if(
                        browser.servers.begin(), browser.servers.end(), [&id](server_t const& s) { return s.id == id; });
                    browser.selected = at != browser.servers.end() ? static_cast<u16>(at - browser.servers.begin()) : 0;
                    cDebug("Server list: {} servers", browser.servers.size());
                }));
    }
#endif

    auto& data = e.subsystem_cast<UIDataSource>();
    data.on_function(func_t::gamespy_screen_init, [&e, &browser](UIFunctionCall const&) {
        browser.short_types = ui_strings(
            e, "ui\\shell\\main_menu\\multiplayer_type_select\\join_game\\filters\\var_filter_gametype");
        browser.refresh();
        return ui_result_t::ok;
    });
    data.on_function(func_t::gamespy_screen_dispose, [](UIFunctionCall const&) { return ui_result_t::ok; });
    /* Sorting by a column isn't done; the gateway's order stands */
    data.on_function(func_t::gamespy_select_header, [](UIFunctionCall const&) { return ui_result_t::ok; });
    data.on_function(func_t::gamespy_select_item, [&e, &browser](UIFunctionCall const& call) {
        return browser.join(e, call.selected.value_or(browser.selected), call.text);
    });
    /* The button bar's buttons by their string: 0 update, 1 refresh, 3 filters, 4 join */
    data.on_function(func_t::gamespy_select_button, [&e, &browser](UIFunctionCall const& call) {
        if(!call.text.empty())
            return browser.join(e, browser.selected, call.text);
        switch(call.widget ? call.widget->text_box.string_list_index : -1)
        {
        case 1:
            browser.refresh();
            return ui_result_t::ok;
        case 4:
            return browser.join(e, browser.selected, {});
        default:
            return ui_result_t::ok;
        }
    });

    /* Xbox's system link screen. A joins; with no servers it creates a game,
     * as Y always does */
    data.on_function(func_t::initialize_net_game_server_list, [&e, &browser](UIFunctionCall const&) {
        browser.game_text   = ui_strings(e, "ui\\multiplayer_game_text");
        browser.map_names   = ui_strings(e, "ui\\shell\\main_menu\\mp_map_list");
        browser.search_text = ui_strings(
            e, "ui\\shell\\main_menu\\multiplayer_type_select\\connected\\server_list\\looking_for_servers_message");
        browser.refresh();
        return ui_result_t::ok;
    });
    data.on_function(func_t::dispose_net_game_server_list, [](UIFunctionCall const&) { return ui_result_t::ok; });
    data.on_function(func_t::start_network_game_server, [](UIFunctionCall const&) { return ui_result_t::ok; });
    data.on_function(func_t::net_game_join_from_server_list, [&e, &browser](UIFunctionCall const& call) {
        return browser.join(e, browser.selected, call.text);
    });
    data.on_function(func_t::start_server_if_none_advertised, [&browser](UIFunctionCall const&) {
        return browser.servers.empty() ? ui_result_t::ok : ui_result_t::failed;
    });
    data.bind_list(
        input_t::server_list_update,
        UIDataSource::list_t{
            .count =
                [&browser] {
                    /* It has no button to refresh with, so it does while shown */
                    if(std::chrono::steady_clock::now() - browser.fetched > std::chrono::seconds(10))
                        browser.refresh();
                    return static_cast<u16>(std::min<size_t>(browser.servers.size(), 0xffff));
                },
            .get  = [&browser] { return browser.selected; },
            .set  = [&browser](u16 row) { browser.selected = row; },
            .text = [&browser](std::string_view widget, u16 row) { return browser.system_link_text(widget, row); },
            .picture = [&browser](std::string_view widget, u16 row) { return browser.system_link_picture(widget, row); },
        });

    data.bind_list(
        input_t::gamespy_screen_update,
        UIDataSource::list_t{
            .count = [&browser] { return static_cast<u16>(std::min<size_t>(browser.servers.size(), 0xffff)); },
            .get   = [&browser] { return browser.selected; },
            .set   = [&browser](u16 row) { browser.selected = row; },
            .text  = [&browser](std::string_view widget, u16 row) -> std::u16string {
                if(row >= browser.servers.size())
                    return {};
                auto const& server = browser.servers[row];
                if(widget == "server_item_server_name")
                    return (server.incompatible() ? u"(other version) " : u"") +
                           to_u16(server.name.empty() ? server.id : server.name);
                if(widget == "server_item_map")
                    return to_u16(map_ref_t::parse(server.map).title());
                if(widget == "server_item_type")
                    return browser.short_type(server.game_type);
                if(widget == "server_item_players")
                    return to_u16(fmt::format("{}/{}", server.players, server.players_max));
                return {};
            },
            /* The icons are blank, blue, green and red */
            .picture = [&browser](std::string_view widget, u16 row) -> std::optional<libc_types::i32> {
                if(widget == "sort_header_locked" || widget == "sort_header_dedicated")
                    return 1;
                if(widget == "sort_header_classic" || widget == "server_item_classic")
                    return UIDataSource::no_picture;
                if(row >= browser.servers.size())
                    return std::nullopt;
                if(widget == "server_item_locked")
                    return browser.servers[row].locked ? UIDataSource::padlock : UIDataSource::no_picture;
                if(widget == "server_item_dedicated")
                    return browser.servers[row].relayed ? 1 : UIDataSource::no_picture;
                return std::nullopt;
            },
        });
    /* Its filters and error sub-screens, which nothing here opens yet */
    data.bind_shown("filters_screen", [] { return false; });
    data.bind_shown("gamespy_error_fullscreen", [] { return false; });
    /* Internet mode only, unsorted */
    data.bind_shown("header_lan", [] { return false; });
    data.bind_shown("header_sort_arrows", [] { return false; });
    /* The first line under the list scrolls the gateway's announcement */
    for(auto const* label : {"ticker_player_info_label", "ticker_rules_info_label"})
        data.bind_text(label, [](std::u16string_view) { return std::u16string(); });
    data.bind_marquee("ticker_player_info");
    data.bind_text("ticker_player_info", [&browser](std::u16string_view) { return browser.announcement; });
    data.bind_text("ticker_rules_info", [](std::u16string_view) { return std::u16string(); });
    /* Xbox: the pregame's message field over the list's title */
    data.bind_overlay("server_list_screen", [&browser]() -> std::vector<UIDataSource::canvas_t::element_t> {
        if(browser.announcement.empty())
            return {};
        return {
            {.box    = {64, 6, 512, 31},
             .bitmap = "ui\\shell\\main_menu\\multiplayer_type_select\\connected\\pregame\\pregame_message_field"},
            {.box = {76, 10, 488, 24}, .text = browser.announcement, .bright = true, .marquee = true},
        };
    });
    data.bind_text("server_count_label", [&browser](std::u16string_view) {
        return to_u16(fmt::format("{}", browser.servers.size()));
    });
}
