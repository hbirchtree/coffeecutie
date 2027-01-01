#include "audio/sounds.h"
#include "ui/chat_input.h"
#include "game/game_mode.h"
#include "caching/resource_creation.h"
#include "caching/model_weld.h"
#include "game/film.h"
#include "game/save_state.h"

#include "loading/blam_files.h"
#include "caching/caching.h"
#include "network/networking.h"
#include "ai/allegiance.h"
#include "components.h"
#include "data.h"
#include "journal.h"
#include "loading/offline_maps.h"
#include "render/map_marker.h"
#include "peripherals/constants.h"
#include "physics.h"
#include "caching/shader_compiler.h"
#include "ticks.h"
#include "ui/ui_game_setup.h"

#include <coffee/comp_app/file_mapper.h>
#include <filesystem>
#include <fstream>
#include <coffee/comp_app/services.h>
#include <coffee/comp_app/subsystems.h>
#include <coffee/core/files/cfiles.h>
#include <coffee/core/input/eventhandlers.h>
#include <coffee/core/input/standard_input_handlers.h>
#include <coffee/core/types/input/event_types.h>
#include <coffee/core/types/input/keymap_latin1.h>
#include <coffee/graphics/apis/gleam/rhi.h>
#include <glm/ext/quaternion_trigonometric.hpp>
#include <glm/geometric.hpp>
#include <magic_enum/magic_enum.hpp>
#include <peripherals/stl/json.h>
#include <stdexcept>
#include <url/url.h>

#include "tag_json.h"
#include "ui/ui_profile.h"

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
#include <coffee/comp_app/dummy_plug.h>
#endif

using Coffee::ProfContext;
using Coffee::Resource;
using semantic::RSCA;

using namespace Coffee::resource_literals;

/* A resize hands over its size: on Wasm the window reports the previous one
 * until the event has passed */
void update_camera_aspect(compo::EntityContainer& e, std::optional<comp_app::size_2d_t> resized)
{
    u32 count{0};
    for(auto player : e.select<PlayerCamera, PlayerInfo>())
    {
        auto [cam, info] = player.components();
        if(!info.is_remote() && cam.is_active())
            ++count;
    }
    auto const size = resized.value_or(e.service<comp_app::Windowing>()->size());
    if(size.w == 0 || size.h == 0)
        return;
    for(const auto& player : e.select<PlayerCamera>())
    {
        auto& cam = player.get<PlayerCamera>();
        cam.screen_aspect = size.aspect();
        if(count != 2)
            cam.camera.aspect = size.aspect();
        else
        {
            cam.camera.aspect = static_cast<f32>(size.w) / (size.h / 2.f);
            cDebug("Assigning aspect ratio {}", cam.camera.aspect);
        }
        cam.split_aspect = cam.camera.aspect;
    }
}

void update_camera_aspect(compo::EntityContainer& e)
{
    update_camera_aspect(e, std::nullopt);
}

hdr_setting_t hdr_setting()
{
    using nlohmann::json;
    hdr_setting_t out;
    auto          file = "config.json"_config;
    if(!FilePull(file))
        return out;
    auto config = json::parse(file.data(), nullptr, false);
    if(!config.is_object() || !config.contains("graphics") || !config["graphics"].is_object())
        return out;
    auto const& graphics = config["graphics"];
    out.enabled  = graphics.value("hdr", out.enabled);
    out.headroom = std::max(graphics.value("hdrHeadroom", out.headroom), 1.f);
    out.test_pattern = graphics.value("hdrTestPattern", out.test_pattern);
    out.highlights   = std::clamp(graphics.value("hdrHighlights", out.highlights), 0.f, 1.f);
    out.sky          = std::max(graphics.value("hdrSky", out.sky), 1.f);
    out.flares       = std::max(graphics.value("hdrFlares", out.flares), 1.f);
    out.effects      = std::max(graphics.value("hdrEffects", out.effects), 1.f);
    return out;
}

bool legacy_renderer_setting()
{
    using nlohmann::json;
    auto file = "config.json"_config;
    if(!FilePull(file))
        return false;
    auto config = json::parse(file.data(), nullptr, false);
    if(!config.is_object() || !config.contains("graphics") || !config["graphics"].is_object())
        return false;
    return config["graphics"].value("legacyRenderer", false);
}

void save_settings(compo::EntityContainer& e)
{
    using nlohmann::json;
    auto file   = "config.json"_config;
    json config = json::object();
    if(FilePull(file))
        config = json::parse(file.data(), nullptr, false);
    if(!config.is_object())
        config = json::object();
    auto const& rp = e.subsystem_cast<RenderingParameters>();
    auto&       graphics = config["graphics"];
    if(!graphics.is_object())
        graphics = json::object();
    graphics["shadows"]       = rp.shadows;
    graphics["shadowResolution"] = rp.shadow_resolution;
    graphics["ssao"]          = rp.ssao;
    graphics["ssr"]           = rp.ssr;
    graphics["renderScale"]   = rp.render_scale;
    graphics["autoQualityFps"]  = rp.auto_quality_fps;
    graphics["legacyEnhanced"] = rp.legacy_enhanced;
    graphics["legacyRenderer"] = rp.legacy_renderer;
    graphics["lightmaps"]     = rp.render_lightmaps;
    graphics["textureResolution"] = rp.mipmap_bias;
    graphics["particles"]     = rp.particle_density;
    graphics["bumpMaps"]      = rp.bump_maps;
    graphics["firstPersonLegs"] = rp.first_person_legs;
    graphics["parallax"] = rp.parallax;
    graphics["modelNormals"] = rp.model_normals;
    graphics["tessellation"] = rp.tessellation;
    graphics["modelRelief"] = rp.model_relief;
    graphics["skin"] = rp.skin;
    graphics["lushPlants"] = rp.lush_plants;
    graphics["grass"] = rp.grass;
    graphics["wind"] = rp.wind;
    graphics["modelDetail"]   = rp.lod_scale;
    graphics["textureDetail"] = rp.tex_res;
    graphics["hdr"]           = rp.hdr;
    graphics["brightness"]    = e.subsystem_cast<PostProcessParameters>().user_exposure;
    graphics["gamma"]         = e.subsystem_cast<PostProcessParameters>().user_gamma;
    graphics["fxaa"]          = e.subsystem_cast<PostProcessParameters>().fxaa;
    graphics["bloom"]         = e.subsystem_cast<PostProcessParameters>().glow;
    graphics["hdrHeadroom"]   = rp.hdr_headroom;
    auto& sound = config["sound"];
    if(!sound.is_object())
        sound = json::object();
    sound["cutLines"] = e.subsystem_cast<SoundPreferences>().cut_lines;
    sound["bass"]     = e.subsystem_cast<SoundPreferences>().bass;
    sound["treble"]   = e.subsystem_cast<SoundPreferences>().treble;
    for(size_t i = 0; i < SoundPreferences::mix_count; i++)
        sound["mix"][SoundPreferences::mix_names[i]] = e.subsystem_cast<SoundPreferences>().mix[i];
    sound["output"]   = std::string(magic_enum::enum_name(e.subsystem_cast<SoundPreferences>().output));
    auto& network = config["network"];
    if(!network.is_object())
        network = json::object();
    network["relayOnly"] = e.subsystem_cast<NetworkConfig>().relay_only;
    network["gateway"]   = e.subsystem_cast<NetworkConfig>().gateway_url;

    auto text = config.dump(2);
    auto out  = "config.json"_config;
    out.data_ro = semantic::SpanOver(text);
    /* A first run's config directory may not exist yet */
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(out.resource()).parent_path(), ignored);
    if(!Coffee::FileCommit(out))
        cWarning("Failed to save settings to {}", out.resource());
}

std::string saved_gateway()
{
    auto file = "config.json"_config;
    if(!FilePull(file))
        return {};
    auto config = nlohmann::json::parse(file.data(), nullptr, false);
    if(!config.is_object() || !config.contains("network") || !config["network"].is_object())
        return {};
    return config["network"].value("gateway", std::string());
}

void setup_config(compo::EntityContainer& e, bool map_selected)
{
    // Config file creation/updating/restore
    struct updates_t
    {
        std::optional<std::string> directory;
        std::optional<std::string> gateway;
    };
    using nlohmann::json;
    auto get_config = [] {
        return "config.json"_config;
    };
    auto read_config = [get_config] {
        auto config = get_config();
        if(!FilePull(config))
        {
            cDebug("Failed to restore config");
            return json();
        }
        /* A blank or broken file reads as no settings */
        auto parsed = json::parse(config.data(), nullptr, false);
        return parsed.is_discarded() ? json() : parsed;
    };
    auto update_config = [&e, read_config, get_config](updates_t&& updates) {
        auto const& render_params = e.subsystem_cast<RenderingParameters>();

        auto disk_config = read_config();
        std::string previous_dir = ".";
        std::string previous_gw = e.subsystem_cast<NetworkConfig>().gateway_url;
        if(!disk_config.is_null())
        {
            if(disk_config.contains("userPreferences"))
            {
                if(disk_config["userPreferences"].contains("directory"))
                    previous_dir = disk_config["userPreferences"]["directory"];
            }
        }
        auto current_dir = updates.directory.value_or(previous_dir);
        auto current_gateway = updates.gateway.value_or(previous_gw);
        // TODO: Find a solution for stashing H2, H3 directories
        json prefs{
            {"directory", current_dir},
            {"streamerMode", e.subsystem_cast<ChatState>().streamer_mode},
            {"streamerModeAuto", e.subsystem_cast<ChatState>().streamer_auto},
        };
        json config;
        config["userPreferences"] = prefs;
        config["graphics"] = {
            {"debugMeshes", render_params.debug_markers},
            {"shadows", render_params.shadows},
            {"shadowResolution", render_params.shadow_resolution},
            {"ssao", render_params.ssao},
            {"ssr", render_params.ssr},
            {"renderScale", render_params.render_scale},
            {"autoQualityFps", render_params.auto_quality_fps},
            {"legacyEnhanced", render_params.legacy_enhanced},
            {"legacyRenderer", render_params.legacy_renderer},
            {"lightmaps", render_params.render_lightmaps},
            {"textureResolution", render_params.mipmap_bias},
            {"particles", render_params.particle_density},
            {"bumpMaps", render_params.bump_maps},
            {"firstPersonLegs", render_params.first_person_legs},
            {"parallax", render_params.parallax},
            {"modelNormals", render_params.model_normals},
            {"tessellation", render_params.tessellation},
            {"modelRelief", render_params.model_relief},
            {"skin", render_params.skin},
            {"lushPlants", render_params.lush_plants},
            {"grass", render_params.grass},
            {"wind", render_params.wind},
            {"modelDetail", render_params.lod_scale},
            {"textureDetail", render_params.tex_res},
            {"hdr", render_params.hdr},
            {"brightness", e.subsystem_cast<PostProcessParameters>().user_exposure},
            {"gamma", e.subsystem_cast<PostProcessParameters>().user_gamma},
            {"fxaa", e.subsystem_cast<PostProcessParameters>().fxaa},
            {"bloom", e.subsystem_cast<PostProcessParameters>().glow},
            {"hdrHeadroom", render_params.hdr_headroom},
        };
        config["sound"] = {
            {"cutLines", e.subsystem_cast<SoundPreferences>().cut_lines},
            {"bass", e.subsystem_cast<SoundPreferences>().bass},
            {"treble", e.subsystem_cast<SoundPreferences>().treble},
            {"output", std::string(magic_enum::enum_name(e.subsystem_cast<SoundPreferences>().output))},
        };
        config["network"] = {
            {"gateway", current_gateway},
            {"relayOnly", e.subsystem_cast<NetworkConfig>().relay_only},
            {"key", *platform::url::constructors::MkUrl("server.pem", RSCA::ConfigFile)},
        };
        auto config_serialized = config.dump(2);
        auto config_out = get_config();
        config_out.data_ro = semantic::SpanOver(config_serialized);
        std::error_code ignored;
        std::filesystem::create_directories(std::filesystem::path(config_out.resource()).parent_path(), ignored);
        if(!Coffee::FileCommit(config_out))
            cWarning("Failed to stash config to {}", config_out.resource());
    };

    auto& game_bus = e.subsystem_cast<GameEventBus>();

    do{
        auto config = read_config();
        if(config.is_null())
        {
#if !defined(DISABLE_GAME_SETUP)
            /* A first start asks for brightness; a dummy plug's run only if it says first_start */
            bool check = true;
            if(auto plug = platform::env::var("DUMMY_PLUG_CONFIG"))
            {
                std::ifstream in(*plug);
                auto const    plug_config = json::parse(in, nullptr, false);
                check = plug_config.is_object() && plug_config.value("first_start", false);
            }
            if(check)
                e.subsystem_cast<GameSetup>().open_in_menu("brightness");
#endif
            break;
        }
        if(config.contains("graphics") && !config["graphics"].is_null())
        {
            auto& render_params = e.subsystem_cast<RenderingParameters>();
            auto graphics = config["graphics"];
            if(graphics.contains("debugMeshes"))
            {
                render_params.debug_markers = graphics["debugMeshes"];
            }
            render_params.shadows   = graphics.value("shadows", render_params.shadows);
            render_params.shadow_resolution = std::clamp<u32>(graphics.value("shadowResolution", render_params.shadow_resolution), 256, 4096);
            render_params.ssao      = graphics.value("ssao", render_params.ssao);
            render_params.ssr       = graphics.value("ssr", render_params.ssr);
            render_params.render_scale = std::clamp(graphics.value("renderScale", render_params.render_scale), .3f, 1.f);
            render_params.auto_quality_fps = std::min<u32>(graphics.value("autoQualityFps", render_params.auto_quality_fps), 240);
            render_params.legacy_enhanced = graphics.value("legacyEnhanced", render_params.legacy_enhanced);
            render_params.legacy_renderer = graphics.value("legacyRenderer", render_params.legacy_renderer);
            render_params.render_lightmaps = graphics.value("lightmaps", render_params.render_lightmaps);
            render_params.mipmap_bias = std::min<u32>(graphics.value("textureResolution", render_params.mipmap_bias), 3);
            render_params.particle_density = std::clamp(graphics.value("particles", render_params.particle_density), .1f, 1.f);
            render_params.bump_maps = graphics.value("bumpMaps", render_params.bump_maps);
            render_params.first_person_legs = graphics.value("firstPersonLegs", render_params.first_person_legs);
            render_params.parallax = graphics.value("parallax", render_params.parallax);
            render_params.model_normals = graphics.value("modelNormals", render_params.model_normals);
            render_params.tessellation = graphics.value("tessellation", render_params.tessellation);
            render_params.model_relief = graphics.value("modelRelief", render_params.model_relief);
            render_params.skin = graphics.value("skin", render_params.skin);
            render_params.lush_plants = graphics.value("lushPlants", render_params.lush_plants);
            render_params.grass = graphics.value("grass", render_params.grass);
            render_params.wind = std::clamp(graphics.value("wind", render_params.wind), 0.f, 3.f);
            render_params.lod_scale = graphics.value("modelDetail", render_params.lod_scale);
            render_params.tex_res   = graphics.value("textureDetail", render_params.tex_res);
            render_params.hdr       = graphics.value("hdr", render_params.hdr);
            auto& post              = e.subsystem_cast<PostProcessParameters>();
            post.user_exposure      = std::clamp(graphics.value("brightness", post.user_exposure), .25f, 4.f);
            post.fxaa               = graphics.value("fxaa", post.fxaa);
            post.glow               = std::clamp(graphics.value("bloom", post.glow), 0, 3);
            post.user_gamma         = std::clamp(graphics.value("gamma", post.user_gamma), .5f, 2.f);
            render_params.hdr_headroom = graphics.value("hdrHeadroom", render_params.hdr_headroom);
        }
        if(config.contains("network") && config["network"].is_object())
        {
            auto& network      = e.subsystem_cast<NetworkConfig>();
            network.relay_only = config["network"].value("relayOnly", network.relay_only);
        }
        if(config.contains("sound") && config["sound"].is_object())
        {
            auto& sound     = e.subsystem_cast<SoundPreferences>();
            sound.cut_lines = config["sound"].value("cutLines", sound.cut_lines);
            sound.bass   = std::clamp(config["sound"].value("bass", sound.bass), 0.f, SoundPreferences::max_bass);
            sound.treble = std::clamp(config["sound"].value("treble", sound.treble), SoundPreferences::min_treble, 0.f);
            if(auto const& mix = config["sound"].value("mix", nlohmann::json::object()); mix.is_object())
                for(size_t i = 0; i < SoundPreferences::mix_count; i++)
                    sound.mix[i] = std::clamp(mix.value(SoundPreferences::mix_names[i], 0.f), -24.f, 12.f);
            if(auto output = magic_enum::enum_cast<semantic::concepts::sound::output_mode_t>(
                   config["sound"].value("output", std::string())))
                sound.output = *output;
        }
        if(config.contains("userPreferences"))
        {
            auto prefs = config["userPreferences"];
            if(prefs.is_object())
            {
                auto& chat         = e.subsystem_cast<ChatState>();
                chat.streamer_mode = prefs.value("streamerMode", chat.streamer_mode);
                chat.streamer_auto = prefs.value("streamerModeAuto", chat.streamer_auto);
            }
            while(prefs.contains("directory") && !map_selected)
            {
                using namespace platform::url::constructors;
                GameEvent ev{.type = GameEvent::MapRequestListing};
                auto dir = prefs["directory"].get<std::string>();
                if constexpr(!compile_info::supports_command_line)
                {
                    /* Older builds stored the dereferenced /assets/... path */
                    auto root = *MkUrl("x", RSCA::AssetFile);
                    root.pop_back();
                    if(dir.starts_with(root))
                        dir = dir.substr(root.size());
                    else if(dir + "/" == root)
                        dir = ".";
                    if(dir.empty())
                        dir = ".";
                }
                MapRequestListingEvent list{
                    .directory = offline_maps::map_url(dir),
                };
                game_bus.inject(ev, &list);
                auto& net_state = e.subsystem_cast<NetworkState>();
                if(net_state.client_state != NetworkState::ClientState::None)
                    break;
                ev.type = GameEvent::MapLoadStart;
                MapLoadEvent load{
                    .directory = list.directory,
                    .file = list.directory.value() / "ui.map",
                };
                game_bus.inject(ev, &load);
                break;
            }
        }
    } while(false);

    game_bus.addEventFunction<MapListingEvent>(
            0, [update_config](GameEvent&, MapListingEvent* list){
        /* The URL as given, not dereferenced: on web that is /assets/... */
        update_config({
            .directory = list->directory.internUrl,
        });
    });
}

void create_resources(compo::EntityContainer& e, rq::runtime_queue* background_worker)
{
    ProfContext _(__FUNCTION__);

    {
        using namespace Coffee::Display;
        using namespace Coffee::Display::EventHandlers;
        using namespace Coffee;

        auto eventhandler =
            e.service<comp_app::BasicEventBus<Input::CIEvent>>();

        eventhandler->addEventHandler(
            1024,
            ExitOn<OnKey<Input::CK_Escape>>(
                [window = e.service_ref<comp_app::Windowing>()]() mutable {
                    window.lock()->close();
                }));

        auto& gbus = e.subsystem_cast<GameEventBus>();
        auto& pbus = e.subsystem_cast<PhysicsBus>();
        gbus.addEventFunction<PlayerSuspendEvent>(1024, [&e](GameEvent&, PlayerSuspendEvent* suspend) {
            if(auto* info = e.get<PlayerInfo>(suspend->entity_id))
                info->suspended = suspend->suspended;
        });
        gbus.addEventFunction<PlayerTeleportEvent>(
            1024, [&e, &pbus](GameEvent&, PlayerTeleportEvent* teleport) {
                auto player = [&e, teleport] {
                    if(teleport->entity_id != 0)
                        return e.ref(teleport->entity_id);
                    for(auto const& player : e.select<PlayerInfo>())
                    {
                        if(player.get<PlayerInfo>().seat_idx !=
                           teleport->seat_idx)
                            continue;
                        return e.ref(player.id());
                    }
                    Throw(
                        std::out_of_range(
                            "tried to teleport player, but no target"));
                }();
                auto& cam  = player.get<PlayerCamera>();
                auto& net  = player.get<NetworkInfo>();
                auto& info = player.get<PlayerInfo>();
                if(info.mode.physics)
                {
                    Physics::Event     ev{Physics::Event::Translate};
                    Physics::Translate translate{
                        .entity_id = player.id(),
                        .position  = teleport->position,
                    };
                    pbus.process(ev, &translate);
                    /* A body rebuilt before the next step (a section switch) starts here */
                    cam.camera.position = teleport->position;
                    if(teleport->rotation)
                    {
                        cam.camera.rotation  = *teleport->rotation;
                        net.changes.viewport = net.changes.transform = true;
                    }
                } else
                {
                    auto& input          = player.get<PlayerInput>();
                    input.position       = teleport->position;
                    input.rotation       = teleport->rotation;
                    net.changes.viewport = net.changes.transform = true;
                }
            });
        eventhandler->addEventFunction<CIControllerConnectEvent>(
            1024, [&e](CIEvent& ev, CIControllerConnectEvent* connect) {
                auto* controllers = e.service<comp_app::ControllerInput>();
                auto* window      = e.service<comp_app::Windowing>();
                auto  name        = controllers->name(connect->player_index);
                cDebug(
                    "Controller {}connected: {} (idx={})",
                    connect->connected ? "" : "dis",
                    name,
                    connect->player_index);
                /* A pad a seat already reads (seated at load, or the touch
                 * overlay's pad 0) must not also open a split screen seat */
                bool seated = false;
                for(auto player : e.select<PlayerCamera, PlayerInfo>())
                {
                    auto [cam, info] = player.components();
                    seated |= !info.is_remote() &&
                              cam.controller.index == connect->player_index;
                }
                for(auto player :
                    e.select<PlayerCamera, PlayerInfo, NetworkInfo>())
                {
                    auto [cam, info, net] = player.components();
                    // Don't assign it to remote seat
                    if(info.is_remote())
                        continue;
                    if(connect->connected)
                    {
                        if(seated)
                            break;
                        /* Assign controller to the first seat without one; a
                         * keyboard-only seat can take a controller too (usual
                         * local setup, and the dummy plug's synthetic
                         * controller must be able to join seat 0, which
                         * always has the keyboard) */
                        if(cam.controller.index.has_value())
                            continue;
                        /* Nor to a keyboard that is a player of its own */
                        if(auto const& lobby = e.subsystem_cast<LocalLobby>();
                           cam.keyboard.enabled && lobby.keyboard_joined() && lobby.seated_controllers().size() > 1)
                            continue;
                        cDebug(
                            "Assigning controller {} to player {} (seat {})",
                            connect->player_index,
                            info.player_idx,
                            info.seat_idx);
                        cam.controller.index = connect->player_index;
                        break;
                    } else if(
                        cam.controller.index.value_or(0xFF) ==
                        connect->player_index)
                    {
                        cDebug(
                            "Unassigning controller {} from player {} (seat "
                            "{})",
                            connect->player_index,
                            info.player_idx,
                            info.seat_idx);
                        cam.controller.index = std::nullopt;
                        break;
                    }
                }
                update_camera_aspect(e);
            });
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
        eventhandler->addEventFunction<
            CIKeyEvent>(1024, [&e](CIEvent&, CIKeyEvent* key) {
            if(key->key != Input::CK_F9)
                return;
            if(!key->pressed())
                return;
            for(auto const cam_ : e.select<PlayerCamera, PlayerInfo>())
            {
                auto const [cam, info] = cam_.components();
                if(info.seat_idx != 0)
                    continue;
                cDebug(
                    R"({{"time": 0, "type": "camera", "position" :[{}, {}, {}], "rotation":[{}, {}, {}, {}]}})",
                    cam.camera.position.x,
                    cam.camera.position.y,
                    cam.camera.position.z,
                    cam.camera.rotation.w,
                    cam.camera.rotation.x,
                    cam.camera.rotation.y,
                    cam.camera.rotation.z);
            }
        });
#endif
#if !defined(DISABLE_FILM_SYSTEM)
        /* F8 starts a theater film, or ends the one being recorded */
        eventhandler->addEventFunction<CIKeyEvent>(1024, [&e](CIEvent&, CIKeyEvent* key) {
            if(key->pressed() && key->key == Input::CK_F8)
                film::toggle(e);
            film::free_camera_key(e, key->key, !key->released());
        });
        eventhandler->addEventFunction<CIMouseMoveEvent>(1024, [](CIEvent&, CIMouseMoveEvent* move) {
            film::free_camera_look(move->delta);
        });
#endif
#if !defined(DISABLE_CHECKPOINT_SYSTEM)
        /* Debug checkpoints: F5 saves the world, F7 goes back to it */
        eventhandler->addEventFunction<CIKeyEvent>(1024, [&e](CIEvent&, CIKeyEvent* key) {
            if(!key->pressed() || (key->key != Input::CK_F5 && key->key != Input::CK_F7))
                return;
            if(e.subsystem_cast<NetworkState>().replica)
                return;
            auto& game = e.subsystem_cast<GameEventBus>();
            if(key->key == Input::CK_F5)
            {
                /* Also to disk, for --checkpoint to start from */
                auto const path = SaveState::checkpoint_path();
                cDebug("Debug checkpoint: saving to {}", path);
                e.subsystem_cast<SaveState>().save_file(path);
            } else
            {
                cDebug("Debug checkpoint: restoring");
                GameEvent         ev{.type = GameEvent::WorldRestore};
                WorldRestoreEvent restore{};
                game.inject(ev, &restore);
            }
        });
#endif

        auto eventhandler_w = e.service<comp_app::BasicEventBus<Event>>();

        eventhandler_w->addEventFunction<ResizeEvent>(
            0, [&e](Event&, ResizeEvent* resize) {
                update_camera_aspect(e, comp_app::size_2d_t{static_cast<i32>(resize->w), static_cast<i32>(resize->h)});
                cDebug("Window resize: {}x{}", resize->w, resize->h);
            });

        eventhandler->addEventFunction<CIDropEvent>(
            0, [&e](CIEvent&, CIDropEvent* drop) {
                if(!drop->file)
                    return;
                GameEvent     ev{.type = GameEvent::MapLoadStart};
                MapLoadEvent  load{.file = *drop->file};
                GameEventBus& gbus = e.subsystem_cast<GameEventBus>();
                gbus.process(ev, &load);
            });
    }

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    auto& dummyConfig = e.subsystem_cast<comp_app::AppLoader>()
                            .config<comp_app::dummy_plug::Config>();
    if(dummyConfig.enabled)
    {
        auto& dummy = e.subsystem_cast<comp_app::dummy_plug::DummyEventBus>();
        e.subsystem_cast<GameEventBus>().addEventFunction<SyncPointEvent>(
            0, [&dummyConfig](GameEvent&, SyncPointEvent* sync) {
                if(sync->released)
                    dummyConfig.release_sync(sync->name);
            });
        dummy.addEventData(
            {.prio    = 0,
             .handler = [&e](
                            comp_app::dummy_plug::DummyEvent& ev, const void*) {
                 e.subsystem_cast<Journal>().record(
                     "dummy_event", {{"event", ev.event}, {"data", ev.data}});
                 if(ev.event == "render_param")
                 {
                     /* Generic toggle of the data.h debug/render knobs from a
                      * dummy plug custom event. On desktop these are driven by
                      * the ImGui widgets; headless/web builds have no ImGui
                      * interaction, so the dummy plug drives them. Any key
                      * present in the event overrides the matching field;
                      * absent keys keep their current value. */
                     auto const& d = ev.data;
                     auto        set_val =
                         [&d]<typename T>(std::string_view key, T& value) {
                             value = d.value(key, value);
                         };
                     auto& rp = e.subsystem_cast<RenderingParameters>();
                     set_val("mipmap_bias", rp.mipmap_bias);
                     set_val("color_changing", rp.color_changing);
                     set_val("render_fog", rp.render_fog);
                     set_val("render_lightmaps", rp.render_lightmaps);
                     set_val("render_model_bones", rp.render_model_bones);
                     set_val("render_reflection", rp.render_reflection);
                     set_val("render_scenery", rp.render_scenery);
                     set_val("render_transparent", rp.render_transparent);
                     set_val("show_scripted_placements", rp.show_scripted_placements);
                     set_val("legacy_enhanced", rp.legacy_enhanced);
                     set_val("meter_value", rp.meter_value);
                     set_val("flood_count", e.subsystem_cast<GameState>().flood_count);
                     set_val("ssao", rp.ssao);
                     set_val("ssr", rp.ssr);
                     set_val("render_scale", rp.render_scale);
                     set_val("auto_quality_fps", rp.auto_quality_fps);
                     set_val("depth_prepass", rp.depth_prepass);
                     set_val("shadows", rp.shadows);
                     set_val("bump_maps", rp.bump_maps);
                     set_val("parallax", rp.parallax);
                     set_val("model_normals", rp.model_normals);
                     set_val("wind", rp.wind);
                     set_val("grass", rp.grass);
                     set_val("grass_distance", rp.grass_distance);
                     set_val("grass_density", rp.grass_density);
                     set_val("grass_height", rp.grass_height);
                     set_val("lush_plants", rp.lush_plants);
                     set_val("tessellation", rp.tessellation);
                     set_val("model_relief", rp.model_relief);
                     set_val("tessellation_edge", rp.tessellation_edge);
                     set_val("tessellation_size", rp.tessellation_size);
                     set_val("skin", rp.skin);
                     for(auto i : stl_types::range<size_t>(4))
                     {
                         auto key = fmt::format("object_function{}", i);
                         rp.object_function[i] =
                             d.value(key, rp.object_function[i]);
                     }
                     set_val("only_normals", rp.only_normals);
                     set_val("only_normalmaps", rp.only_normalmaps);
                     set_val("only_lightmaps", rp.only_lightmaps);
                     set_val("only_reflections", rp.only_reflections);
                     set_val("only_multipurpose", rp.only_multipurpose);
                     set_val("only_multipurpose2", rp.only_multipurpose2);
                     set_val("only_diffuse", rp.only_diffuse);
                     set_val("only_detail", rp.only_detail);
                     set_val("only_micro", rp.only_micro);
                     set_val("only_aux_channels", rp.only_aux_channels);
                     set_val("render_ui", rp.render_ui);
                     set_val("render_hud", rp.render_hud);
                     set_val("debug_clear", rp.debug_clear);
                     set_val("occluder_update", rp.occluder_update);
                     set_val("debug_markers", rp.debug_markers);
                     set_val("debug_portals", rp.debug_portals);
                     set_val("debug_clusters", rp.debug_clusters);
                     set_val("debug_triggers", rp.debug_triggers);
                     set_val("tex_res", rp.tex_res);
                     set_val("draw_distance", rp.draw_distance);
                     set_val("lod_scale", rp.lod_scale);
                     set_val("lod_cap", rp.lod_cap);
                     set_val("shadows", rp.shadows);
                     set_val("shadow_resolution", rp.shadow_resolution);
                     set_val("shadow_cascades", rp.shadow_cascades);
                     set_val("shadow_distance", rp.shadow_distance);
                     set_val("shadow_split", rp.shadow_split);
                     set_val("ssao", rp.ssao);
                     set_val("ssr", rp.ssr);
                     set_val("render_scale", rp.render_scale);
                     set_val("auto_quality_fps", rp.auto_quality_fps);
                     set_val("bump_maps", rp.bump_maps);
                     set_val("ssao_radius", rp.ssao_radius);
                     set_val("ssao_strength", rp.ssao_strength);
                     set_val("current_bsp_cluster", rp.current_bsp_cluster);

                     if(auto it = d.find("clear_color");
                        it != d.end() && it->is_array() && it->size() >= 3)
                     {
                         rp.clear_color = Vecf3(
                             (*it)[0].get<f32>(),
                             (*it)[1].get<f32>(),
                             (*it)[2].get<f32>());
                     }

                     auto& pp = e.subsystem_cast<PostProcessParameters>();
                     set_val("exposure", pp.exposure);
                     set_val("gamma", pp.gamma);
                     set_val("scale", pp.scale);
                     set_val("auto_expose", pp.auto_expose);
                     set_val("tonemap", pp.tonemap);
                     set_val("doom_mode", pp.doom_mode);
                     set_val("bloom", pp.bloom);
                     set_val("fxaa", pp.fxaa);
                     set_val("glow", pp.glow);
                     set_val("forge_overlay", pp.forge_overlay);
                 }
                 if(ev.event == "camera")
                 {
                     PlayerCamera* target{};
                     PlayerInfo*   target_info{};
                     NetworkInfo*  target_net{};
                     u64           target_id{0};
                     u32 const     seat = ev.data.value("seat", 0u);
                     for(auto const& en :
                         e.select<PlayerCamera, PlayerInfo, NetworkInfo>())
                     {
                         auto [cam, info, net] = en.components();
                         if(info.seat_idx != seat)
                             continue;
                         target      = &cam;
                         target_info = &info;
                         target_net  = &net;
                         target_id   = en.id();
                     }
                     if(!target)
                     {
                         cWarning("Could not assign dummy event to camera");
                         return;
                     }
                     /* "detached": drawn from here whatever seat or script
                      * holds the player, who plays on; false gives it back */
                     bool const detach = ev.data.value(
                         "detached", target->cinematic && target->cinematic->pinned);
                     auto const body = target->camera;
                     if(!detach && target->cinematic && target->cinematic->pinned)
                         target->cinematic.reset();
                     else if(detach && target->cinematic)
                     {
                         target->camera.position    = target->cinematic->position;
                         target->camera.rotation    = target->cinematic->rotation;
                         target->camera.fieldOfView = target->cinematic->fov;
                     }
                     if(ev.data.contains("position"))
                     {
                         auto pos                = ev.data["position"];
                         target->camera.position = Vecf3{
                             pos[0].get<float>(),
                             pos[1].get<float>(),
                             pos[2].get<float>()};
                     }
                     if(ev.data.contains("rotation"))
                     {
                         auto rot        = ev.data["rotation"];
                         f32  deg_to_rad = glm::pi<f32>() / 180.f;
                         if(rot.size() == 2)
                             target->camera.rotation = glm::normalize(
                                 glm::angleAxis(
                                     rot[0].get<float>() * deg_to_rad,
                                     Vecf3{-1.f, 0.f, 0.f}) *
                                 glm::angleAxis(
                                     rot[1].get<float>() * deg_to_rad,
                                     Vecf3{0.f, -1.f, 0.f}));
                         else
                             target->camera.rotation = glm::normalize(Quatf(
                                 rot[0].get<float>(),
                                 rot[1].get<float>(),
                                 rot[2].get<float>(),
                                 rot[3].get<float>()));
                     }
                     if(ev.data.contains("fov"))
                     {
                         target->camera.fieldOfView = ev.data["fov"].get<f32>();
                     }
                     if(detach)
                     {
                         target->cinematic = PlayerCamera::cinematic_t{
                             .position = target->camera.position,
                             .rotation = target->camera.rotation,
                             .fov      = target->camera.fieldOfView,
                             .theater  = true,
                             .pinned   = true,
                         };
                         target->camera = body;
                         return;
                     }
                     /* Synced like any other camera move */
                     target_net->changes.transform = true;
                     target_net->changes.viewport  = true;
                     /* Headless equivalent of the ImGui "Physics" checkbox */
                     bool const walked = target_info->mode.physics;
                     target_info->mode.physics =
                         ev.data.value("physics", target_info->mode.physics);
                     /* A body on its feet would pull the view back to it */
                     if(walked && target_info->mode.physics && ev.data.contains("position"))
                     {
                         GameEvent           move{.type = GameEvent::PlayerTeleport};
                         PlayerTeleportEvent to{.entity_id = target_id, .position = target->camera.position};
                         e.subsystem_cast<GameEventBus>().inject(move, &to);
                     }
                 }
                 /* Turns a seat to the nearest other living player, at the
                  * chest, where it is drawn here: shooting at moving players */
                 if(ev.event == "aim")
                 {
                     u32 const     seat = ev.data.value("seat", 0u);
                     PlayerCamera* own  = nullptr;
                     u64           self = 0;
                     for(auto const& en : e.select<PlayerCamera, PlayerInfo>())
                         if(auto [cam, info] = en.components(); !info.is_remote() && info.seat_idx == seat)
                         {
                             own  = &cam;
                             self = en.id();
                         }
                     if(!own)
                         return;
                     Vecf3 const eye  = own->camera.position;
                     f32         best = std::numeric_limits<f32>::max();
                     Vecf3       to{};
                     for(auto const& en : e.select<PlayerCamera, PlayerInfo, BipedStatus>())
                     {
                         auto [cam, info, status] = en.components();
                         f32 const d = glm::distance(cam.camera.position, eye);
                         if(en.id() == self || status.dead || !info.spawned || seat_unused(info, cam) ||
                            d >= best)
                             continue;
                         best = d;
                         to   = cam.camera.position - Vecf3{0.f, 0.f, .2f};
                     }
                     if(best == std::numeric_limits<f32>::max())
                         return;
                     /* The inverse of build_camera_matrix's basis fold */
                     Matf3 const basis{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}};
                     own->camera.rotation = glm::quat_cast(
                         Matf3(glm::lookAt(Vecf3{}, basis * glm::normalize(to - eye), basis * Vecf3{0.f, 0.f, 1.f})));
                     if(auto* net = e.get<NetworkInfo>(self))
                         net->changes.viewport = true;
                 }
                 /* A checkpoint to disk, or back to one; the path is
                  * relative to the working directory */
                 if(ev.event == "checkpoint_save")
                     e.subsystem_cast<SaveState>().save_file(ev.data.value("path", "checkpoint.json"));
                 if(ev.event == "checkpoint_load")
                     e.subsystem_cast<SaveState>().load_file(ev.data.value("path", "checkpoint.json"));
                 if(ev.event == "dump_state")
                 {
                     /* Generic per-process state dump for integration testing
                      * (currently just the player roster; add more top-level
                      * keys here as other subsystems need the same treatment —
                      * that's why this writes one shared state.json rather
                      * than a roster-only file). One file per process, in its
                      * own TMPDIR (the client/server harness —
                      * .github/tests/net/ — points TMPDIR at a distinct dir
                      * per side precisely so this doesn't collide).
                      * Overwritten every time this event fires, so the final
                      * write holds end-of-test state; the harness diffs the
                      * two files directly once both processes have exited. */
                     nlohmann::json state;
                     auto const&    clock = e.subsystem_cast<TickClock>();
                     state["ticks"]       = {
                         {"tick", clock.tick()},
                         {"paused", clock.paused()},
                         {"resyncs", clock.resyncs()},
                                 {"simulated", clock.simulated()},
                     };

                     nlohmann::json& players = state["players"];
                     players                 = nlohmann::json::array();
                     for(auto const& entity :
                         e.select<PlayerInfo, NetworkInfo, PlayerCamera>())
                     {
                         auto [info, net, cam] = entity.components();
                         auto vec              = [](Vecf3 const& v) {
                             return nlohmann::json{v.x, v.y, v.z};
                         };
                         nlohmann::json biped = {
                             {"in_play", biped_shown(info, cam, net)},
                             {"riding", info.riding.vehicle != 0},
                             {"spawned", info.spawned},
                             {"eye_offset", info.eye_offset()},
                             {"eye_height", info.eye_height()},
                             {"model", nullptr},
                             {"body", nullptr},
                         };
                         if(auto* model = e.get<Model>(entity.id());
                            model && model->tag)
                             biped["model"] = {
                                 {"position", vec(model->position)},
                                 {"parts", model->parts.size()},
                             };
                         if(auto* phys = e.get<PhysicsData>(entity.id());
                            phys && phys->enabled)
                             biped["body"] = {
                                 {"kinematic", phys->kinematic},
                                 {"grounded", phys->grounded},
                                 {"position", vec(phys->position)},
                             };
                         players.push_back({
                             {"player_idx", info.player_idx},
                             {"seat_idx", info.seat_idx},
                             {"name", info.name},
                             {"remote", info.is_remote()},
                             {"bot", info.bot},
                             {"color", info.color},
                             {"loading_progress", info.loading_progress},
                             {"connected", net.connected},
                             {"physics", info.mode.physics},
                             {"crouched", info.crouched},
                             {"position", vec(cam.camera.position)},
                             {"spectating", cam.spectating ? vec(*cam.spectating) : nlohmann::json{}},
                             {"rotation",
                              {cam.camera.rotation.w,
                               cam.camera.rotation.x,
                               cam.camera.rotation.y,
                               cam.camera.rotation.z}},
                             {"seat", info.riding.seat},
                             {"biped", std::move(biped)},
                             {"powerups",
                              {
                                  {"camouflaged", info.camouflaged},
                                  {"camouflage", info.powerups.camouflage},
                                  {"speed", info.powerups.speed},
                                  {"vision", info.powerups.vision},
                                  {"night_vision", info.night_vision},
                              }},
                         });
                     }

                     /* Networked objects (scenario + server-spawned) */
                     std::map<u32, nlohmann::json> objects;
                     for(auto const& entity : e.select<Model, NetworkInfo>())
                     {
                         auto [model, net] = entity.components();
                         if(net.instance_id == 0)
                             continue;
                         objects[net.instance_id] = {
                             {"net_id", net.instance_id},
                             {"tag_id", net.object.tag_id},
                             {"tag_class",
                              blam::to_string(net.object.class_id())},
                             {"change_colors", model.change_colors},
                             {"position",
                              nlohmann::json{
                                  model.position.x,
                                  model.position.y,
                                  model.position.z,
                              }},
                             {"rotation",
                              nlohmann::json{
                                  model.rotation.w,
                                  model.rotation.x,
                                  model.rotation.y,
                                  model.rotation.z,
                              }},
                         };
                         if(auto const* physics = e.get<ObjectPhysics>(entity.id()))
                         {
                             auto const* data = e.get<PhysicsData>(entity.id());
                             objects[net.instance_id]["physics"] = {
                                 {"scripted", physics->scripted},
                                 {"seated", physics->seated},
                                 {"sleeping", physics->sleeping},
                                 {"follower", physics->authority == ObjectPhysics::Follower},
                                 {"enabled", data && data->enabled},
                                 {"kinematic", data && data->kinematic},
                             };
                         }
                     }
                     auto vitality = [](BipedStatus const& status) {
                         return nlohmann::json{
                             {"body", status.body},
                             {"shield", status.shield},
                             {"dead", status.dead},
                         };
                     };
                     for(auto const& entity : e.select<BipedStatus, NetworkInfo>())
                         if(auto it = objects.find(
                                entity.template get<NetworkInfo>().instance_id);
                            it != objects.end())
                             it->second["vitality"] =
                                 vitality(entity.template get<BipedStatus>());
                     for(auto const& entity : e.select<DeviceState, NetworkInfo>())
                         if(auto it = objects.find(
                                entity.template get<NetworkInfo>().instance_id);
                            it != objects.end())
                         {
                             auto const& device = entity.template get<DeviceState>();
                             it->second["device"] = {
                                 {"position", device.position},
                                 {"power", device.power},
                                 {"automatic_door",
                                  device.automatic && device.machine &&
                                      device.machine->machine_type ==
                                          blam::scn::machine::machine_type_t::door},
                             };
                         }
                     for(auto const& entity : e.select<Actor, NetworkInfo>())
                         if(auto it = objects.find(
                                entity.template get<NetworkInfo>().instance_id);
                            it != objects.end())
                         {
                             auto const& actor = entity.template get<Actor>();
                             it->second["actor"] = {
                                 {"team", actor.team},
                                 {"encounter", actor.encounter},
                                 {"squad", actor.squad},
                                 {"position", actor.position},
                                 {"targets_player",
                                  actor.target != 0 && e.get<PlayerInfo>(actor.target) != nullptr},
                                 {"state", static_cast<int>(actor.state)},
                                 {"target", actor.target != 0},
                                 {"seen_ago", actor.seen_ago},
                                 {"order", static_cast<int>(actor.order)},
                                 {"blind", actor.blind},
                                 {"deaf", actor.deaf},
                                 {"braindead", actor.braindead},
                                 {"scripted", actor.scripted},
                                 {"active", actor.active()},
                             };
                         }
                     nlohmann::json grudges = nlohmann::json::array();
                     for(auto const& g : e.subsystem_cast<AllegianceState>().grudges)
                         grudges.push_back({
                             {"team", static_cast<u16>(g.team)},
                             {"strain", g.strain},
                             {"left", g.left},
                         });
                     for(auto& player : players)
                         for(auto const& entity : e.select<PlayerInfo, BipedStatus>())
                             if(entity.template get<PlayerInfo>().player_idx ==
                                player["player_idx"].get<u32>())
                                 player["vitality"] =
                                     vitality(entity.template get<BipedStatus>());
                     for(auto& player : players)
                         for(auto const& entity : e.select<PlayerInfo, BipedEquipment>())
                             if(entity.template get<PlayerInfo>().player_idx ==
                                player["player_idx"].get<u32>())
                             {
                                 nlohmann::json grenades = nlohmann::json::array();
                                 for(auto const& kind :
                                     entity.template get<BipedEquipment>().equipment)
                                     grenades.push_back(kind.left);
                                 player["grenades"] = std::move(grenades);
                                 player["grenade_type"] =
                                     entity.template get<BipedEquipment>().grenade;
                                 nlohmann::json weapons = nlohmann::json::array();
                                 for(auto const& weapon :
                                     entity.template get<BipedEquipment>().weapons)
                                     weapons.push_back({
                                         {"tag_id", weapon.id.valid() ? weapon.id.tag : 0},
                                         {"game", weapon.id.game},
                                         {"loaded", weapon.rounds_loaded},
                                         {"reserve", weapon.rounds_total},
                                         {"age", weapon.age},
                                     });
                                 player["weapons"] = std::move(weapons);
                                 player["zoom"]    = entity.template get<BipedEquipment>().zoom;
                             }
                     {
                         auto const* game = &e.subsystem_cast<GameState>();
                         nlohmann::json scores = nlohmann::json::array();
                         for(auto const& player : game->players)
                             scores.push_back({
                                 {"player_idx", player.player_idx},
                                 {"team", player.team},
                                 {"score", player.score},
                                 {"kills", player.kills},
                                 {"deaths", player.deaths},
                             });
                         nlohmann::json marks = nlohmann::json::array();
                         for(auto const& nav : game->nav_points)
                             marks.push_back({{"player", nav.player}, {"unit", nav.unit}, {"flag", nav.flag}, {"arrow", nav.arrow}});
                         state["game"] = {
                             {"nav_points", std::move(marks)},
                             {"kind", static_cast<int>(game->kind)},
                             {"phase", static_cast<int>(game->phase)},
                             {"difficulty", game->difficulty},
                             {"winner", game->winner},
                             {"time_left", game->time_left},
                             {"team_scores", game->team_scores},
                             {"saves", game->saves},
                             {"reverts", game->reverts},
                             {"scores", std::move(scores)},
                         };
                     }
                     state["section"] = e.subsystem_cast<BSPCache<halo_version>>().active_section;
                     state["grudges"] = std::move(grudges);
                     state["objects"] = nlohmann::json::array();
                     for(auto& [_, object] : objects)
                         state["objects"].push_back(std::move(object));
                     /* How many of what is in view is at each detail level */
                     std::map<std::string, std::array<int, 5>> lods;
                     for(auto const& entity : e.select<Model, Visibility>())
                     {
                         auto const& model = entity.template get<Model>();
                         auto const& vis   = entity.template get<Visibility>();
                         if(model.lod_built == 0 || !vis.visible_any())
                             continue;
                         auto const* kind = e.get<HeldObject>(entity.id())   ? "held"
                                            : e.get<PlayerInfo>(entity.id()) ? "players"
                                                                             : "objects";
                         lods[kind][model.lod_resolve(vis.lod_for())]++;
                     }
                     state["lods"]          = lods;
                     state["netgame_flags"] = nlohmann::json::array();
                     for(auto const& flag : e.subsystem_cast<BlamFiles<halo_version>>().netgame_flags)
                         state["netgame_flags"].push_back(
                             {{"type", static_cast<u32>(flag.type)},
                              {"team", flag.team_index},
                              {"position", {flag.pos.x, flag.pos.y, flag.pos.z}}});

                     /* state_json is a named local, not a temporary passed
                      * straight into ofString(): BytesConst::ofString's
                      * by-value std::string overload copies its argument into
                      * a function-local parameter and returns a span pointing
                      * into it, which is already destroyed by the time the
                      * caller gets the span back. Resource's BytesConst
                      * assignment borrows rather than copies (see cfiles.h),
                      * so the buffer must genuinely outlive it — hence a named
                      * string_view over a local that's still alive at
                      * FileCommit(). */
                     std::string state_json = state.dump(2);
                     auto        file       = Resource("state.json"_tmpfile);
                     file                   = semantic::BytesConst::ofString(
                         std::string_view(state_json));
                     Coffee::FileCommit(
                         file, RSCA::NewFile | RSCA::Discard | RSCA::WriteOnly);
                     cDebug(
                         "State dumped to state.json ({} player(s))",
                         players.size());
                     e.subsystem_cast<Journal>().record("state_dump", state);
                 }
                 if(ev.event == "net_sim")
                 {
                     /* Absent keys keep their current value */
                     auto& sim = e.subsystem_cast<NetworkState>().simulation;
                     sim.lag_ms    = ev.data.value("lag_ms", sim.lag_ms);
                     sim.jitter_ms = ev.data.value("jitter_ms", sim.jitter_ms);
                     sim.loss_pct  = ev.data.value("loss_pct", sim.loss_pct);
                     auto& faults  = e.subsystem_cast<NetworkState>().faults;
                     faults.drop_spawns =
                         ev.data.value("drop_spawns", faults.drop_spawns);
                     faults.drop_despawns =
                         ev.data.value("drop_despawns", faults.drop_despawns);
                 }
                 if(ev.event == "despawn_object")
                 {
                     /* {"net_id": n}, as a spawn's journal line gives it */
                     DespawnObjectEvent gone{.net_id = ev.data.value("net_id", 0u)};
                     GameEvent          gone_ev{.type = GameEvent::DespawnObject};
                     e.subsystem_cast<GameEventBus>().inject(gone_ev, &gone);
                 }
                 if(ev.event == "spawn_object")
                 {
                     /* {"tag": "<name>" or "tag_id": "e72805b4", "class": "bipd", "position": [x,y,z],
                      *  "yaw": deg, "server": bool, "held": "<weap name>",
                      *  "ahead": wu, "player": idx} -- "ahead" puts it at
                      * the feet of seat 0 (or of player "player", remote
                      * too), that far along its view, in place of
                      * "position"; 
                      * class is optional, but
                      * names repeat across classes. On a server the spawn is
                      * replicated; on a client, "server" requests it from the
                      * server behind a local impostor. */
                     auto name  = ev.data.value("tag", std::string{});
                     auto cls_s = ev.data.value("class", std::string{});
                     auto cls   = blam::tag_class_t::none;
                     if(cls_s.size() == 4)
                     {
                         u32 fourcc = 0;
                         for(char c : cls_s)
                             fourcc = (fourcc << 8) |
                                      static_cast<unsigned char>(c);
                         cls = static_cast<blam::tag_class_t>(fourcc);
                     }

                     auto& files = e.subsystem_cast<BlamFiles<halo_version>>();
                     blam::tag_index_view<halo_version> index(files.container);
                     auto const named = [&index](std::string const& want, blam::tag_class_t of)
                         -> blam::tag_t const* {
                         auto it = index.find(want, of == blam::tag_class_t::none ? blam::tag_class_t::obje : of);
                         return it != index.end() && (*it).matches(blam::tag_class_t::obje) ? &*it : nullptr;
                     };
                     blam::tag_t const* found = named(name, cls);
                     /* "tag_id": maps whose names are protected */
                     if(auto id = ev.data.find("tag_id"); !found && id != ev.data.end())
                     {
                         u32 const raw = id->is_string() ? static_cast<u32>(std::stoul(id->get<std::string>(), nullptr, 16))
                                                         : id->get<u32>();
                         if(auto it = index.find(blam::tag_index<>{.raw = raw}); it != index.end() && (*it).matches(blam::tag_class_t::obje))
                             found = &*it;
                     }
                     if(!found)
                     {
                         cWarning("spawn_object: no object tag named {}", name);
                         return;
                     }

                     SpawnObjectEvent spawn{
                         .object       = found->as_ref(),
                         .server_owned = ev.data.value("server", false),
                     };
                     if(auto const* held = named(
                            ev.data.value("held", std::string{}), blam::tag_class_t::weap))
                         spawn.held = held->as_ref();
                     if(auto pos = ev.data.find("position");
                        pos != ev.data.end() && pos->size() == 3)
                         spawn.position = Vecf3{
                             (*pos)[0].get<f32>(),
                             (*pos)[1].get<f32>(),
                             (*pos)[2].get<f32>()};
                     if(auto ahead = ev.data.find("ahead"); ahead != ev.data.end())
                         for(auto player : e.select<PlayerCamera, PlayerInfo>())
                         {
                             auto const& info = player.get<PlayerInfo>();
                             if(ev.data.contains("player")
                                    ? info.player_idx != ev.data.value("player", 0u)
                                    : info.seat_idx != 0 || info.is_remote())
                                 continue;
                             auto const& cam  = player.get<PlayerCamera>();
                             Vecf3       view = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
                             view.z           = 0.f;
                             if(glm::dot(view, view) > 1e-6f)
                                 view = glm::normalize(view);
                             spawn.position = cam.camera.position + view * ahead->get<f32>() -
                                              Vecf3{0.f, 0.f, info.eye_height()};
                         }
                     spawn.rotation =
                         glm::angleAxis(
                             ev.data.value("yaw", 0.f) * glm::pi<f32>() / 180.f,
                             Vecf3{0.f, 0.f, 1.f}) *
                         glm::angleAxis(
                             -ev.data.value("pitch", 0.f) * glm::pi<f32>() / 180.f,
                             Vecf3{0.f, 1.f, 0.f});
                     GameEvent spawn_ev{.type = GameEvent::SpawnObject};
                     e.subsystem_cast<GameEventBus>().inject(spawn_ev, &spawn);
                 }
                 if(ev.event == "hit")
                 {
                     /* {"seat": n, "damage": "<jpt! name>", "from": [x,y,z]}:
                      * that seat's player struck as by a shot from there */
                     auto  name  = ev.data.value("damage", std::string{});
                     auto& files = e.subsystem_cast<BlamFiles<halo_version>>();
                     blam::tag_index_view<halo_version> index(files.container);
                     blam::tag_t const*                 found = nullptr;
                     for(auto const& tag : index)
                         if(tag.matches(blam::tag_class_t::jpt) && index.name_of(tag) == name)
                             found = &tag;
                     auto const from = ev.data.value("from", std::array<f32, 3>{});
                     for(auto const& en : e.select<PlayerInfo>())
                     {
                         auto const& info  = en.template get<PlayerInfo>();
                         auto const* model = e.get<Model>(en.id());
                         if(!found || !model || info.is_remote() || info.seat_idx != ev.data.value("seat", 0u))
                             continue;
                         Vecf3 const    at = model->position + Vecf3{0.f, 0.f, .5f};
                         GameEvent      hit_ev{.type = GameEvent::ObjectHit};
                         ObjectHitEvent hit{
                             .damage        = found->as_ref(),
                             .target        = en.id(),
                             .target_player = info.player_idx,
                             .point         = at,
                             .direction     = glm::normalize(at - Vecf3(from[0], from[1], from[2])),
                         };
                         e.subsystem_cast<GameEventBus>().inject(hit_ev, &hit);
                     }
                     if(!found)
                         cWarning("hit: no damage named {}", name);
                     return;
                 }
                 if(ev.event == "spawn_effect")
                 {
                     /* {"tag": "<effe name>", "position": [x,y,z],
                      *  "yaw": deg, "pitch": deg} */
                     auto  name  = ev.data.value("tag", std::string{});
                     auto& files = e.subsystem_cast<BlamFiles<halo_version>>();
                     blam::tag_index_view<halo_version> index(files.container);
                     blam::tag_t const*                 found = nullptr;
                     for(auto const& tag : index)
                         if(tag.matches(blam::tag_class_t::effe) &&
                            index.name_of(tag) == name)
                             found = &tag;
                     if(!found)
                     {
                         cWarning("spawn_effect: no effect named {}", name);
                         return;
                     }
                     f32 const yaw =
                         ev.data.value("yaw", 0.f) * glm::pi<f32>() / 180.f;
                     f32 const pitch =
                         ev.data.value("pitch", 0.f) * glm::pi<f32>() / 180.f;
                     SpawnEffectEvent play{
                         .effect = found->as_ref(),
                         .direction =
                             Vecf3{
                                 std::cos(pitch) * std::cos(yaw),
                                 std::cos(pitch) * std::sin(yaw),
                                 std::sin(pitch)},
                     };
                     if(auto pos = ev.data.find("position");
                        pos != ev.data.end() && pos->size() == 3)
                         play.position = Vecf3{
                             (*pos)[0].get<f32>(),
                             (*pos)[1].get<f32>(),
                             (*pos)[2].get<f32>()};
                     GameEvent play_ev{.type = GameEvent::SpawnEffect};
                     e.subsystem_cast<GameEventBus>().inject(play_ev, &play);
                 }
                 if(ev.event == "play_animation")
                 {
                     u32 const seat = ev.data.value("seat", 0u);
                     PlayModelAnimationEvent play{
                         .name      = ev.data.value("name", std::string{}),
                         .animation = ev.data.value("animation", -1),
                         .loop      = ev.data.value("loop", false),
                         .fade      = ev.data.value("fade", .2f),
                         .rate      = ev.data.value("rate", 1.f),
                         .weight    = ev.data.value("weight", 1.f),
                     };
                     for(auto const& en : e.select<PlayerInfo>())
                         if(en.template get<PlayerInfo>().seat_idx == seat)
                             play.entity = en.id();
                     /* "first_person": play on hands and weapon */
                     std::vector<u64> targets{play.entity};
                     if(ev.data.value("first_person", false))
                     {
                         targets.clear();
                         for(auto const& en : e.select<Attachment>())
                             if(en.template get<Attachment>().parent ==
                                play.entity)
                                 targets.push_back(en.id());
                     }
                     for(u64 target : targets)
                     {
                         play.entity = target;
                         GameEvent play_ev{
                             .type = GameEvent::PlayModelAnimation};
                         e.subsystem_cast<GameEventBus>().inject(play_ev, &play);
                     }
                 }
                 if(ev.event == "pause")
                 {
                     GameEvent            pause_ev{.type = GameEvent::SimulationPause};
                     SimulationPauseEvent pause{.paused = ev.data.value("paused", true)};
                     e.subsystem_cast<GameEventBus>().inject(pause_ev, &pause);
                 }
                 if(ev.event == "script_call")
                 {
                     /* {"function": "ai_erase", "args": ["beach_lz"]} */
                     ScriptCallEvent call{.function = ev.data.value("function", std::string{})};
                     for(auto const& arg : ev.data.value("args", nlohmann::json::array()))
                         call.args.push_back(arg.is_string() ? arg.get<std::string>() : arg.dump());
                     GameEvent call_ev{.type = GameEvent::ScriptCall};
                     e.subsystem_cast<GameEventBus>().inject(call_ev, &call);
                 }
                 if(ev.event == "invulnerable")
                 {
                     /* {"seat": n, "on": bool}: that seat's player takes no damage */
                     u32 const  seat = ev.data.value("seat", 0u);
                     bool const on   = ev.data.value("on", true);
                     for(auto en : e.select<PlayerInfo, BipedStatus>())
                         if(en.template get<PlayerInfo>().seat_idx == seat && !en.template get<PlayerInfo>().is_remote())
                             en.template get<BipedStatus>().invulnerable = on;
                 }
                 if(ev.event == "kill")
                 {
                     /* {"seat": n, "by": m}: that seat's player dies, as by
                      * unit_kill, killed by seat m's player if given;
                      * {"player": idx} any player, a client's too */
                     u32 const seat   = ev.data.value("seat", 0u);
                     auto const player = ev.data.contains("player")
                                             ? std::optional(ev.data.value("player", 0u))
                                             : std::nullopt;
                     std::optional<u32> killer;
                     if(ev.data.contains("by"))
                         for(auto const& en : e.select<PlayerInfo>())
                             if(en.template get<PlayerInfo>().seat_idx == ev.data.value("by", 0u) &&
                                !en.template get<PlayerInfo>().is_remote())
                                 killer = en.template get<PlayerInfo>().player_idx;
                     for(auto const& en : e.select<PlayerInfo>())
                     {
                         auto const& info = en.template get<PlayerInfo>();
                         if(player ? info.player_idx != *player
                                   : info.seat_idx != seat || info.is_remote())
                             continue;
                         GameEvent         kill_ev{.type = GameEvent::UnitVitality};
                         UnitVitalityEvent kill{
                             .unit   = en.id(),
                             .player = killer.value_or(info.player_idx),
                             .body   = 0.f,
                             .shield = 0.f,
                             .dead   = true,
                         };
                         e.subsystem_cast<GameEventBus>().inject(kill_ev, &kill);
                     }
                 }
                 if(ev.event == "equip_weapon")
                 {
                     /* {"seat": n, "weapon": "weapons\\pistol\\pistol"} */
                     u32 const seat  = ev.data.value("seat", 0u);
                     auto const& files = e.subsystem_cast<BlamFiles<halo_version>>();
                     blam::tag_index_view<halo_version> index(files.container);
                     auto tag = index.tag_of(ev.data.value("weapon", std::string{}));
                     if(!tag.has_value())
                         return;
                     EquipWeaponEvent equip{.weapon = (*tag)->tag_id};
                     for(auto const& en : e.select<PlayerInfo>())
                         if(en.template get<PlayerInfo>().seat_idx == seat &&
                            !en.template get<PlayerInfo>().is_remote())
                             equip.entity_id = en.id();
                     GameEvent equip_ev{.type = GameEvent::EquipWeapon};
                     e.subsystem_cast<GameEventBus>().inject(equip_ev, &equip);
                 }
                 if(ev.event == "enter_vehicle")
                 {
                     /* {"seat": n, "label": "W-driver", "seat_index": i}: nearest
                      * vehicle; the index picks among seats sharing a label */
                     u32 const seat = ev.data.value("seat", 0u);
                     UnitEnterVehicleEvent enter{.seat_index = ev.data.value("seat_index", i16(-1))};
                     if(auto label = blam::bl_string::from(
                            ev.data.value("label", std::string{})))
                         enter.seat = *label;
                     Vecf3 feet{};
                     for(auto const& en : e.select<PlayerInfo, PlayerCamera>())
                         if(en.template get<PlayerInfo>().seat_idx == seat)
                         {
                             enter.unit = en.id();
                             feet = en.template get<PlayerCamera>().camera.position;
                         }
                     /* "tag": that vehicle anywhere, nearest first */
                     auto const name = ev.data.value("tag", std::string{});
                     blam::tag_t const* wanted = nullptr;
                     if(!name.empty())
                     {
                         auto const& files = e.subsystem_cast<BlamFiles<halo_version>>();
                         blam::tag_index_view<halo_version> index(files.container);
                         if(auto tag = index.tag_of(name); tag.has_value())
                             wanted = *tag;
                     }
                     f32 best = wanted ? std::numeric_limits<f32>::max() : 5.f;
                     for(auto const& en : e.select<Model, ObjectPhysics>())
                     {
                         auto const& physics = en.template get<ObjectPhysics>();
                         auto const* origin  = en.template get<Model>().origin_object;
                         f32 const   d       = glm::distance(
                             en.template get<Model>().position, feet);
                         if(wanted && origin != wanted)
                             continue;
                         if(physics.drive && d < best)
                         {
                             best          = d;
                             enter.vehicle = en.id();
                         }
                     }
                     if(enter.unit == 0 || enter.vehicle == 0)
                         return;
                     GameEvent enter_ev{.type = GameEvent::UnitEnterVehicle};
                     e.subsystem_cast<GameEventBus>().inject(enter_ev, &enter);
                 }
                 if(ev.event == "switch_map")
                 {
                     using namespace ::platform::url::constructors;
                     using platform::url::Url;
                     std::string path = ev.data.value("map", std::string{});
                     if(path.empty())
                     {
                         cWarning("switch_map event missing \"map\" path");
                         return;
                     }
                     GameEventBus& gbus = e.subsystem_cast<GameEventBus>();
                     if(path.find('/') == std::string::npos)
                     {
                         auto name = path;
                         if(auto dot = name.rfind(".map");
                            dot != std::string::npos)
                             name.resize(dot);
                         GameEvent          event{GameEvent::MapLoadByName};
                         MapLoadByNameEvent load{
                             .origin   = MapLoadEvent::Local,
                             .map_name = *blam::bl_string::from(name),
                         };
                         gbus.process(event, &load);
                         return;
                     }
                     Url map_filename = offline_maps::map_url(path);
                     Url map_dir =
                         map_filename.path().dirname().url(map_filename.flags);

                     GameEvent    event{GameEvent::MapLoadStart};
                     MapLoadEvent load{
                         .directory = map_dir,
                         .file      = map_filename,
                     };
                     gbus.process(event, &load);
                 }
                 /* SaveState releases "checkpoint" itself once the world is back */
                 if(ev.event == "sync" && !(ev.data.value("name", std::string()) == "checkpoint" &&
                                            e.subsystem_cast<SaveState>().loading()))
                 {
                     GameEvent      event{GameEvent::SyncPoint};
                     SyncPointEvent sync{
                         .name  = ev.data.value("name", std::string()),
                         .peers = ev.data.value("peers", 0u),
                     };
                     e.subsystem_cast<GameEventBus>().inject(event, &sync);
                 }
                 if(ev.event == "net_listen" || ev.event == "net_connect")
                 {
                     std::string address = ev.data.value(
                         "address", std::string{"127.0.0.1:27015"});
                     GameEventBus&      gbus = e.subsystem_cast<GameEventBus>();
                     GameEvent          event{GameEvent::ServerConnect};
                     ServerConnectEvent connect{
                         .type   = ev.event == "net_listen"
                                       ? ServerConnectEvent::Listen
                                       : ServerConnectEvent::Server,
                         .remote = address,
                     };
                     connect.spectator = ev.data.value("spectate", false);
                     connect.max_clients = ev.data.value("max_clients", connect.max_clients);
                     connect.server_name = ev.data.value("server_name", std::string{});
                     gbus.process(event, &connect);
                     if(ev.event == "net_connect")
                     {
                         GameEvent listing{GameEvent::MapRequestListing};
                         MapRequestListingEvent request{};
                         gbus.process(listing, &request);
                     }
                 }
             }});
    }
#endif

    gfx::api&      api       = e.subsystem_cast<gfx::system>();
    BlamResources& resources = e.register_subsystem_inplace<BlamResources>();

    auto __ = api.debug().scope();

    resources.background_worker = background_worker;
    e.subsystem_cast<BitmapCache<halo_version>>().decode_queue = background_worker;
    /* Range reads of the Halo 2 side caches share it */
    auto& file_mapper = e.subsystem_cast<comp_app::FileMapper>();
    file_mapper.set_io_queue(resources.background_worker);
    /* Web downloads get their own, so a map is read while the next file
     * comes in; elsewhere files are mapped */
    if constexpr(compile_info::platform::is_emscripten)
        file_mapper.set_download_queue(
            rq::runtime_queue::CreateNewThreadQueue("Map Download").value());

    e.register_subsystem_inplace<PostProcessParameters>();

    auto access = RSCA::WriteOnly | RSCA::Persistent | RSCA::Immutable;

    const auto legacy = api.api_version() == std::make_tuple<u32, u32>(2, 0) &&
        api.api_type() == gfx::api_type_t::es;

    if constexpr(compile_info::platform::is_emscripten)
        access = RSCA::WriteOnly | RSCA::Immutable | RSCA::Discard;
    else if(legacy)
        access = RSCA::WriteOnly | RSCA::Immutable | RSCA::Discard;

    const auto budget = memory_budget(api.workarounds());

    resources.bsp_buf = api.alloc_buffer(gfx::buffers::vertex, access);
    resources.bsp_buf->alloc();
    resources.bsp_buf->commit(budget.bsp_buffer);
    resources.bsp_index = api.alloc_buffer(gfx::buffers::element, access);
    resources.bsp_index->alloc();
    resources.bsp_index->commit(budget.bsp_elements);
    resources.bsp_light_buf = api.alloc_buffer(gfx::buffers::vertex, access);
    resources.bsp_light_buf->alloc();
    resources.bsp_light_buf->commit(budget.bsp_buffer / 2);

    resources.model_buf = api.alloc_buffer(gfx::buffers::vertex, access);
    resources.model_buf->alloc();
    resources.model_buf->commit(budget.mesh_buffer);
    resources.model_index = api.alloc_buffer(gfx::buffers::element, access);
    resources.model_index->alloc();
    resources.model_index->commit(budget.mesh_elements);
    if(tessellates(api))
    {
        constexpr size_t vertex_size = sizeof(blam::vert::mod2_vertex<std::conditional_t<
            std::is_same_v<halo_version, blam::xbox_version_t>, blam::vert::compressed, blam::vert::uncompressed>>);
        resources.model_weld = api.alloc_buffer(gfx::buffers::vertex, access);
        resources.model_weld->alloc();
        resources.model_weld->commit(budget.mesh_buffer / vertex_size * sizeof(model_weld::vertex_t));
    }

    const u32 per_frame_bufs =
        compile_info::platform::is_emscripten || api.workarounds().buffer.lowmem ? 1 : 3;

    // For access in the vertex shader, UBOs are better
    if(!legacy)
    {
        if(!api.feature_info().buffer.ubo)
            throw std::runtime_error("Cannot start renderer without UBO support");

        resources.model_matrix_store = api.alloc_revolving_buffer(
            gfx::buffers::constants, per_frame_bufs, access);
        resources.bone_matrix_buf = api.alloc_revolving_buffer(
            gfx::buffers::constants, per_frame_bufs, access);
        resources.material_store = api.alloc_revolving_buffer(
            gfx::buffers::constants, per_frame_bufs, access);
        resources.transparent_store = api.alloc_revolving_buffer(
            gfx::buffers::constants, per_frame_bufs, access);

        resources.model_matrix_store->alloc();
        resources.model_matrix_store->commit(budget.matrix_buffer);
        resources.bone_matrix_buf->alloc();
        resources.bone_matrix_buf->commit(budget.bone_buffer);
        resources.material_store->alloc();
        resources.material_store->commit(budget.material_buffer);
        resources.transparent_store->alloc();
        resources.transparent_store->commit(budget.transparent_buffer);
    }

    /* Written whole each frame: without Discard that waits for the GPU to be
     * done with the last one */
    auto const world_access = RSCA::WriteOnly | RSCA::Immutable | RSCA::Discard;
    if(api.feature_info().buffer.ubo)
    {
        resources.world_store =
            api.alloc_buffer(gfx::buffers::constants, world_access);
    } else
        resources.world_store = api.alloc_buffer(gfx::buffers::vertex, world_access);
    resources.world_store->alloc();
    resources.world_store->commit(sizeof(materials::world_data));

    resources.bsp_attr             = api.alloc_vertex_array();
    gfx::vertex_array_t& bsp_array = *resources.bsp_attr;
    bsp_array.alloc();

    using vertex_type = std::conditional_t<
        std::is_same_v<halo_version, blam::xbox_version_t>,
        ::xbox_vertex_type,
        ::vertex_type>;
    using light_vertex_type = std::conditional_t<
        std::is_same_v<halo_version, blam::xbox_version_t>,
        ::light_xbox_vertex_type,
        ::light_vertex_type>;

    std::array<gfx::vertex_attribute, 6> common_attributes = {{
        gfx::vertex_attribute::from_member(&vertex_type::position),
        gfx::vertex_attribute::from_member(&vertex_type::texcoord),
        gfx::vertex_attribute::from_member(&vertex_type::normal),
        gfx::vertex_attribute::from_member(&vertex_type::binorm),
        gfx::vertex_attribute::from_member(&vertex_type::tangent),
        gfx::vertex_attribute::from_member(
            &light_vertex_type::texcoord, gfx::vertex_float_type),
    }};

    {
        auto& light     = common_attributes.back();
        light.buffer.id = 1;
    }

    /* ES2 has no integer attributes, the caches repack normals to snorm8x4 */
    bool const snorm8_normals =
        std::is_same_v<halo_version, blam::xbox_version_t> &&
        !api.feature_info().vertex.vertex_attrib_i_pointer;
    auto const as_snorm8 = [](gfx::vertex_attribute& attr) {
        attr.value.type  = semantic::type_t::i8;
        attr.value.count = 4;
        attr.value.flags = gfx::vertex_attribute::attribute_flags::packed |
                           gfx::vertex_attribute::attribute_flags::normalized;
    };
    if(snorm8_normals)
        for(u32 i : {2u, 3u, 4u})
            as_snorm8(common_attributes.at(i));
    for(auto i : range<u32>(6))
    {
        common_attributes.at(i).index = i;
        bsp_array.add(common_attributes.at(i));
    }
    bsp_array.set_buffer(gfx::buffers::vertex, resources.bsp_buf, 0);
    bsp_array.set_buffer(gfx::buffers::vertex, resources.bsp_light_buf, 1);
    bsp_array.set_buffer(gfx::buffers::element, resources.bsp_index);
    bsp_array.set_attribute_names({
        {"position", 0},
        {"tex", 1},
        {"normal", 2},
        {"binormal", 3},
        {"tangent", 4},
        {"light_tex", 5},
    });
    if(legacy)
    {
        /* The same vertices, indexed from client memory by the visible
         * chunks of each frame: no ES2 driver waits on that */
        resources.bsp_merged_attr = api.alloc_vertex_array();
        resources.bsp_merged_attr->alloc();
        for(auto i : range<u32>(6))
            resources.bsp_merged_attr->add(common_attributes.at(i));
        resources.bsp_merged_attr->set_buffer(gfx::buffers::vertex, resources.bsp_buf, 0);
        resources.bsp_merged_attr->set_buffer(gfx::buffers::vertex, resources.bsp_light_buf, 1);
        resources.bsp_merged_attr->set_attribute_names({
            {"position", 0},
            {"tex", 1},
            {"normal", 2},
            {"binormal", 3},
            {"tangent", 4},
            {"light_tex", 5},
        });
    }

    using model_vertex_type = std::conditional_t<
        std::is_same_v<halo_version, blam::xbox_version_t>,
        blam::vert::mod2_vertex<blam::vert::compressed>,
        blam::vert::mod2_vertex<blam::vert::uncompressed>>;

    resources.model_attr            = api.alloc_vertex_array();
    gfx::vertex_array_t& mod2_array = *resources.model_attr;
    mod2_array.alloc();

    common_attributes = {{
        gfx::vertex_attribute::from_member(&model_vertex_type::position),
        gfx::vertex_attribute::from_member(&model_vertex_type::texcoord),
        gfx::vertex_attribute::from_member(&model_vertex_type::normal),
        gfx::vertex_attribute::from_member(&model_vertex_type::binorm),
        gfx::vertex_attribute::from_member(&model_vertex_type::tangent),
    }};

    if constexpr(std::is_same_v<halo_version, blam::xbox_version_t>)
        common_attributes.at(1) = gfx::vertex_attribute::from_member(
            &model_vertex_type::texcoord, gfx::vertex_float_type);
    if(snorm8_normals)
        for(u32 i : {2u, 3u, 4u})
            as_snorm8(common_attributes.at(i));

    for(auto i : range<u32>(5))
    {
        common_attributes.at(i).index = i;
        mod2_array.add(common_attributes.at(i));
    }

    /* Bone index and weight vertex attributes from mod2_vertex::weights */
    if constexpr(!std::is_same_v<halo_version, blam::xbox_version_t>)
    {
        using uvert = blam::vert::mod2_vertex<blam::vert::uncompressed>;
        using uwt   = blam::vert::uncompressed_weights;
        constexpr size_t wt_base = offsetof(uvert, weights);

        gfx::vertex_attribute node_idx_attr;
        node_idx_attr.index = 5;
        node_idx_attr.value = {
            .offset = wt_base + offsetof(uwt, node0),
            .stride = sizeof(uvert),
            .count  = 2,
            .type   = semantic::type_t::u16,
            .flags  = gfx::vertex_attribute::attribute_flags::none,
        };
        gfx::vertex_attribute node_wt_attr;
        node_wt_attr.index = 6;
        node_wt_attr.value = {
            .offset = wt_base + offsetof(uwt, weight0),
            .stride = sizeof(uvert),
            .count  = 2,
            .type   = semantic::type_t::f32,
            .flags  = gfx::vertex_attribute::attribute_flags::none,
        };
        mod2_array.add(node_idx_attr);
        mod2_array.add(node_wt_attr);
    } else
    {
        /* Xbox compressed weights: u8 node0/node1 (game stores them *3) and a
         * single u16 weight (the shader derives weight1 = 1 - weight0). */
        using cvert = blam::vert::mod2_vertex<blam::vert::compressed>;
        using cwt   = blam::vert::compressed_weights;
        constexpr size_t wt_base = offsetof(cvert, weights);

        gfx::vertex_attribute node_idx_attr;
        node_idx_attr.index = 5;
        node_idx_attr.value = {
            .offset = wt_base + offsetof(cwt, node0),
            .stride = sizeof(cvert),
            .count  = 2,
            .type   = semantic::type_t::u8,
            .flags  = gfx::vertex_attribute::attribute_flags::none,
        };
        gfx::vertex_attribute node_wt_attr;
        node_wt_attr.index = 6;
        /* Raw u16 (NOT normalized): Halo's full weight is 32767, not 65535, so
         * the shader divides by 32767 to get weight0 in [0,1]. */
        node_wt_attr.value = {
            .offset = wt_base + offsetof(cwt, weight0),
            .stride = sizeof(cvert),
            .count  = 1,
            .type   = semantic::type_t::u16,
            .flags  = gfx::vertex_attribute::attribute_flags::none,
        };
        mod2_array.add(node_idx_attr);
        mod2_array.add(node_wt_attr);
    }

    if(resources.model_weld)
    {
        using weld_t = model_weld::vertex_t;
        for(u32 i : {0u, 1u})
        {
            gfx::vertex_attribute weld;
            weld.index = 7 + i;
            weld.value = {
                .offset = i == 0 ? offsetof(weld_t, normal) : offsetof(weld_t, relief),
                .stride = sizeof(weld_t),
                .count  = 4u,
                .type   = i == 0 ? semantic::type_t::i8 : semantic::type_t::u8,
                .flags  = gfx::vertex_attribute::attribute_flags::packed |
                         gfx::vertex_attribute::attribute_flags::normalized,
            };
            weld.buffer.id = 1;
            mod2_array.add(weld);
        }
        mod2_array.set_buffer(gfx::buffers::vertex, resources.model_weld, 1);
    }
    mod2_array.set_buffer(gfx::buffers::vertex, resources.model_buf, 0);
    mod2_array.set_buffer(gfx::buffers::element, resources.model_index);
    constexpr std::string_view node_weight_name =
        std::is_same_v<halo_version, blam::xbox_version_t> ? "i_node_weight0"
                                                           : "i_node_weights";
    mod2_array.set_attribute_names({
        {"position", 0},
        {"tex", 1},
        {"i_normal", 2},
        {"i_binormal", 3},
        {"i_tangent", 4},
        {"i_node_indices", 5},
        {node_weight_name, 6},
    });

    if(std::get<0>(api.api_version()) != 2)
    {
        resources.debug_lines = api.alloc_buffer(gfx::buffers::vertex, access);
        resources.debug_lines->alloc();
        resources.debug_lines->commit(budget.debug_buffer / 2);
        resources.debug_line_colors =
            api.alloc_buffer(gfx::buffers::vertex, access);
        resources.debug_line_colors->alloc();
        resources.debug_line_colors->commit(budget.debug_buffer / 2);
    }

    /* Hand the debug-line buffers to DebugMarkers, the sole gateway for all
     * CPU-side writes/maps to them. */
    DebugMarkers& markers = e.subsystem_cast<DebugMarkers>();
    markers.lines         = resources.debug_lines;
    markers.colors        = resources.debug_line_colors;
    if(resources.debug_lines)
        markers.set_capacity(
            static_cast<u32>((budget.debug_buffer / 2) / sizeof(Vecf3)),
            static_cast<u32>(
                (budget.debug_buffer / 2) / sizeof(Vecf3)));

    if(!compile_info::platform::is_android && resources.debug_lines)
    {
        markers.map(0, 0);
        auto& pos = markers.portal_buffer;
        auto& col = markers.portal_color_buffer;
        pos[0]    = Vecf3(0);
        pos[1]    = Vecf3(10, 0, 0);
        pos[2]    = Vecf3(0);
        pos[3]    = Vecf3(0, 10, 0);
        pos[4]    = Vecf3(0);
        pos[5]    = Vecf3(0, 0, 10);

        col[0] = Vecf3(1, 0, 0);
        col[1] = Vecf3(0, 1, 0);
        col[2] = Vecf3(0, 0, 1);

        markers.unmap();

        compo::EntityRecipe debug_draw;
        debug_draw.components = {
            compo::type_hash_v<DebugDraw>(),
        };
        /* 3 axis lines (X/Y/Z), 2 verts each — matches debug_axes_verts/
         * debug_axes_colors in data.h and the 6 verts/3 colours written
         * just above. Physics bodies and occluder eye markers used to be
         * pre-created here too, capped at a compile-time count (16); they
         * now allocate their own slots lazily via
         * DebugMarkers::acquire_strip(), so any number of them fit, up to
         * the buffer's real capacity. */
        for(auto i : range<u32>(3))
        {
            auto  x_    = e.create_entity(debug_draw);
            auto& x     = x_.get<DebugDraw>();
            x.color_ptr = i;
            x.data      = gfx::draw_command::data_t{
                     .arrays =
                         {
                             .count  = 2,
                             .offset = 2 * i,
                    },
            };
        }
    }

    if(resources.debug_lines)
    {
        struct debug_vertex
        {
            Vecf3 pos;
        };

        auto& debug_attr = resources.debug_attr;
        debug_attr       = api.alloc_vertex_array();
        debug_attr->alloc();
        debug_attr->add(gfx::vertex_attribute::from_member(&debug_vertex::pos));
        auto color_vtx = gfx::vertex_attribute::from_member(&debug_vertex::pos);
        color_vtx.index     = 1;
        color_vtx.buffer.id = 1;
        color_vtx.value.flags =
            gfx::vertex_attribute::attribute_flags::instanced;
        debug_attr->add(color_vtx);
        debug_attr->set_buffer(gfx::buffers::vertex, resources.debug_lines, 0);
        debug_attr->set_buffer(
            gfx::buffers::vertex, resources.debug_line_colors, 1);
        debug_attr->set_attribute_names({{"position", 0}, {"color", 1}});
    }

    //    if constexpr(compile_info::platform::is_android)
    if(std::get<0>(api.api_version()) != 2)
    {
        auto const& features = api.feature_info().rendertarget;

        auto col_format = features.med_precision_color_format;
        auto dep_format = features.high_precision_depth_format;

        resources.offscreen = api.alloc_rendertarget();
        resources.color =
            api.alloc_texture(gfx::textures::d2, PixDesc(col_format), 1);
        resources.depth =
            api.alloc_texture(gfx::textures::d2, PixDesc(dep_format), 1);
        cDebug(
            "Creating offscreen buffer with: color={} depth={}",
            magic_enum::enum_name(resources.color->m_format.pixfmt),
            magic_enum::enum_name(resources.depth->m_format.pixfmt));
        resources.offscreen->alloc();
        /* The window's, which a resize follows */
        if(auto* fb = e.service<comp_app::GraphicsFramebuffer>(); fb && fb->size().w > 0 && fb->size().h > 0)
            resources.offscreen_size = Veci2(fb->size().w, fb->size().h);
        auto const& size = resources.offscreen_size;
        resources.color->alloc(size_3d<i32>{size.x, size.y}.convert<u32>());
        resources.depth->alloc(size_3d<i32>{size.x, size.y}.convert<u32>());

        using gfx::render_targets::attachment;

        resources.offscreen->attach(attachment::color, *resources.color, 0);
        resources.offscreen->attach(attachment::depth, *resources.depth, 0);
        /* GL 3.0 / ES 3.0: draw buffers, and RGB10_A2 is always renderable */
        if(features.readdraw_buffers)
        {
            resources.normal = api.alloc_texture(
                gfx::textures::d2, PixDesc(typing::pixels::pix_fmt::RGB10A2), 1);
            resources.normal->alloc(size_3d<i32>{size.x, size.y}.convert<u32>());
            resources.offscreen->attach(attachment::color, *resources.normal, 0, 1);
        }
        resources.offscreen->resize({0, 0, size.x, size.y});

        resources.color->set_swizzle(
            gfx::textures::swizzle_t::red,
            gfx::textures::swizzle_t::green,
            gfx::textures::swizzle_t::blue,
            gfx::textures::swizzle_t::one);

        using Coffee::Display::Event;
        using Coffee::Display::ResizeEvent;

        e.service<comp_app::BasicEventBus<Event>>()
            ->addEventFunction<ResizeEvent>(
                0, [&resources](Event&, ResizeEvent* resize) {
                    auto const& size = *resize;
                    resources.offscreen->resize(
                        typing::geometry::rect<i32>(0, 0, size.w, size.h));
                    resources.color->alloc(size_3d<u32>{size.w, size.h});
                    resources.depth->alloc(size_3d<u32>{size.w, size.h});
                    if(resources.normal)
                        resources.normal->alloc(size_3d<u32>{size.w, size.h});
                    resources.offscreen_size = Veci2(size.w, size.h);
                });
    } else
        resources.offscreen = api.default_rendertarget();
}

static void create_shader_program(
    gfx::api&                        api,
    Resource&&                       blob,
    std::string_view                 vertex_entrypoint,
    std::string_view                 fragment_entrypoint,
    std::shared_ptr<gfx::program_t>& result,
    std::string_view                 label)
{
    result = api.alloc_program();
    result->add(
        gleam::program_t::stage_t::Vertex,
        api.alloc_shader(
            gfx::shader_format_t::spv, blob.data(), {}, vertex_entrypoint));
    result->add(
        gleam::program_t::stage_t::Fragment,
        api.alloc_shader(
            gfx::shader_format_t::spv, blob.data(), {}, fragment_entrypoint));
    if(auto res = result->compile(); res.has_error())
    {
        auto [msg] = res.error();
        cFatal("Failed to compile {0} shader: {1}", label, msg);
        result = {};
    }
}

static void create_spv_shaders(gfx::api& api, BlamResources& resources)
{
    using namespace std::string_view_literals;

    auto _ = api.debug().scope();

    create_shader_program(
        api,
        "shaders/debug_lines.spv"_rsc,
        "debug_lines_main"sv,
        "debug_lines_main"sv,
        resources.debug_lines_pipeline,
        "debug_lines");
    create_shader_program(
        api,
        "shaders/scenery_uber.spv"_rsc,
        "scenery_main"sv,
        "scenery_uber_main"sv,
        resources.model_pipeline,
        "scenery");
    create_shader_program(
        api,
        "shaders/map_uber.spv"_rsc,
        "map_main"sv,
        "map_uber_main"sv,
        resources.bsp_pipeline,
        "bsp");
    create_shader_program(
        api,
        "shaders/map_uber.spv"_rsc,
        "map_main"sv,
        "wireframe_main"sv,
        resources.wireframe_pipeline,
        "map_wireframe");
}

static void create_uber_shaders(gfx::api& api, BlamResources& resources)
{
    using namespace std::string_view_literals;
    using platform::url::constructors::MkUrl;

    constexpr bool is_xbox    = std::is_same_v<halo_version, blam::xbox_version_t>;
    const auto scenery_vertex = is_xbox ? "scenery_xbox"sv : "scenery"sv;
    const auto map_vertex     = is_xbox ? "map_xbox"sv : "map"sv;
    const auto     scenery_frag =
        is_xbox ? "scenery_uber_xbox"sv : "scenery_uber"sv;
    const auto scenery_frag_base =
        is_xbox ? "scenery_uber_xbox_base"sv : "scenery_uber_base"sv;
    const auto scenery_frag_soso =
        is_xbox ? "scenery_uber_xbox_soso"sv : "scenery_uber_soso"sv;
    const auto frag_sotr    = "uber_sotr"sv;
    const auto frag_chicago = "uber_chicago"sv;

    std::array<shader_pair_t, 12> shaders = {{
        {
            .vertex_file   = "debug_lines"sv,
            .fragment_file = "debug_lines"sv,
            .shader        = resources.debug_lines_pipeline,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "wireframe"sv,
            .shader        = resources.wireframe_pipeline,
        },
        {
            /* The scenery vertex stage with `camera` as a cascade's light
             * matrix: every vertex format, instancing and skinning cast */
            .vertex_file   = scenery_vertex,
            .fragment_file = "shadow_depth"sv,
            .shader        = resources.shadow_pipeline,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "shadow_depth"sv,
            .shader        = resources.shadow_occluder_pipeline,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = scenery_frag_base,
            .shader        = resources.model_pipeline_base,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = scenery_frag_soso,
            .shader        = resources.model_pipeline_soso,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = frag_chicago,
            .shader        = resources.model_pipeline_chicago,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = frag_sotr,
            .shader        = resources.model_pipeline_sotr,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = "camo"sv,
            .shader        = resources.camo,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "map_uber_base"sv,
            .shader        = resources.bsp_pipeline_base,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = frag_chicago,
            .shader        = resources.bsp_pipeline_chicago,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = frag_sotr,
            .shader        = resources.bsp_pipeline_sotr,
        },
    }};

    create_shaders(api, std::move(shaders));

    if(resources.model_weld)
    {
        std::array<shader_pair_t, 1> tessellated = {{{
            .vertex_file       = is_xbox ? "scenery_tess_xbox"sv : "scenery_tess"sv,
            .fragment_file     = scenery_frag_soso,
            .shader            = resources.model_pipeline_tess,
            .tessellation_file = "scenery"sv,
        }}};
        create_shaders(api, std::move(tessellated));
    }
}

static void create_uber_lite_shaders(gfx::api& api, BlamResources& resources)
{
    using namespace std::string_view_literals;
    using platform::url::constructors::MkUrl;

    constexpr bool is_xbox    = std::is_same_v<halo_version, blam::xbox_version_t>;
    const auto scenery_vertex = is_xbox ? "scenery_xbox"sv : "scenery"sv;
    const auto map_vertex     = is_xbox ? "map_xbox"sv : "map"sv;

    std::array<shader_pair_t, 9> shaders = {{
        {
            .vertex_file   = "debug_lines"sv,
            .fragment_file = "debug_lines"sv,
            .shader        = resources.debug_lines_pipeline,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = is_xbox ? "scenery_uber_lite_xbox_base"sv : "scenery_uber_lite_base"sv,
            .shader        = resources.model_pipeline_base,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = "uber_lite_chicago"sv,
            .shader        = resources.model_pipeline_chicago,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = "uber_lite_sotr"sv,
            .shader        = resources.model_pipeline_sotr,
        },
        {
            .vertex_file   = scenery_vertex,
            .fragment_file = "camo"sv,
            .shader        = resources.camo,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "wireframe"sv,
            .shader        = resources.wireframe_pipeline,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "map_uber_lite_base"sv,
            .shader        = resources.bsp_pipeline_base,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "uber_lite_chicago"sv,
            .shader        = resources.bsp_pipeline_chicago,
        },
        {
            .vertex_file   = map_vertex,
            .fragment_file = "uber_lite_sotr"sv,
            .shader        = resources.bsp_pipeline_sotr,
        },
    }};

    create_shaders(api, std::move(shaders));
}

static void create_legacy_shaders(gfx::api& api, BlamResources& resources)
{
    using namespace std::string_view_literals;
    using platform::url::constructors::MkUrl;

    // resources.debug_lines_pipeline = api.alloc_program();
    // resources.model_pipeline       = api.alloc_program();
    // resources.wireframe_pipeline   = api.alloc_program();

    resources.bsp_pipeline = api.alloc_program();
    resources.bsp_pipeline->add(
        gfx::program_t::stage_t::Vertex,
        api.alloc_shader("shaders/map_legacy.vert"_rsc.data()));
    resources.bsp_pipeline->add(
        gfx::program_t::stage_t::Fragment,
        api.alloc_shader("shaders/map_legacy.frag"_rsc.data()));
    auto res = resources.bsp_pipeline->compile();
    if(res.has_error())
    {
        cWarning("Failed to compile BSP shader: {}", std::get<0>(res.error()));
    }

    /* Diffuse-only scenery (mod2) program for the ES2 path; no skinning. */
    resources.model_pipeline = api.alloc_program();
    resources.model_pipeline->add(
        gfx::program_t::stage_t::Vertex,
        api.alloc_shader("shaders/scenery_legacy.vert"_rsc.data()));
    resources.model_pipeline->add(
        gfx::program_t::stage_t::Fragment,
        api.alloc_shader("shaders/scenery_legacy.frag"_rsc.data()));
    if(auto mres = resources.model_pipeline->compile(); mres.has_error())
        cWarning(
            "Failed to compile scenery shader: {}", std::get<0>(mres.error()));

    /* Simplified schi/scex combiner for the ES2 path (sky dome, multi-map
     * scenery). */
    resources.chicago_pipeline = api.alloc_program();
    resources.chicago_pipeline->add(
        gfx::program_t::stage_t::Vertex,
        api.alloc_shader("shaders/scenery_legacy.vert"_rsc.data()));
    resources.chicago_pipeline->add(
        gfx::program_t::stage_t::Fragment,
        api.alloc_shader("shaders/scenery_legacy_chicago.frag"_rsc.data()));
    if(auto cres = resources.chicago_pipeline->compile(); cres.has_error())
        cWarning(
            "Failed to compile chicago shader: {}", std::get<0>(cres.error()));

    /* Simple swat water for the ES2 path (scrolling base + blue tint). */
    resources.water_pipeline = api.alloc_program();
    resources.water_pipeline->add(
        gfx::program_t::stage_t::Vertex,
        api.alloc_shader("shaders/map_legacy.vert"_rsc.data()));
    resources.water_pipeline->add(
        gfx::program_t::stage_t::Fragment,
        api.alloc_shader("shaders/map_legacy_water.frag"_rsc.data()));
    if(auto wres = resources.water_pipeline->compile(); wres.has_error())
        cWarning(
            "Failed to compile water shader: {}", std::get<0>(wres.error()));
}

void create_shaders(compo::EntityContainer& e)
{
    gfx::api&      gfx       = e.subsystem_cast<gfx::system>();
    BlamResources& resources = e.subsystem_cast<BlamResources>();

    auto        _ = gfx.debug().scope();
    ProfContext __;

    auto const& features = gfx.feature_info();
    auto const& bugs     = gfx.workarounds().bugs;

    const bool use_spv = features.program.spirv;
    const bool use_uber =
        features.texture.cube_array /*&& features.buffer.ssbo*/
        && !lowspec_hardware && !bugs.adreno_3xx && !bugs.adreno_4xx
        && !bugs.freedreno;
    const bool use_uber_lite = features.buffer.ubo /*&& !bugs.adreno_3xx*/;

    if(use_spv && false)
    {
        create_spv_shaders(gfx, resources);
        return;
    }

    if(use_uber)
    {
        create_uber_shaders(gfx, resources);
        return;
    }

    if(use_uber_lite)
    {
        create_uber_lite_shaders(gfx, resources);
        return;
    }

    create_legacy_shaders(gfx, resources);
}

void set_resource_labels(EntityContainer& e)
{
    // if constexpr(!compile_info::debug_mode)
    //     return;
    gfx::api&        api       = e.subsystem_cast<gfx::system>();
    gfx::debug::api& debug     = api.debug();
    BlamResources&   resources = e.subsystem_cast<BlamResources>();

    if(resources.model_pipeline)
        debug.annotate(*resources.model_pipeline, "mod2_combo");
    if(resources.model_pipeline_base)
        debug.annotate(*resources.model_pipeline_base, "mod2_base");
    if(resources.model_pipeline_chicago)
        debug.annotate(*resources.model_pipeline_chicago, "mod2_chicago");
    if(resources.model_pipeline_sotr)
        debug.annotate(*resources.model_pipeline_sotr, "mod2_sotr");
    if(resources.model_pipeline_tess)
        debug.annotate(*resources.model_pipeline_tess, "mod2_tess");
    if(resources.model_pipeline_soso)
        debug.annotate(*resources.model_pipeline_soso, "mod2_soso");
    if(resources.camo)
        debug.annotate(*resources.camo, "mod2_camo");

    if(resources.bsp_pipeline)
        debug.annotate(*resources.bsp_pipeline, "bsp_combo");
    if(resources.bsp_pipeline_base)
        debug.annotate(*resources.bsp_pipeline_base, "bsp_base");
    if(resources.bsp_pipeline_chicago)
        debug.annotate(*resources.bsp_pipeline_chicago, "bsp_chicago");
    if(resources.bsp_pipeline_sotr)
        debug.annotate(*resources.bsp_pipeline_sotr, "bsp_sotr");

    if(resources.debug_lines_pipeline)
        debug.annotate(*resources.debug_lines_pipeline, "debug_lines");
    if(resources.wireframe_pipeline)
        debug.annotate(*resources.wireframe_pipeline, "wireframe");

    debug.annotate(*resources.bsp_attr, "bsp_vao");
    debug.annotate(*resources.bsp_buf, "bsp_vertex_buf");
    debug.annotate(*resources.bsp_light_buf, "bsp_light_buf");
    debug.annotate(*resources.bsp_index, "bsp_index_buf");

    debug.annotate(*resources.model_attr, "model_vao");
    debug.annotate(*resources.model_buf, "model_vertex_buf");
    debug.annotate(*resources.model_index, "model_index_buf");

    if(resources.material_store)
        debug.annotate(*resources.material_store, "material_buffer");
    if(resources.model_matrix_store)
        debug.annotate(*resources.model_matrix_store, "model_matrices");
    if(resources.bone_matrix_buf)
        debug.annotate(*resources.bone_matrix_buf, "bone_matrices");

    if(resources.debug_lines)
    {
        debug.annotate(*resources.debug_attr, "debug_vao");
        debug.annotate(*resources.debug_lines, "debug_vertices");
    }

    if(api.default_rendertarget() != resources.offscreen)
        debug.annotate(*resources.offscreen, "offscreen");
}

void create_camera(
    compo::EntityContainer&                                          e,
    semantic::Span<const blam::scn::player_starting_location> const& spawns)
{
    for(auto entity : e.select<PlayerCamera, PlayerInfo>())
    {
        auto [cam, info]              = entity.components();
        cam.controller.opts.sens.move = {.1f, .1f};
        cam.controller.opts.curve     = 200.f;
        cam.camera_opts.accel.alt     = 50.f;

        if(spawns.empty())
        {
            /* A menu's view starts where Halo's does: at the origin, as a
             * camera point of yaw 0 faces */
            cam.camera.position = {};
            cam.camera.rotation = glm::angleAxis(glm::pi<f32>(), Vecf3{0.f, 1.f, 0.f});
            continue;
        }
        /* R_vertex = R_bsp * bsp_basis^T.
         * Ensures R_vertex * bsp_basis == R_bsp in the view matrix, so
         * rendering is correct while controller direction vectors are in
         * vertex space and can be added directly to the vertex-space position.
         */
        static const glm::mat3 bsp_basis_inv{{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};
        cam.camera_opts.world_basis = bsp_basis_inv;
        if(info.is_remote())
            continue;
        /* Bots take the starts after the seats' */
        size_t const slot = info.bot ? (info.player_idx - PlayerInfo::bot_idx_base + 4) % spawns.size() : info.seat_idx;
        auto&        location = slot < spawns.size() ? spawns[slot] : spawns[0];
        /* The camera is the eye, not the spawn point under it */
        cam.camera.position =
            location.pos + Vecf3{0, 0, info.biped.eye_height};
        cam.camera.rotation =
            glm::angleAxis(glm::pi<f32>() - location.rot, Vecf3{0.f, 1.f, 0.f});
    }
    update_camera_aspect(e);
}

void create_program(gfx::api& api, shader_pair_t&& shader_info)
{
    create_shaders<1>(api, {{std::move(shader_info)}});
}
