#include "ui/ui_server_browser.h"
#include "data.h"

#include "game_events.h"
#include "ui/ui_data.h"
#include "ui/ui_game_setup.h"

#include <coffee/core/CDebug>
#include <coffee/core/task_queue/task.h>
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>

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
    std::string key; /*!< Ed25519 public key, base64 */
    std::string map;
    std::string game_type; /*!< GameSetup::game_type_t's name; empty from older servers */
    u32         players{0};
    u32         players_max{0};
    bool        locked{false};
    bool        relayed{false}; /*!< Only reached through the gateway */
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

std::vector<server_t> parse(std::string_view body)
{
    std::vector<server_t> out;
    auto const json = nlohmann::json::parse(body, nullptr, false);
    if(!json.is_object() || !json.contains("servers") || !json["servers"].is_array())
        return out;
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
            server.map         = field(*meta, "map", std::string());
            server.game_type   = field(*meta, "game_type", std::string());
            server.relayed     = field(*meta, "relayed", false);
            server.players     = field(*meta, "player_count", 0u);
            server.players_max = field(*meta, "player_count_max", 0u);
        }
        out.push_back(std::move(server));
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
    u16                   selected{0};
    bool                  fetching{false};
    /* The screen's own short names: ANY, CTF, SLAYER, ODDBALL, KING, RACE */
    std::vector<std::u16string> type_names;

    std::u16string short_type(std::string_view type) const
    {
        constexpr std::array<std::string_view, 6> order = {"", "ctf", "slayer", "oddball", "koth", "race"};
        auto const at = static_cast<size_t>(std::find(order.begin(), order.end(), type) - order.begin());
        if(at > 0 && at < std::min(order.size(), type_names.size()))
            return type_names[at];
        std::string out(type);
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::toupper(c); });
        return to_u16(out);
    }

#if defined(FEATURE_ENABLE_Net)
    rq::runtime_queue*                                         worker{};
    std::function<void(std::shared_ptr<std::vector<server_t>>)> on_fetched;
#endif

    void refresh()
    {
#if defined(FEATURE_ENABLE_Net)
        auto url = list_url(gateway);
        if(!url || fetching || !worker)
            return;
        fetching = true;
        [[maybe_unused]] auto queued = rq::runtime_queue::QueueImmediate(
            worker, rq::detail::duration(), [url = *url, done = on_fetched] {
                auto found = std::make_shared<std::vector<server_t>>();
                net::Resource list(net::create_curl_context(), net::MkUrl(url));
                if(auto error = list.fetch(); !error.has_value() && list.data().has_value())
                {
                    auto const data = list.data().value();
                    *found          = parse(std::string_view(reinterpret_cast<char const*>(data.view.data()), data.view.size()));
                } else
                    cWarning("Server list: no answer from {}", url);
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

void alloc_server_browser(compo::EntityContainer& e, std::string gateway)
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
        browser.worker     = rq::runtime_queue::CreateNewThreadQueue("Server list").value();
        browser.on_fetched = rq::runtime_queue::BindToQueue(
            std::function<void(std::shared_ptr<std::vector<server_t>>)>(
                [&browser](std::shared_ptr<std::vector<server_t>> found) {
                    browser.fetching = false;
                    /* The same server stays selected, e.g. while its password is typed */
                    auto const id    = browser.selected < browser.servers.size() ? browser.servers[browser.selected].id
                                                                                 : std::string();
                    browser.servers  = std::move(*found);
                    auto const at    = std::find_if(
                        browser.servers.begin(), browser.servers.end(), [&id](server_t const& s) { return s.id == id; });
                    browser.selected = at != browser.servers.end() ? static_cast<u16>(at - browser.servers.begin()) : 0;
                    cDebug("Server list: {} servers", browser.servers.size());
                }));
    }
#endif

    auto& data = e.subsystem_cast<UIDataSource>();
    data.on_function(func_t::gamespy_screen_init, [&e, &browser](UIFunctionCall const&) {
        browser.type_names = ui_strings(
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
                    return to_u16(server.id);
                if(widget == "server_item_map")
                    return to_u16(server.map);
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
    data.bind_text("server_count_label", [&browser](std::u16string_view) {
        return to_u16(fmt::format("{}", browser.servers.size()));
    });
}
