#pragma once

#include "caching/bitmap_cache.h"
#include "loading/blam_files.h"
#include "coffee/comp_app/services.h"
#include "components.h"
#include "debug_ui/debug_windows.h"
#include "data.h"
#include "game/game_mode.h"
#include "network/networking.h"
#include "selected_version.h"
#if defined(BLAM_DIMETER) || defined(BLAM_ELEGY)
#include "world/map_lifecycle.h"
#endif

#include <coffee/core/debug/formatting.h>
#include <coffee/core/files/cfiles.h>
#include <coffee/comp_app/fps_counter.h>
#include <coffee/comp_app/performance_monitor.h>
#include <coffee/imgui/imgui_binding.h>
#include <imgui.h>
#include <magic_enum/magic_enum.hpp>
#include <peripherals/stl/type_list.h>
#include <url/url.h>

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <memory>

#if defined(FEATURE_ENABLE_DiscordLatte)
#include <discord/discord_system.h>
#endif

using platform::url::Url;
using type_safety::empty_list_t;
using type_safety::type_list_t;

using Coffee::cDebug;

using BlamMapBrowserManifest = compo::SubsystemManifest<
    type_list_t<PlayerInfo, NetworkInfo, PlayerCamera>,
    type_list_t<
        BitmapCache<halo_version>,
        const BlamFiles<halo_version>,
        GameEventBus,
        GameState,
        NetworkState,
        PlayerRoster,
#if defined(FEATURE_ENABLE_DiscordLatte)
        discord::Subsystem,
#endif
        comp_app::PerformanceMonitor,
        comp_app::FrameCounter
        >,
    type_list_t<comp_app::ControllerInput, comp_app::FilePicker>>;

struct BlamMapBrowser
    : compo::RestrictedSubsystem<BlamMapBrowser, BlamMapBrowserManifest>
{
    using type  = BlamMapBrowser;
    using Proxy = compo::proxy_of<BlamMapBrowserManifest>;

    BlamMapBrowser(std::function<void(Url const&)>&& map_selected)
        : m_map_selected(std::move(map_selected))
    {
        priority       = 2048;
        remote_address = "0.0.0.0:16420";
        remote_address.resize(64);
        entity_filter.resize(64);
        m_spawn_filter.resize(64);
    }

    bool main_thread_only() const override
    {
        return true;
    }

    std::string entity_filter;

    /* Per-layer animation picker. Layers play out of the object's own graph;
     * how one composes with those under it is the animation's own anim_type,
     * so the type is shown rather than chosen. */
    static void animation_controls(
        AnimationPlayback& anim, blam::map_ptr const& magic)
    {
        ImGui::Separator();
        ImGui::Text("Animation");

        blam::antr::header const* graph = nullptr;
        for(auto const& layer : anim.layers)
            if(layer.graph)
            {
                graph = layer.graph;
                break;
            }
        if(!graph)
        {
            ImGui::TextUnformatted("no animation graph");
            return;
        }

        auto anims_opt = graph->animations.data(magic);
        if(!anims_opt.has_value())
        {
            ImGui::TextUnformatted("animation graph is empty");
            return;
        }
        auto      anims = anims_opt.value();
        u32 const count = static_cast<u32>(anims.size());

        for(u32 slot = 0; slot < AnimationPlayback::max_layers; slot++)
        {
            AnimationLayer& layer = anim.layers[slot];
            ImGui::PushID(static_cast<int>(slot));

            char preview[96];
            if(layer.graph && layer.animation < count)
            {
                auto nm = anims[layer.animation].name.str();
                snprintf(
                    preview,
                    sizeof(preview),
                    "%u: %.*s",
                    layer.animation,
                    static_cast<int>(nm.size()),
                    nm.data());
            } else
                snprintf(preview, sizeof(preview), "(none)");

            char slot_label[24];
            snprintf(slot_label, sizeof(slot_label), "Layer %u", slot);
            if(ImGui::BeginCombo(slot_label, preview))
            {
                if(ImGui::Selectable("(none)", layer.graph == nullptr))
                    anim.stop(slot);
                for(u32 i = 0; i < count; i++)
                {
                    auto nm = anims[i].name.str();
                    char item[112];
                    snprintf(
                        item,
                        sizeof(item),
                        "%u: %.*s##a%u",
                        i,
                        static_cast<int>(nm.size()),
                        nm.data(),
                        i);
                    bool current = layer.graph && layer.animation == i;
                    if(ImGui::Selectable(item, current))
                        anim.play(slot, graph, i, layer.loop, layer.weight);
                }
                ImGui::EndCombo();
            }

            if(layer.graph && layer.animation < count)
            {
                ImGui::SliderFloat("weight", &layer.weight, 0.f, 1.f);
                ImGui::SliderFloat("rate", &layer.rate, 0.f, 4.f);
                ImGui::Checkbox("loop", &layer.loop);
                ImGui::SameLine();
                ImGui::Checkbox("paused", &layer.paused);
                ImGui::SameLine();
                if(ImGui::SmallButton("restart"))
                {
                    layer.time     = 0.f;
                    layer.finished = false;
                }
                auto const& clip = anims[layer.animation];
                auto        type = magic_enum::enum_name(clip.type);
                ImGui::Text(
                    "t=%.2fs  %d frames  %.*s%s",
                    static_cast<double>(layer.time),
                    static_cast<int>(clip.frame_count),
                    static_cast<int>(type.size()),
                    type.data(),
                    layer.finished ? "  (finished)" : "");
            }
            ImGui::PopID();
        }

        if(anim.bone_base >= 0)
            ImGui::Text("bone_base %d", anim.bone_base);
        else
            ImGui::TextUnformatted(
                anim.bone_base == -2 ? "not posed: out of bone budget"
                                     : "not posed this frame");
    }

    /* Top-right, for comparing devices side by side. On the foreground draw
     * list, so no debug window can cover it. */
    static void net_overlay(
        std::vector<std::string>& stat_list,
        NetworkState const& net,
        PlayerRoster& roster)
    {
        auto now = net.server_now();
        if(!now)
            return;

        using namespace std::chrono;
        auto const ms = duration_cast<milliseconds>(now->time_since_epoch()).count();

        if(net.clock_authority)
            stat_list.push_back("Server");
        else
            stat_list.push_back(fmt::format(
                "Client {}, Player {}",
                magic_enum::enum_name(net.client_state),
                net.remote_player_idx.value_or(0xFFFF)));
        if(net.remote_address)
            stat_list.push_back(fmt::format("remote {}", *net.remote_address));
        stat_list.push_back(fmt::format(
            "{} players",
            roster.player_count()));
        stat_list.push_back(
            fmt::format("Server time {}.{:03} s", ms / 1000, ms % 1000));
        if(auto const& sim = net.simulation; sim.active())
            stat_list.push_back(fmt::format(
                "Sim +{} ms, {:.1f} jitter, {:.1f}% loss",
                sim.lag_ms,
                sim.jitter_ms,
                sim.loss_pct));
        if(!net.clock_authority)
        {
            stat_list.push_back(fmt::format(
                "RTT {:.2f} ms (best {:.2f})",
                net.server_clock_rtt_last.count() / 1000.0,
                net.server_clock_rtt.count() / 1000.0));
            if(net.route)
                stat_list.push_back(fmt::format("Route: {}", *net.route));
            if(net.relay_legs)
                stat_list.push_back(*net.relay_legs);
            stat_list.push_back(fmt::format(
                "Offset {:+.3f} ms",
                duration_cast<microseconds>(*net.server_clock_offset).count() /
                    1000.0));
        }
    }

    static void simulation_controls(NetworkState& net)
    {
        if(net.clock_authority)
            ImGui::Checkbox("Clients may use the free camera", &net.allow_freecam);
        if(!ImGui::CollapsingHeader("Network simulation"))
            return;
        auto& sim = net.simulation;
        int   lag = static_cast<int>(sim.lag_ms);
        if(ImGui::SliderInt("Added RTT (ms)", &lag, 0, 500))
            sim.lag_ms = static_cast<u32>(lag);
        ImGui::SliderFloat("Jitter (ms)", &sim.jitter_ms, 0.f, 50.f, "%.1f");
        ImGui::SliderFloat("Loss (%)", &sim.loss_pct, 0.f, 20.f, "%.1f");
        if(ImGui::Button("Reset"))
            sim = {};
    }

    /* blam::to_string is in memory order, which reads backwards on LE */
    static std::string class_name(blam::tag_class_t cls)
    {
        auto const  v = static_cast<u32>(cls);
        std::string out;
        for(auto shift : {24, 16, 8, 0})
            if(char c = static_cast<char>((v >> shift) & 0xFF))
                out.push_back(c);
        return out;
    }

    /* obje tags of the loaded map; the pointer alone could repeat across
     * loads, so the load generation goes into the key too */
    void refresh_spawnables(BlamFiles<halo_version> const& files)
    {
        if(files.container.tags == m_spawnables_of &&
           files.load_generation == m_spawnables_generation)
            return;
        m_spawnables_of         = files.container.tags;
        m_spawnables_generation = files.load_generation;
        m_spawnables.clear();
        m_spawn_classes.clear();
        m_spawn_choice = nullptr;

        blam::tag_index_view<halo_version> index(files.container);
        for(auto const& tag : index)
        {
            if(!tag.valid() || !tag.matches(blam::tag_class_t::obje))
                continue;
            m_spawnables.push_back({&tag, std::string(index.name_of(tag))});
            if(std::find(
                   m_spawn_classes.begin(),
                   m_spawn_classes.end(),
                   tag.tag_class()) == m_spawn_classes.end())
                m_spawn_classes.push_back(tag.tag_class());
        }
        std::sort(
            m_spawnables.begin(),
            m_spawnables.end(),
            [](Spawnable const& a, Spawnable const& b) {
                return a.name < b.name;
            });
        std::sort(
            m_spawn_classes.begin(),
            m_spawn_classes.end(),
            [](blam::tag_class_t a, blam::tag_class_t b) {
                return class_name(a) < class_name(b);
            });
    }

    /* Server and offline spawn directly (a server replicates). A client asks
     * the server: Networking puts up an impostor, and the server's answer
     * replaces or removes it. */
    void spawn_tab(Proxy& e)
    {
        using blam::tag_class_t;

        BlamFiles<halo_version> const* files;
        NetworkState*                  net;
        e.subsystem(files);
        e.subsystem(net);

        refresh_spawnables(*files);
        if(m_spawnables.empty())
        {
            ImGui::TextUnformatted("No map loaded");
            return;
        }

        bool const client = !net->clock_authority &&
                            net->client_state != NetworkState::ClientState::None;

        auto const kind = m_spawn_class == tag_class_t::none
                              ? std::string("All")
                              : class_name(m_spawn_class);
        if(ImGui::BeginCombo("Kind", kind.c_str()))
        {
            if(ImGui::Selectable("All", m_spawn_class == tag_class_t::none))
                m_spawn_class = tag_class_t::none;
            for(auto cls : m_spawn_classes)
                if(ImGui::Selectable(
                       class_name(cls).c_str(), m_spawn_class == cls))
                    m_spawn_class = cls;
            ImGui::EndCombo();
        }
        if(m_spawn_choice && m_spawn_class != tag_class_t::none &&
           !m_spawn_choice->tag->matches(m_spawn_class))
            m_spawn_choice = nullptr;

        ImGui::InputText(
            "Filter", m_spawn_filter.data(), m_spawn_filter.size());
        std::string_view filter(m_spawn_filter.c_str());

        auto label_of = [](Spawnable const& item) {
            return fmt::format(
                "{} [{}]", item.name, class_name(item.tag->tag_class()));
        };
        auto const preview =
            m_spawn_choice ? label_of(*m_spawn_choice) : std::string("(select)");
        if(ImGui::BeginCombo("Object", preview.c_str()))
        {
            for(auto const& item : m_spawnables)
            {
                if(m_spawn_class != tag_class_t::none &&
                   !item.tag->matches(m_spawn_class))
                    continue;
                if(!filter.empty() &&
                   item.name.find(filter) == std::string::npos)
                    continue;
                ImGui::PushID(item.tag);
                if(ImGui::Selectable(
                       label_of(item).c_str(), m_spawn_choice == &item))
                    m_spawn_choice = &item;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }

        ImGui::Separator();
        PlayerCamera const* eye = nullptr;
        for(auto player : e.select<PlayerCamera, PlayerInfo>())
        {
            auto [cam, info] = player.components();
            if(info.seat_idx == 0)
            {
                eye = &cam;
                break;
            }
        }
        f32 heading = 0.f;
        ImGui::Checkbox("In front of camera", &m_spawn_at_camera);
        if(m_spawn_at_camera && eye)
        {
            ImGui::SliderFloat(
                "Distance", &m_spawn_distance, 0.5f, 20.f, "%.1f");
            Vecf3 const forward = glm::transpose(Matf3(eye->rotation)) *
                                  Vecf3{0.f, 0.f, -1.f};
            m_spawn_position = eye->camera.position + forward * m_spawn_distance;
            heading          = std::atan2(forward.y, forward.x);
            ImGui::Text(
                "At %.2f, %.2f, %.2f",
                m_spawn_position.x,
                m_spawn_position.y,
                m_spawn_position.z);
        } else
            ImGui::DragFloat3("Position", &m_spawn_position.x, 0.1f);
        ImGui::SliderFloat("Yaw", &m_spawn_yaw, -180.f, 180.f, "%.0f deg");
        if(ImGui::IsItemHovered())
            ImGui::SetTooltip("Relative to the camera's heading when spawning "
                              "in front of it");

        bool request = false;
        if(client)
        {
            ImGui::Checkbox("Local only", &m_spawn_local_only);
            if(ImGui::IsItemHovered())
                ImGui::SetTooltip("Not sent to the server, nobody else sees it");
            request = !m_spawn_local_only;
            if(request && m_spawn_choice &&
               !SpawnObjectEvent::is_client_requestable(*m_spawn_choice->tag))
                ImGui::TextColored(
                    ImVec4(1.f, 0.8f, 0.2f, 1.f),
                    "The server only grants proj/weap/eqip/garb, expect a "
                    "rejection");
        } else
            ImGui::TextUnformatted(
                net->clock_authority ? "Replicated to all clients"
                                     : "Offline, local only");

        ImGui::BeginDisabled(!m_spawn_choice);
        if(ImGui::Button(request ? "Request spawn" : "Spawn"))
        {
            SpawnObjectEvent spawn{
                .object   = m_spawn_choice->tag->as_ref(),
                .position = m_spawn_position,
                .rotation = glm::angleAxis(
                    heading + glm::radians(m_spawn_yaw), Vecf3{0.f, 0.f, 1.f}),
                .server_owned = request,
            };
            GameEvent ev{.type = GameEvent::SpawnObject};
            e.subsystem<GameEventBus>().inject(ev, &spawn);
            /* Networking's handler runs inline and hands out the impostor id */
            if(SpawnObjectEvent::is_impostor(spawn.net_id))
            {
                if(m_spawn_requests.size() >= max_spawn_requests)
                    m_spawn_requests.erase(m_spawn_requests.begin());
                m_spawn_requests.push_back({
                    .request_id =
                        spawn.net_id & ~SpawnObjectEvent::impostor_net_id_base,
                    .name = label_of(*m_spawn_choice),
                });
            }
        }
        ImGui::EndDisabled();

        if(m_spawn_requests.empty())
            return;
        ImGui::Separator();
        ImGui::TextUnformatted("Requests");
        ImGui::SameLine();
        if(ImGui::SmallButton("Clear"))
            m_spawn_requests.clear();
        for(auto it = m_spawn_requests.rbegin(); it != m_spawn_requests.rend();
            ++it)
        {
            auto& req = *it;
            if(!req.net_id)
                for(auto const& response : net->spawn_responses)
                    if(response.request_id == req.request_id)
                        req.net_id = response.net_id;
            if(!req.net_id)
                ImGui::Text(
                    "#%u %s: pending (impostor 0x%08X)",
                    req.request_id,
                    req.name.c_str(),
                    SpawnObjectEvent::impostor_net_id_base | req.request_id);
            else if(*req.net_id == 0)
                ImGui::TextColored(
                    ImVec4(1.f, 0.4f, 0.4f, 1.f),
                    "#%u %s: rejected",
                    req.request_id,
                    req.name.c_str());
            else
                ImGui::TextColored(
                    ImVec4(0.4f, 1.f, 0.4f, 1.f),
                    "#%u %s: granted as 0x%08X",
                    req.request_id,
                    req.name.c_str(),
                    *req.net_id);
        }
    }

    void start_restricted(Proxy& e, time_point const&)
    {
        auto* picker = e.service<comp_app::FilePicker>();
        if(auto dir = picker ? picker->poll() : std::nullopt)
        {
            using platform::url::constructors::MkSysUrl;
            GameEvent              ev{GameEvent::MapRequestListing};
            MapRequestListingEvent request{.directory = MkSysUrl(*dir)};
            e.subsystem<GameEventBus>().inject(ev, &request);
        }

        comp_app::FrameCounter* fps;
        comp_app::PerformanceMonitor* perf;
        e.subsystem(fps);
        e.subsystem(perf);
        std::vector<std::string> stats_overlay;
        stats_overlay.push_back(fmt::format("FPS {} {:.1f}ms", fps->reading, 1000.f/fps->reading));
        for(auto const& [key, value] : perf->last_results())
            stats_overlay.push_back(fmt::format("{} : {}", key, value));

        net_overlay(
            stats_overlay,
            e.template subsystem<NetworkState>(),
            e.template subsystem<PlayerRoster>());

        {
            f32 const line_height = ImGui::GetTextLineHeightWithSpacing();
            f32       width       = 0.f;
            for(auto const& line : stats_overlay)
                width = std::max(width, ImGui::CalcTextSize(line.c_str()).x);

            constexpr f32 margin  = 8.f;
            constexpr f32 padding = 6.f;
            auto const*   viewport = ImGui::GetMainViewport();
            ImVec2 const  max(
                viewport->WorkPos.x + viewport->WorkSize.x - margin,
                viewport->WorkPos.y + margin + 2 * padding +
                    line_height * static_cast<f32>(stats_overlay.size()));
            ImVec2 const min(max.x - width - 2 * padding, viewport->WorkPos.y + margin);

            auto* draw = ImGui::GetForegroundDrawList();
            draw->AddRectFilled(min, max, IM_COL32(0, 0, 0, 160), 4.f);
            ImVec2 cursor(min.x + padding, min.y + padding);
            for(auto const& line : stats_overlay)
            {
                draw->AddText(cursor, IM_COL32(255, 255, 255, 255), line.c_str());
                cursor.y += line_height;
            }
        }

        if(debug_windows_hidden)
            return;
        if(ImGui::Begin("Game"))
        {
            if(ImGui::BeginTabBar("Game Options"))
            {
                if(ImGui::BeginTabItem("Local"))
                {
                    if constexpr(
                        compile_info::platform::is_linux ||
                        compile_info::platform::is_windows ||
                        compile_info::platform::is_macos)
                        if(picker && ImGui::Button("Browse folder..."))
                            picker->open_directory();
                    if(ImGui::BeginListBox("Maps"))
                    {
                        for(auto const& map : m_maps)
                        {
                            auto fname = map.path().fileBasename().removeExt();
                            if(fname.internUrl.empty())
                                continue;
                            if(ImGui::Selectable(fname.internUrl.c_str()))
                            {
                                cDebug(
                                    "Selected: {0}", fname.internUrl.c_str());
                                try_load_map(map);
                            }
                        }
                        ImGui::EndListBox();
                    }

                    if(m_info)
                    {
                        ImGui::Separator();

                        ImGui::Columns(2);
                        display_property("Filename", m_file.internUrl);
                        display_property(
                            "Game version",
                            magic_enum::enum_name(m_info->version));
                        display_property("Name", m_info->name.str());
                        display_property("Full name", m_info->full_mapname());
                        display_property("Version", m_info->buildDate.str());
                        display_property(
                            "Map type",
                            magic_enum::enum_name(m_info->map_type));
                        ImGui::Columns();

                        ImGui::Separator();

                        if(ImGui::Button("Load map"))
                        {
                            auto&        gbus = e.subsystem<GameEventBus>();
                            GameEvent    ev{GameEvent::MapLoadStart};
                            MapLoadEvent load{.file = m_file};
                            gbus.inject(ev, &load);
                        }
                    } else if(m_game)
                    {
                        ImGui::Separator();
                        ImGui::Columns(2);
                        display_property("Filename", m_file.internUrl);
                        display_property("Game", std::string(*m_game == MapGameEvent::halo2 ? "Halo 2" : "Halo 3"));
                        ImGui::Columns();
                        ImGui::Separator();
                        if(ImGui::Button("Load map"))
                        {
                            GameEvent    ev{GameEvent::MapLoadStart};
                            MapLoadEvent load{.file = m_file};
                            e.subsystem<GameEventBus>().inject(ev, &load);
                        }
                    }
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Features"))
                {
                    ImGui::Checkbox(
                        "Infection forms raise the dead", &e.template subsystem<GameState>().flood_takeover);
                    ImGui::SliderInt("Flood spawn count", &e.template subsystem<GameState>().flood_count, 1, 50, "%dx", ImGuiSliderFlags_AlwaysClamp);
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Player inputs"))
                {
                    auto controllers = e.service<comp_app::ControllerInput>();
                    ImGui::Columns(3);
                    for(auto const& player :
                        e.select<PlayerCamera, PlayerInfo>())
                    {
                        if(!controllers)
                            continue;
                        auto [camera, info] = player.components();
                        ImGui::PushID(info.player_idx);
                        ImGui::Text(
                            "[i=%02i, seat=%02i] %s",
                            info.player_idx,
                            info.seat_idx,
                            info.name.c_str());
                        ImGui::NextColumn();
                        ImGui::Checkbox("Physics", &info.mode.physics);
                        ImGui::Checkbox("Keyboard", &camera.keyboard.enabled);
                        ImGui::NextColumn();
                        int controller = camera.controller.index.value_or(-1);
                        ImGui::SliderInt(
                            "Controller: #%02i",
                            &controller,
                            -1,
                            controllers->count() - 1);
                        if(controller == -1)
                            camera.controller.index.reset();
                        else
                            camera.controller.index = controller;
                        ImGui::NextColumn();
                        ImGui::PopID();
                    }
                    ImGui::Columns();
                    ImGui::EndTabItem();
                }
                NetworkState* net_state;
                e.subsystem(net_state);
                // auto server_active = net_state->server_state
                //                  != NetworkState::ServerState::None;
                // auto client_active = net_state->client_state
                //                  != NetworkState::ClientState::None;
                if(ImGui::BeginTabItem("Client"))
                {
                    ImGui::Columns(2);
#if defined(FEATURE_ENABLE_DiscordLatte)
                    if(auto& discord = e.subsystem<discord::Subsystem>();
                       discord.connected())
                    {
                        ImGui::Text(
                            "Candidate name: %s (from Discord)",
                            e.subsystem<discord::Subsystem>()
                                .playerInfo()
                                .username.c_str());
                        ImGui::NextColumn();
                        ImGui::NextColumn();
                    }
#endif
                    ImGui::InputText(
                        "Server", remote_address.data(), remote_address.size());
                    if(ImGui::IsItemHovered())
                        ImGui::SetTooltip(
                            "ws://gateway#serverId or\n"
                            "ws://gateway#serverId;"
                            "auth=ed25519:base64publickey");
                    ImGui::NextColumn();
                    if(ImGui::Button("Connect"))
                    {
                        auto&              gbus = e.subsystem<GameEventBus>();
                        GameEvent          ev{GameEvent::ServerConnect};
                        ServerConnectEvent connect{
                            .type   = ServerConnectEvent::Server,
                            .remote = std::string(remote_address.c_str()),
                        };
                        cDebug("Initiating connection to: {}", connect.remote);
                        gbus.inject(ev, &connect);
                    }
                    ImGui::Columns();
                    if(auto state =
                           magic_enum::enum_name(net_state->client_state);
                       state.size())
                        ImGui::Text(
                            "State: %.*s",
                            static_cast<int>(state.size()),
                            state.data());
                    if(auto remote = net_state->remote_address)
                        ImGui::Text("Connected to %s", remote->c_str());
                    {
                        auto& roster_sys = e.subsystem<PlayerRoster>();
                        auto  roster =
                            roster_sys.roster(net_state->remote_player_idx);
                        if(!roster.empty())
                        {
                            ImGui::Separator();
                            ImGui::Text("Players:");
                            for(auto const& entry : roster)
                            {
                                if(entry.is_self)
                                    ImGui::Text(
                                        " > [%u] %s (you)",
                                        entry.remote_idx,
                                        entry.name.c_str());
                                else
                                    ImGui::Text(
                                        " - [%u] %s",
                                        entry.remote_idx,
                                        entry.name.c_str());
                            }
                        }
                    }
                    if(ImGui::Button("Look at me!"))
                    {
                        auto& gbus = e.subsystem<GameEventBus>();
                        auto& net  = e.subsystem<NetworkState>();

                        GameEvent           ev{GameEvent::ServerCameraControl};
                        ServerCameraControl control{
                            .request = ServerCameraControl::RequestCameraFocus,
                            .target_player =
                                net.remote_player_idx.value_or(0xFFFF),
                        };
                        cDebug("Grabbing the server camera's attention");
                        gbus.inject(ev, &control);
                    }
                    simulation_controls(e.template subsystem<NetworkState>());
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Server"))
                {
                    ImGui::Columns(2);
                    ImGui::InputText(
                        "Address",
                        remote_address.data(),
                        remote_address.size());
                    ImGui::NextColumn();
                    if(ImGui::Button("Listen"))
                    {
                        auto&              gbus = e.subsystem<GameEventBus>();
                        GameEvent          ev{GameEvent::ServerConnect};
                        ServerConnectEvent connect{
                            .type   = ServerConnectEvent::Listen,
                            .remote = std::string(remote_address.c_str()),
                        };
                        cDebug("Initiating connection to: {}", connect.remote);
                        gbus.inject(ev, &connect);
                    }
                    ImGui::Columns();
                    if(auto state =
                           magic_enum::enum_name(net_state->server_state);
                       state.size())
                        ImGui::Text(
                            "State: %.*s",
                            static_cast<int>(state.size()),
                            state.data());
                    if(auto const& join = net_state->join_string)
                    {
                        ImGui::TextWrapped("Join: %s", join->c_str());
                        if(ImGui::Button("Copy join string"))
                            ImGui::SetClipboardText(join->c_str());
                    }
                    ImGui::Columns(2);
                    if(auto local_name = net_state->local_address)
                    {
                        ImGui::Text("Server (%s)", local_name->c_str());
                        ImGui::NextColumn();
                        if(ImGui::Button("Return"))
                        {
                            /* Swap seat 0 back to player_idx 0 */
                            PlayerInfo* old_seat0 = nullptr;
                            PlayerInfo* original  = nullptr;
                            for(auto pe : e.select<PlayerInfo>())
                            {
                                auto* pi = e.get<PlayerInfo>(pe.id());
                                if(pi && pi->seat_idx == 0)
                                    old_seat0 = pi;
                                if(pi && pi->player_idx == 0)
                                    original = pi;
                            }
                            if(old_seat0 && original && old_seat0 != original)
                            {
                                std::swap(
                                    old_seat0->seat_idx, original->seat_idx);
                                /* Move keyboard.enabled */
                                for(auto pe : e.select<PlayerCamera>())
                                {
                                    auto* cam = e.get<PlayerCamera>(pe.id());
                                    auto* pi  = e.get<PlayerInfo>(pe.id());
                                    if(cam && pi)
                                        cam->keyboard.enabled =
                                            (pi->seat_idx == 0);
                                }
                            }
                        }
                        ImGui::NextColumn();
                    }
                    for(auto const& player : e.select<PlayerInfo>())
                    {
                        auto const& pinfo = *e.get<PlayerInfo>(player.id());
                        auto const& net_i = *e.get<NetworkInfo>(player.id());
                        if(!net_i.connected && !pinfo.remote.empty())
                            ImGui::TextColored(
                                ImVec4(0.7, 0.7, 0.7, 1.0),
                                " - %s (%s) [unstable]",
                                pinfo.name.c_str(),
                                pinfo.remote.c_str());
                        else if(pinfo.loading_progress < 100)
                            ImGui::Text(
                                " - %s (%s) [%u%%]",
                                pinfo.name.c_str(),
                                pinfo.remote.c_str(),
                                pinfo.loading_progress);
                        else
                            ImGui::Text(
                                " - %s (%s)",
                                pinfo.name.c_str(),
                                pinfo.remote.c_str());
                        ImGui::NextColumn();
                        if(ImGui::Button(
                               Coffee::Strings::fmt(
                                   "Focus {}", pinfo.player_idx)
                                   .c_str()))
                        {
                            /* Swap seat_idx: target gets seat 0, old seat 0
                             * gets target's seat */
                            PlayerInfo* old_seat0   = nullptr;
                            u32         target_pidx = pinfo.player_idx;
                            for(auto pe : e.select<PlayerInfo>())
                            {
                                auto* pi = e.get<PlayerInfo>(pe.id());
                                if(pi && pi->seat_idx == 0)
                                {
                                    old_seat0 = pi;
                                    break;
                                }
                            }
                            /* pinfo is const here, find mutable */
                            PlayerInfo* target = nullptr;
                            for(auto pe : e.select<PlayerInfo>())
                            {
                                auto* pi = e.get<PlayerInfo>(pe.id());
                                if(pi && pi->player_idx == target_pidx)
                                {
                                    target = pi;
                                    break;
                                }
                            }
                            if(old_seat0 && target && old_seat0 != target)
                            {
                                std::swap(
                                    old_seat0->seat_idx, target->seat_idx);
                                for(auto pe :
                                    e.select<PlayerCamera, PlayerInfo>())
                                {
                                    auto [cam, pi]       = pe.components();
                                    cam.keyboard.enabled = pi.seat_idx == 0;
                                }
                            }
                        }
                        ImGui::NextColumn();
                    }
                    ImGui::Columns();
                    simulation_controls(e.template subsystem<NetworkState>());
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Entities"))
                {
                    auto& ec = e.unconstrained_container();
                    auto& bitmaps =
                        e.template subsystem<BitmapCache<halo_version>>();

                    auto name_of_entity = [&](u64 id) -> std::string {
                        auto* model = ec.template get<Model>(id);
                        if(!model || !model->tag)
                            return {};
                        return std::string(
                            model->tag->to_name().to_string(bitmaps.magic));
                    };

                    ImGui::InputText(
                        "Search tag",
                        entity_filter.data(),
                        entity_filter.size());
                    std::string_view filter(entity_filter.c_str());

                    if(ImGui::BeginListBox("##entities"))
                    {
                        u32 entity_idx = 0;
                        for(auto entity : e.select(0))
                        {
                            auto name = name_of_entity(entity.id());
                            if(!filter.empty() &&
                               name.find(filter) == std::string::npos)
                            {
                                entity_idx++;
                                continue;
                            }
                            char label[160];
                            snprintf(
                                label,
                                sizeof(label),
                                "E %llu [0x%llX] %s##%u",
                                static_cast<unsigned long long>(entity.id()),
                                static_cast<unsigned long long>(entity.tags()),
                                name.c_str(),
                                entity_idx);
                            if(ImGui::Selectable(
                                   label, m_selected_entity == entity.id()))
                                m_selected_entity = entity.id();
                            entity_idx++;
                        }
                        ImGui::EndListBox();
                    }
                    if(m_selected_entity && ec.exists(m_selected_entity))
                    {
                        ImGui::Text(
                            "Entity %llu",
                            static_cast<unsigned long long>(m_selected_entity));
                        auto tags = ec.tags_of(m_selected_entity);
                        ImGui::Text(
                            "Tags: 0x%llX",
                            static_cast<unsigned long long>(tags));
                        ImGui::Text("Components:");
                        auto check = [&](const char* name, auto* ptr) {
                            if(ptr)
                                ImGui::BulletText("%s", name);
                        };
                        check("Model", ec.get<Model>(m_selected_entity));
                        check("SubModel", ec.get<SubModel>(m_selected_entity));
                        check(
                            "BspReference",
                            ec.get<BspReference>(m_selected_entity));
                        check(
                            "DebugDraw", ec.get<DebugDraw>(m_selected_entity));
                        check(
                            "MeshTrackingData",
                            ec.get<MeshTrackingData>(m_selected_entity));
                        check(
                            "NetworkInfo",
                            ec.get<NetworkInfo>(m_selected_entity));
                        check(
                            "ObjectSpawn",
                            ec.get<ObjectSpawn>(m_selected_entity));
                        check(
                            "PlayerInfo",
                            ec.get<PlayerInfo>(m_selected_entity));
                        check(
                            "PlayerCamera",
                            ec.get<PlayerCamera>(m_selected_entity));
                        check(
                            "SoundEffects",
                            ec.get<SoundEffects>(m_selected_entity));
                        check(
                            "MultiplayerSpawn",
                            ec.get<MultiplayerSpawn>(m_selected_entity));
                        check(
                            "ShaderData",
                            ec.get<ShaderData>(m_selected_entity));
                        check(
                            "TriggerVolume",
                            ec.get<TriggerVolume>(m_selected_entity));
                        check("Light", ec.get<Light>(m_selected_entity));
                        if(auto* vis = ec.get<Visibility>(m_selected_entity))
                        {
                            ImGui::Checkbox("Visible", &vis->visibility());
                        }
                        if(auto* model = ec.get<Model>(m_selected_entity))
                        {
                            ImGui::Checkbox("Camouflaged (Halo 3)", &model->camouflaged);
                            ImGui::Separator();
                            ImGui::Text("Object functions");
                            for(auto i : stl_types::range<size_t>(4))
                            {
                                char label[16];
                                snprintf(
                                    label,
                                    sizeof(label),
                                    "%c_out",
                                    'A' + static_cast<int>(i));
                                ImGui::SliderFloat(
                                    label,
                                    &model->object_function[i],
                                    -1.f,
                                    1.f,
                                    model->object_function[i] < 0.f ? "unset"
                                                                    : "%.2f");
                            }
                            ImGui::SliderFloat(
                                "Meter value",
                                &model->meter_value,
                                -1.f,
                                1.f,
                                model->meter_value < 0.f ? "unset" : "%.2f");
                        }
                        if(auto* anim =
                               ec.get<AnimationPlayback>(m_selected_entity))
                            animation_controls(*anim, bitmaps.magic);
                        check(
                            "DepthInfo", ec.get<DepthInfo>(m_selected_entity));

                        if(auto* pinfo = ec.get<PlayerInfo>(m_selected_entity))
                        {
                            ImGui::Separator();
                            ImGui::Text("PlayerInfo:");
                            ImGui::Text("  name: %s", pinfo->name.c_str());
                            ImGui::Text(
                                "  loading: %u%%", pinfo->loading_progress);
                            ImGui::Text(
                                "  remote: %s",
                                pinfo->remote.empty() ? "<local>"
                                                      : pinfo->remote.c_str());
                            ImGui::Text("  seat_idx: %u", pinfo->seat_idx);
                            ImGui::Text("  player_idx: %u", pinfo->player_idx);
                            ImGui::Text("  permissions:");
                            ImGui::Text(
                                "    move: %u", pinfo->permissions.move);
                            ImGui::Text(
                                "    camera: %u", pinfo->permissions.camera);
                            ImGui::Checkbox("  camouflaged (Halo 3)", &pinfo->camouflaged);
                        }
                        if(auto* pcam = ec.get<PlayerCamera>(m_selected_entity))
                        {
                            ImGui::Separator();
                            ImGui::Text("PlayerCamera");
                            ImGui::Text(
                                "  keyboard and mouse: %s",
                                pcam->keyboard.enabled ? "enabled"
                                                       : "disabled");
                            ImGui::Text(
                                "  controller: %u",
                                pcam->controller.index.value_or(0xFF));
                            ImGui::DragFloat3(
                                "  position",
                                &pcam->camera.position.x,
                                2.f,
                                -1000.f,
                                1000.f);
                        }
                        if(auto* neti = ec.get<NetworkInfo>(m_selected_entity))
                        {
                            ImGui::Separator();
                            ImGui::Text("NetworkInfo");
                            ImGui::Text(
                                "  connected: %s",
                                neti->connected ? "true" : "false");
                            ImGui::Text(
                                "  tag: class=%.*s id=%u instance=%u",
                                4,
                                neti->object.tag_class_name().chars.data(),
                                neti->object.tag_id.value(),
                                neti->instance_id);
                        }
                        if(auto* shader = ec.get<ShaderData>(m_selected_entity))
                        {
                            ImGui::Separator();
                            ImGui::Text("ShaderData");
                            ImGui::Text("  shader class: %.*s",
                                4,
                                shader->shader_tag->tagclass[0].str().data());
                            ImGui::Checkbox("  camouflaged", &shader->camouflaged);
                        }
                    }
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Spawn"))
                {
                    spawn_tab(e);
                    ImGui::EndTabItem();
                }
                if(m_error)
                {
                    auto error = magic_enum::enum_name(*m_error);
                    ImGui::Text(
                        "Failed to parse map %s", m_file.internUrl.c_str());
                    ImGui::Text(
                        "Error occurred on map load: %.*s",
                        static_cast<int>(error.size()),
                        error.data());
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }

    void try_load_map(Url const& map)
    {
        m_map   = {};
        m_info  = nullptr;
        m_game  = std::nullopt;
        m_error = std::nullopt;

        m_file = map;
        m_map  = std::make_unique<Coffee::Resource>(m_file);

        if constexpr(std::is_same_v<halo_version, blam::trial_version_t>)
        {
            /* Trial/Demo headers are scrambled; translate to the retail layout
             * for display (kept in m_info_storage, the browser shows one map at
             * a time). */
            semantic::BytesConst data = *m_map;
            if(data.size < sizeof(blam::file_header_trial_t))
                m_error = blam::map_load_error::map_file_too_small;
            else if(auto const* trial =
                        reinterpret_cast<blam::file_header_trial_t const*>(
                            data.data);
                    !trial->valid())
                m_error = blam::map_load_error::
                    incompatible_map_version_expected_trial;
            else
            {
                reinterpret_cast<blam::file_header_trial_t const*>(data.data)
                    ->to_retail()
                    .copy_to(m_info_storage);
                m_info = &m_info_storage;
            }
        } else if(auto info =
                      blam::file_header_t::from_data(*m_map, halo_version_v);
                  info.has_error())
            m_error = info.error();
        else
            m_info = info.value();
#if defined(BLAM_DIMETER) || defined(BLAM_ELEGY)
        /* Another game's map: the dispatcher loads it by its header */
        if(!m_info)
            if(auto const game = world::detect_game(*m_map); game != MapGameEvent::halo1)
            {
                m_game  = game;
                m_error = std::nullopt;
            }
#endif
    }

    void display_property(std::string name, std::string value)
    {
        ImGui::Text("%s", name.c_str());
        ImGui::NextColumn();
        ImGui::Text("%s", value.c_str());
        ImGui::NextColumn();
    }

    void display_property(std::string name, std::string_view value)
    {
        ImGui::Text("%s", name.c_str());
        ImGui::NextColumn();
        ImGui::Text("%.*s", static_cast<int>(value.size()), value.data());
        ImGui::NextColumn();
    }

    std::function<void(platform::url::Url const&)> m_map_selected;
    platform::url::Url                             m_file;
    std::unique_ptr<Coffee::Resource>              m_map;
    blam::file_header_t const*                     m_info{nullptr};
    blam::file_header_t m_info_storage{}; /* normalized header for Trial maps */
    std::optional<blam::map_load_error> m_error;
    std::optional<MapGameEvent::game_t> m_game; /*!< Another game's map, by its header */
    std::vector<Url>                    m_maps;
    std::string                         remote_address;
    u64                                 m_selected_entity{0};

    struct Spawnable
    {
        blam::tag_t const* tag;
        std::string        name;
    };
    struct SpawnRequestStatus
    {
        u32                request_id;
        std::string        name;
        std::optional<u32> net_id{}; /*!< Once answered, 0 = rejected */
    };
    static constexpr size_t max_spawn_requests = 16;

    std::vector<Spawnable>          m_spawnables;
    std::vector<blam::tag_class_t>  m_spawn_classes;
    blam::tag_index_t<halo_version> const* m_spawnables_of{nullptr};
    u32                             m_spawnables_generation{0};
    Spawnable const*                m_spawn_choice{nullptr};
    blam::tag_class_t               m_spawn_class{blam::tag_class_t::none};
    std::string                     m_spawn_filter;
    Vecf3                           m_spawn_position{};
    f32                             m_spawn_distance{3.f};
    f32                             m_spawn_yaw{0.f};
    bool                            m_spawn_at_camera{true};
    bool                            m_spawn_local_only{false};
    std::vector<SpawnRequestStatus> m_spawn_requests;
};
