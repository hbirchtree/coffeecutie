#include "loading/blam_files.h"
#include "player/camera_control.h"
#include "components.h"
#include "data.h"
#include "game/forge_controller.h"
#include "input/touch_overlay.h"
#include "journal.h"
#include "loading/loading.h"
#include "loading/map_loading.h"
#include "render/map_marker.h"
#include "network/networking.h"
#include "loading/offline_maps.h"
#include "animation/animation_controller.h"
#include "player/gameplay.h"
#if defined(BLAM_DIMETER)
#include "h2/h2_scene.h"
#include "h2/h2_sound.h"
#endif
#if defined(BLAM_ELEGY)
#include "h3/h3_scene.h"
#include "h3/h3_sound.h"
#endif
#if defined(BLAM_DIMETER) || defined(BLAM_ELEGY)
#include "world/game_hud.h"
#include "world/game_items.h"
#include "world/map_lifecycle.h"
#include "world/player_spawn.h"
#endif
#if defined(COFFEE_ANDROID)
#include <coffee/android/android_main.h>
#endif
#include "audio/impact_sounds.h"
#include "game/checkpoint.h"
#include "game/film.h"
#include "game/save_state.h"
#include "game/random.h"
#include <nlohmann/json.hpp>
#include <utf8cpp/utf8.h>
#include <fstream>
#include <filesystem>
#include "game/game_mode.h"
#include "game/game_types.h"
#include "game/variants.h"
#include "ai/actors.h"
#include "ai/takeover.h"
#include "combat/damage.h"
#include "world/devices.h"
#include "combat/projectiles.h"
#include "render/effects.h"
#include "ticks.h"
#include "combat/weapons.h"
#include "ui/hud.h"
#include "ui/chat_input.h"
#include "audio/vehicle_sounds.h"
#include "physics.h"
#include "player/player_controller.h"
#include "player/view_kick.h"
#include "game/bots.h"
#include "game/easter_eggs.h"
#include "render/occluder.h"
#include "render/rendering.h"
#include "caching/resource_creation.h"
#include "scripting/level_scripts.h"
#include "scripting/script_component.h"
#include "selected_version.h"
#include "audio/sounds.h"
#include "ui/ui.h"
#include "ui/ui_game_setup.h"
#include "ui/ui_server_browser.h"
#include "ui/ui_profile.h"
#include "ui/ui_caching.h"

#include <peripherals/stl/magic_enum.hpp>

#include <coffee/core/CApplication>
#include <coffee/core/Scene>

#include <coffee/comp_app/app_events.h>
#include <coffee/comp_app/app_wrap.h>
#include <coffee/comp_app/fps_counter.h>
#include <coffee/comp_app/gl_config.h>
#include <coffee/core/coffee_args.h>
#include <coffee/graphics/apis/gleam/rhi_emulation.h>
#include <platforms/sysinfo.h>

#if defined(BLAM_CURSED_ENABLED)
#include "cursed.h"
#endif

#if defined(FEATURE_ENABLE_OAF)
#include <oaf/api_system.h>
#endif

#if defined(FEATURE_ENABLE_Net)
#include <coffee/net/curl_network_stats.h>
#include <coffee/net/net_profiling.h>
#include <coffee/net/net_resource.h>
#endif
#if defined(FEATURE_ENABLE_DiscordLatte)
#include <discord/discord_system.h>
#endif

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
#include <coffee/comp_app/dummy_plug.h>
#endif

#if defined(COFFEE_EMSCRIPTEN)
#include <emscripten.h>
#endif

using namespace Coffee;

void install_imgui_widgets(
    compo::EntityContainer& e, std::function<void(Url const&)>&& map_select);

static bool is_server_link(std::string_view arg)
{
    return arg.starts_with("blam://") || arg.starts_with("halo://") || arg.starts_with("web+blam://");
}

i32 blam_main()
{
#if defined(COFFEE_EMSCRIPTEN)
    /* Links to servers open this page; the browser asks its user first */
    EM_ASM({
        try {
            navigator.registerProtocolHandler("web+blam", location.origin + location.pathname + "#server=%s");
        } catch(e) {}
    });
#endif
    cxxopts::ParseResult arguments;
    {
        cxxopts::Options options(
            "Blam! Graphics", "A prototype for a Blam! engine");
        Coffee::BaseArgParser::GetBase(options);
        if constexpr(compile_info::implicit_resource_dir)
            options.custom_help("[resource dir] [map file/dir] [OPTION...]");
        else
            options.custom_help("[map file/dir] [OPTION...]");
        options.positional_help("map name or directory");
        options.add_options("Audio")
            //
            ("no-sound", "Start volume set to 0 (audio still computed)")
            //
            ;
        options.add_options("Graphics")
            //
            ("gfx-level",
             "Override graphics API, eg. core:4:6, es:2:0",
             cxxopts::value<std::string>())
            //
            ("texture-pack",
             "Extra textures (heights, cone maps, model normals) from tools/blam/texture-bake",
             cxxopts::value<std::string>())
            //
            ("gfx-emulate",
             "Emulate certain device stereotype. Some limitations apply. "
             "Does not emulate surface render types. "
             "Will only include the compatible subset of extensions (foreign "
             "texture formats must be software-decoded). "
             "Available device types:\n"
             "PowerVR_SGX530\nMali400\nMaliG710\nAdreno540\nAdreno620\nWebGL_"
             "Mobile\nWebGL_Desktop",
             cxxopts::value<std::string>())
            //
            ("gfx-tex-resolution",
             "Range of 1-4 of texture quality, 4 is highest",
             cxxopts::value<int>())
            //
            ("gfx-lod-cap",
             "Most detailed model level allowed, 0 (full) to 4 (lowest)",
             cxxopts::value<int>())
            //
            ("gfx-depth-prepass",
             "Opaque geometry into depth first, 0 or 1 (default 1). Also "
             "COFFEE_DEPTH_PREPASS",
             cxxopts::value<int>())
            //
            ;
        options.add_options("Networking (shared)")
            //
            ("gateway",
             "webrtc-gateway, ws://host[:port] or wss://host[:port]: the join "
             "screen lists its servers, and a hosted game (--listen or the "
             "menus) registers with it so browser clients can be routed to it",
             cxxopts::value<std::string>())
            //
            ("spectate", "With --server, join as a spectator: watch only, unseen")
            //
            ("streamer-mode", "No chat, and other players shown as \"Player N\" (saved to the config)")
            //
            ("bots", "Server-side bots to add to a multiplayer game", cxxopts::value<int>())
            //
            ("bot-skill", "The bots' skill, 0 (easy) to 3 (legendary)", cxxopts::value<int>())
            //
            ("server-name", "With --listen, the name server lists show (default: the host player's)",
             cxxopts::value<std::string>())
            //
            ("password",
             "With --listen, the password clients must know to join; with "
             "--server, the one to prove (never sent, and only proven to a "
             "server whose key the address pins)",
             cxxopts::value<std::string>())
            //
            ("net-lag",
             "Simulated round-trip latency added to this process's packets, ms",
             cxxopts::value<libc_types::u32>())
            //
            ("net-jitter",
             "Simulated mean extra delay per packet, ms",
             cxxopts::value<libc_types::f32>())
            //
            ("net-loss",
             "Simulated packet loss in each direction, percent",
             cxxopts::value<libc_types::f32>());
        options.add_options("Networking (server)")
            //
            ("listen",
             "Interface to start a server on",
             cxxopts::value<std::string>())
            //
            ("max-clients",
             "With --listen, how many connections it takes (default 15)",
             cxxopts::value<libc_types::u32>())
            //
            ("gateway-server-id",
             "Server ID to register under with the --gateway",
             cxxopts::value<std::string>())
            //
            ("gateway-auth-key",
             "Path to the server's Ed25519 private key PEM, which signs its "
             "certificate and WebRTC metadata. Generated if the file does not "
             "exist. Without it, a server generates a key in memory each run",
             cxxopts::value<std::string>())
            //
            ("relay-only",
             "Always relay traffic, no peer-to-peer",
             cxxopts::value<bool>()->default_value("false"))
            //
            ("no-freecam",
             "Keep clients in their bodies: no free camera, and no forge",
             cxxopts::value<bool>()->default_value("false"));
        options.add_options("Networking (client)")
            //
            ("server",
             "Server to connect to on startup. Pass the join string the "
             "server prints, which carries its key so the connection is "
             "authenticated: ip:port#auth=ed25519:<key>, or "
             "ws://gateway#<id>;auth=ed25519:<key>. A blam:// link works too: "
             "blam://ip:port;auth=ed25519:<key> or blam://gateway#<id>;auth=...",
             cxxopts::value<std::string>())
            //
            ("server-key",
             "Ed25519 public key (base64) of the server named by --server. "
             "The connection then requires a certificate signed by that key, "
             "so nothing on the path can present its own. Not needed with a "
             "join string, which carries the key",
             cxxopts::value<std::string>());
        options.add_options("Game")(
            "difficulty",
            "Campaign difficulty: easy, normal, heroic or legendary (default normal)",
            cxxopts::value<std::string>())(
            "game-type",
            "Multiplayer game type a map given on the command line is played as, offline or "
            "hosting (a client plays the server's): slayer, ctf, oddball, juggernaut, koth, race",
            cxxopts::value<std::string>())(
            "game-variant",
            "A built-in variant instead, as the Xbox shell lists them: slayer, slayer_pro, oddball, "
            "reverse_tag, juggernaut, king, crazy_king, race, ctf, ctf_pro, ... (game/variants.h)",
            cxxopts::value<std::string>())(
            "ctf-flag-at-home",
            "Capture the flag: a capture needs the team's own flag at home (default false)",
            cxxopts::value<bool>())(
            "ctf-flag-must-reset",
            "Capture the flag: a taken flag only returns on its own, not when a teammate touches it",
            cxxopts::value<bool>())(
            "ctf-flag-return-time",
            "Capture the flag: seconds a dropped flag lies before it returns (default 60)",
            cxxopts::value<float>())(
            "game-option",
            "Sets a game type program global as it loads, name=value (repeatable): e.g. "
            "score_limit=5, capture_reach=1.5, multi_kill_seconds=4",
            cxxopts::value<std::vector<std::string>>())(
            "checkpoint",
            "Goes back to a checkpoint on disk once the map has loaded: a file, or `last` for the one F5 saved",
            cxxopts::value<std::string>())(
            "seed",
            "Seeds what decides play (AI, scripts, damage, spawns) so runs draw alike; "
            "a dummy plug may give \"seed\" instead. Without either, one is drawn",
            cxxopts::value<libc_types::u64>())(
            "film",
            "Plays a theater film back: its folder under <config>/films, or its film.json",
            cxxopts::value<std::string>())(
            "film-record",
            "Records a theater film from once the map has loaded; F8 starts and stops one in game",
            cxxopts::value<bool>());
        if constexpr(!compile_info::supports_command_line)
            options.add_options("Game")(
                "map", "Which map file to load", cxxopts::value<std::string>());
        auto& args = GetInitArgs();
        /* A link it was opened with names a server to join */
        for(size_t i = 1; i < args.size(); i++)
            if(is_server_link(args[i]) && !std::string_view(args[i - 1]).starts_with("--server"))
                args.insert(args.begin() + i++, "--server");
        arguments  = options.parse(args.size(), args.data());
        if(BaseArgParser::PerformDefaults(options, args) >= 0)
            return 0;
    }

#if !defined(COFFEE_EMSCRIPTEN) && !defined(COFFEE_WINDOWS)
    /* A film plays as the dummy plug it is */
    if(arguments.count("film"))
        ::setenv("DUMMY_PLUG_CONFIG", film::plug_of(arguments["film"].as<std::string>()).c_str(), 1);
#endif
    rq::runtime_queue::CreateNewQueue("Blam Graphics!").assume_value();
#if defined(FEATURE_ENABLE_Net)
    C_UNUSED(auto _ = Net::RegisterProfiling());
#endif

    comp_app::app_error app_ec;

    auto& e      = comp_app::createContainer();
    auto& loader = comp_app::configureDefaults(e);

    auto& window = loader.config<comp_app::WindowConfig>();
    window.flags = comp_app::window_flags_t::windowed |
                   comp_app::window_flags_t::resizable;
    if constexpr(compile_info::platform::is_emscripten)
        window.flags = comp_app::window_flags_t::resizable;
    auto& controller   = loader.config<comp_app::ControllerConfig>();

    auto const hdr = hdr_setting();
#if defined(SELECT_API_OPENGL)
    auto& glConfig        = loader.config<comp_app::GLConfig>();
    glConfig.swapInterval = 0;
    /* The surface is made before the settings load: HDR is asked for here */
    glConfig.hdr          = hdr.enabled;
    glConfig.hdr_headroom = hdr.headroom;
    if constexpr(compile_info::debug_mode || true)
    {
        glConfig.profile |= comp_app::GLConfig::Debug;
    }
#endif

    comp_app::addDefaults(e, *e.service<comp_app::AppLoader>(), app_ec);
    comp_app::AppContainer<BlamData<halo_version>>::addTo(
        e,
        [arguments, hdr](
            EntityContainer& e,
            BlamData<halo_version>& /*data*/,
            time_point const&) {
            ProfContext _(__FUNCTION__);

            e.register_subsystem_inplace<net::CurlNetStats>(
                net::create_curl_context());
            e.register_component_inplace<Actor>();
            e.register_component_inplace<AnimationPlayback>();
            e.register_component_inplace<Attachment>();
            e.register_component_inplace<BipedEquipment>();
            e.register_component_inplace<BipedStatus>();
            e.register_component_inplace<BspReference>();
            e.register_component_inplace<CameraLerp>();
            e.register_component_inplace<DebugDraw>();
            e.register_component_inplace<DepthInfo>();
            e.register_component_inplace<DrawState>();
            e.register_component_inplace<HeldObject>();
            e.register_component_inplace<Light>();
            e.register_component_inplace<MeshTrackingData>();
            e.register_component_inplace<Model>();
            e.register_component_inplace<MultiplayerSpawn>();
            e.register_component_inplace<NetworkInfo>();
            e.register_component_inplace<ObjectPhysics>();
            e.register_component_inplace<ObjectSpawn>();
            e.register_component_inplace<DeviceState>();
            e.register_component_inplace<PlayerCamera>();
            e.register_component_inplace<PlayerInfo>();
            e.register_component_inplace<PlayerInput>();
            e.register_component_inplace<Projectile>();
            e.register_component_inplace<PhysicsData>();
            e.register_component_inplace<ShaderData>();
            e.register_component_inplace<SoundEffects>();
            e.register_component_inplace<SubModel>();
            e.register_component_inplace<TriggerVolume>();
            e.register_component_inplace<Visibility>();
            e.register_component_inplace<WorldInfo>();

            e.register_subsystem_inplace<comp_app::FrameCounter>();
            auto& game_bus = e.register_subsystem_inplace<GameEventBus>();
            auto& journal  = e.register_subsystem_inplace<Journal>();
            if(journal.enabled())
            {
                auto type_stack =
                    std::make_shared<std::vector<GameEvent::EventType>>();
                /* Per-tick events are too many to be worth recording */
                auto const per_tick = [](GameEvent::EventType type) {
                    return type == GameEvent::Tick ||
                           type == GameEvent::PlayerTickInput;
                };
                game_bus.addEventData(
                    {0, [type_stack, per_tick](GameEvent& ev, const void*) {
                         if(!per_tick(ev.type))
                             type_stack->push_back(ev.type);
                     }});
                game_bus.addEventData(
                    {9999,
                     [&journal, type_stack, per_tick](GameEvent& ev, const void*) {
                         if(per_tick(ev.type))
                             return;
                         auto original = type_stack->back();
                         type_stack->pop_back();
                         nlohmann::json data{
                             {"event", magic_enum::enum_name(original)}};
                         if(ev.type != original)
                         {
                             if(ev.type == GameEvent::None)
                                 data["cancelled"] = true;
                             else
                                 data["became"] =
                                     magic_enum::enum_name(ev.type);
                         }
                         journal.record("game_event", std::move(data));
                     }});
            }
            e.register_subsystem_inplace<BlamFiles<halo_version>>();
            e.register_subsystem_inplace<LoadingStatus>();
            /* Before anything that binds what it keeps across checkpoints */
            auto& save = alloc_save_state(e);
            film::alloc_film_recorder(e, arguments.count("film-record") > 0);
            film::alloc_film_player(e, arguments.count("film") ? arguments["film"].as<std::string>() : std::string());
            {
                std::optional<libc_types::u64> seed;
                if(arguments.count("seed"))
                    seed = arguments["seed"].as<libc_types::u64>();
                else if(auto plug = platform::env::var("DUMMY_PLUG_CONFIG"))
                {
                    std::ifstream in(*plug);
                    auto const    config = nlohmann::json::parse(in, nullptr, false);
                    if(config.is_object() && config.contains("seed") && config["seed"].is_number_unsigned())
                        seed = config["seed"].get<libc_types::u64>();
                }
                cDebug("Game seed {}", alloc_game_random(e, seed).seed);
            }
            if(arguments.count("checkpoint"))
            {
                auto file = arguments["checkpoint"].as<std::string>();
                if(file == "last")
                    file = SaveState::checkpoint_path();
                save.load_file(file, SaveState::file_settle_frames);
            } else if(auto plug = platform::env::var("DUMMY_PLUG_CONFIG"))
            {
                /* A plug's own checkpoint, beside the plug file */
                std::ifstream in(*plug);
                auto const    config = nlohmann::json::parse(in, nullptr, false);
                if(config.is_object() && config.contains("checkpoint"))
                {
                    std::filesystem::path file = config["checkpoint"].get<std::string>();
                    if(file.is_relative())
                        file = std::filesystem::path(*plug).parent_path() / file;
                    save.load_file(file.string(), SaveState::file_settle_frames);
                }
            }

            alloc_resource_loader(e);
            alloc_occluder(e);
            alloc_physics(e);
            alloc_gameplay(e);
            alloc_animation_controller(e);
            alloc_impact_sounds(e);
            alloc_vehicle_sounds(e);
            alloc_projectiles(e);
            alloc_damage(e);
            alloc_game_mode(e);
            alloc_checkpoints(e);
            alloc_devices(e);
            alloc_effects(e);
            alloc_weapons(e);
            alloc_hud(e);
            alloc_chat_input(e);
            alloc_scripting(e);
            alloc_level_scripts(e);
            alloc_actors(e);
            alloc_bots(e);
            alloc_takeover(e);
#if defined(BLAM_DIMETER) || defined(BLAM_ELEGY)
            e.register_subsystem_inplace<world::GameItems>();
            e.register_subsystem_inplace<world::GameHud>();
            world::dispatch_map_loads(e);
            world::reset_players_between_games(e);
#endif
#if defined(BLAM_DIMETER)
            h2::alloc_h2(e);
#endif
#if defined(BLAM_ELEGY)
            h3::alloc_h3(e);
#endif
            setup_load_eventhandlers(e);
            alloc_camera_control(e);

            auto& params = e.register_subsystem_inplace<RenderingParameters>();
            if(arguments.contains("gfx-tex-resolution"))
                params.mipmap_bias = arguments["gfx-tex-resolution"].as<int>();
            else
                params.mipmap_bias = 0;
            if(arguments.contains("gfx-lod-cap"))
                params.lod_cap = static_cast<libc_types::u32>(
                    std::clamp(arguments["gfx-lod-cap"].as<int>(), 0, 4));
            /* Saves GPU shading at the cost of submitting the opaque BSP
             * twice; CPU-bound devices may do better without it */
            if(arguments.contains("gfx-depth-prepass"))
                params.depth_prepass = arguments["gfx-depth-prepass"].as<int>() != 0;
            else if(auto prepass = platform::env::var("COFFEE_DEPTH_PREPASS"))
                params.depth_prepass = prepass.value() != "0";

            auto& gfx  = e.register_subsystem_inplace<gfx::system>();
            auto  opts = [&arguments]() -> gleam::api::load_options_t {
                if(arguments.contains("gfx-emulate"))
                {
                    auto target = arguments["gfx-emulate"].as<std::string>();
                    if(target == "PowerVR_SGX530")
                        return gfx::emulation::img::powervr_sgx530_bbb();
                    else if(target == "Mali400")
                        return gfx::emulation::arm::mali_400mp();
                    else if(target == "MaliG710")
                        return gfx::emulation::arm::mali_g710();
                    else if(target == "Adreno320")
                        return gfx::emulation::qcom::adreno_320();
                    else if(target == "Adreno540")
                        return gfx::emulation::qcom::adreno_540();
                    else if(target == "Adreno620")
                        return gfx::emulation::qcom::adreno_620();
                    else if(target == "WebGL_Mobile")
                        return gfx::emulation::webgl::mobile();
                    else if(target == "WebGL_Desktop")
                        return gfx::emulation::webgl::desktop();
                    else
                        Throw(
                            std::out_of_range(
                                "option given to --gfx-emulate no valid"));
                }
                if(arguments.contains("gfx-level"))
                {
                    auto level     = arguments["gfx-level"].as<std::string>();
                    auto split     = level.find(":");
                    auto profile   = level.substr(0, split);
                    auto ver_full  = level.substr(split + 1);
                    /* es:2:0 or es:2.0 */
                    auto ver_split = ver_full.find_first_of(":.");
                    auto major     = std::stoi(ver_full.substr(0, ver_split));
                    auto minor     = std::stoi(ver_full.substr(ver_split + 1));
                    return gleam::api::load_options_t{
                        // Shift version into 0xXY0 format
                         .api_version = (major << 8) | (minor << 4),
                         .api_type    = profile == "es" ? gfx::api_type_t::es
                                                        : gfx::api_type_t::core,
                    };
                }
                /* Chosen in the settings; taken back below if there is none */
                if(legacy_renderer_setting())
                    return gleam::api::load_options_t{
                        .api_version = 0x200,
                        .api_type    = gfx::api_type_t::es,
                    };
                return {};
            }();
            auto load_error = gfx.load(e, opts);
            if(load_error && opts.api_version == 0x200 && !arguments.contains("gfx-level") &&
               !arguments.contains("gfx-emulate"))
            {
                cWarning("No GL ES 2 context for the legacy renderer, using the default");
                load_error = gfx.load(e, {});
            }

            if(load_error)
            {
                cWarning(
                    "Failed to initialize gfx::api: {0}",
                    magic_enum::enum_name(load_error.value()));
                return;
            }

            gfx.collect_info(*e.service<comp_app::AppInfo>());

            gfx.debug().enable();
            gfx.debug().add_callback([](gfx::group::debug_severity sev,
                                        std::string_view const&    msg) {
                if(sev == gfx::group::debug_severity::notification)
                    return;
                cDebug("GL: {0}", msg);
            });
            cDebug("GL version: {0} {1}", gfx.api_name(), gfx.api_version());
            {
                auto size = e.service<comp_app::Windowing>()->size();
                cDebug("Window size: {0}x{1}", size.w, size.h);
            }
            cDebug("GL extensions: {0}", gfx.extensions());

            // This throws silly consteval bs now?
            // cDebug(
            //     "Buffer budget: {1} MB",
            //     memory_budget(gfx.workarounds()).grand_total() / 1024 / 1024);

#if defined(FEATURE_ENABLE_OAF)
            if(!arguments.count("no-sound"))
            {
                auto& snd = e.register_subsystem_inplace<oaf::system>();
                if(auto error = snd.load(e))
                {
                    cWarning("Failed to load audio: {}", error.value());
                    if(auto error = snd.load(e, oaf::system::dummy()))
                    {
                        cWarning(
                            "Failed to load audio dummy: {}", error.value());
                        return;
                    }
                }
                /* Clamped: no louder than its tag within the minimum distance */
                snd.set_distance_model(oaf::api::exponential, true);
                snd.collect_info(*e.service<comp_app::AppInfo>());
            }
#endif
            /* Map reads, Halo 2 cache reads, the server list and Discord */
            auto* background_worker = rq::runtime_queue::CreateNewThreadQueue("Background Worker").value();
#if defined(FEATURE_ENABLE_DiscordLatte)
            using namespace net::url_literals;
            auto& discord = e.register_subsystem_inplace<discord::Subsystem>(
                background_worker,
                discord::DiscordOptions("1194446879027646576"));
            discord.start();

            discord.on_started<bool>(
                [&e](discord::Subsystem& discord) {
                    discord.game().put(
                        discord::DiscordGameDelegate::Builder(
                            "Blam!",
                            "Gaming",
                            "https://assetsio.reedpopcdn.com/"
                            "digitalfoundry-2021-halo-combat-evolved-season-7-"
                            "master-chief-collection-1622735120728.jpg?width="
                            "1600&"
                            "height=900&fit=crop&quality=100&format=png&enable="
                            "upscale&auto=webp"_https));
                    discord.presence().put({
                        .partyId    = "16420",
                        .curPlayers = 1,
                        .maxPlayers = 16,
                        .spectate =
                            {
                                .secret = "",
                            },
                        .join =
                            {
                                .secret = "poopy",
                            },
                    });
                    discord.presence().putState("Campaign");
                    auto handler = [&discord](
                                       GameEvent&, ServerStateUpdate* update) {
                        platform::online::PartyDescUpdate data;
                        switch(update->type)
                        {
                        case ServerStateUpdate::PlayerCount:
                            cDebug(
                                "Player count update: {}", update->num_field);
                            data.curPlayers = update->num_field;
                            break;
                        case ServerStateUpdate::PlayerMaxCount:
                            data.maxPlayers = update->num_field;
                            break;
                        case ServerStateUpdate::ServerName:
                            discord.presence().putState(
                                std::string(update->string_field.str()));
                            return;
                        default:
                            return;
                        }
                        discord.presence().update(std::move(data));
                    };
                    auto& gbus = e.subsystem_cast<GameEventBus>();
                    gbus.addEventFunction<ServerStateUpdate>(
                        0, std::move(handler));
                    gbus.addEventFunction<ServerJoinInfo>(
                        0, [&discord](GameEvent&, ServerJoinInfo* join) {
                            // set join info
                            platform::online::PartyDescUpdate data;
                            data.partyId     = join->server_id.str();
                            data.join.secret = join->secret.str();
                            discord.presence().update(std::move(data));
                        });
                    gbus.addEventFunction<MapLoadFinishedEvent<halo_version>>(
                        0,
                        [&discord](
                            GameEvent&,
                            MapLoadFinishedEvent<halo_version>* load) {
                            discord.presence().putState(load->map_title);
                        });
                    return false;
                },
                []() {
                    cDebug("No Discord today :(");
                    return false;
                });
#endif

            auto& sound_cache =
                e.register_subsystem_inplace<SoundCache<halo_version>>(
#if defined(FEATURE_ENABLE_OAF)
                    [arguments, &e] -> oaf::system* {
                        if(arguments.count("no-sound"))
                            return nullptr;
                        return &e.subsystem_cast<oaf::system>();
                    }()
#else
                    nullptr
#endif
                );
            alloc_sound_system(e, arguments.count("no-sound") ? false : true);
#if defined(BLAM_DIMETER)
            h2::alloc_h2_sound(
                e,
#if defined(FEATURE_ENABLE_OAF)
                arguments.count("no-sound")
                    ? nullptr
                    : static_cast<oaf::api*>(&e.subsystem_cast<oaf::system>())
#else
                nullptr
#endif
            );
#endif
#if defined(BLAM_ELEGY)
            h3::alloc_h3_sound(
                e,
#if defined(FEATURE_ENABLE_OAF)
                arguments.count("no-sound")
                    ? nullptr
                    : static_cast<oaf::api*>(&e.subsystem_cast<oaf::system>())
#else
                nullptr
#endif
            );
#endif

            {
                auto& sound_pref = e.subsystem_cast<SoundPreferences>();
                sound_pref.master_volume =
                    arguments.count("no-sound") > 0 ? 0.f : 1.f;
#if defined(FEATURE_ENABLE_OAF)
                auto const& sound_features = e.subsystem_cast<oaf::system>().features();
                sound_pref.tone_controls   = sound_features.efx && sound_features.efx_sends >= 3;
#endif
            }

            {
                auto& bitm_cache =
                    e.register_subsystem_inplace<BitmapCache<halo_version>>(
                        &gfx, &params);
                auto& shader_cache =
                    e.register_subsystem_inplace<ShaderCache<halo_version>>(
                        std::ref(bitm_cache));
                auto& textures = e.register_subsystem_inplace<TexturePack>();
                if(auto pack = arguments.as_optional<std::string>("texture-pack"))
                    textures.url = offline_maps::map_url(*pack);
                shader_cache.textures = &textures;
                bitm_cache.textures   = &textures;
                bool const snorm8_normals =
                    !gfx.feature_info().vertex.vertex_attrib_i_pointer;
                auto& model_cache =
                    e.register_subsystem_inplace<ModelCache<halo_version>>(
                        std::ref(bitm_cache), std::ref(shader_cache), &gfx);
                model_cache.snorm8_normals = snorm8_normals;
                e.register_subsystem_inplace<DebugMarkers>().enabled =
                    &e.subsystem_cast<RenderingParameters>().debug_markers;
                auto& bsp_cache =
                    e.register_subsystem_inplace<BSPCache<halo_version>>(
                        std::ref(bitm_cache),
                        std::ref(shader_cache),
                        std::ref(sound_cache),
                        e.service<comp_app::EventBus<SoundEvent>>());
                bsp_cache.snorm8_normals = snorm8_normals;
                auto& font_cache =
                    e.register_subsystem_inplace<FontCache<halo_version>>(&gfx);
                e.register_subsystem_inplace<UIElementCache<halo_version>>(
                    std::ref(bitm_cache), std::ref(font_cache));
            }

            if(auto window = e.service<comp_app::WindowInfo>())
            {
                window->setName("Blam!");
            }

            {
#if defined(COFFEE_ANDROID)
                using android::app_info;
                const bool use_touch =
                    app_info().device_type() == app_info::device_type_t::phone;
#else
                const bool use_touch =
                    platform::info::device::variant() == platform::info::DevicePhone;
#endif
                if(use_touch)
                    create_touch_overlay(e);
            }
            install_imgui_widgets(e, [](Url const&) {});
            create_resources(e, background_worker);
            e.subsystem_cast<gfx::system>().set_program_cache(
                *platform::url::constructors::MkUrl("programs", RSCA::CachedFile));
            alloc_loading_screen(e);
            {
#if defined(COFFEE_ANDROID)
                /* One shader can take longer than Android waits for an answer */
                android::input_hold hold;
#endif
                create_shaders(e);
            }
            set_resource_labels(e);
            alloc_renderer(e);
#ifndef DISABLE_GAMEPLAY_RENDERERS
            alloc_easter_eggs(e, !arguments.count("no-sound"));
#endif
            {
                auto& network       = e.register_subsystem_inplace<NetworkConfig>();
                network.gateway_url = arguments.count("gateway") ? arguments["gateway"].as<std::string>() : saved_gateway();
                /* Its web address works as well; hosting registers over the websocket */
                for(auto [from, to] : {std::pair{"https://", "wss://"}, std::pair{"http://", "ws://"}})
                    if(network.gateway_url.starts_with(from))
                        network.gateway_url = to + network.gateway_url.substr(std::string_view(from).size());
                /* Without one, the gateway assigns it */
                if(arguments.count("gateway-server-id"))
                    network.gateway_server_id = arguments["gateway-server-id"].as<std::string>();
                if(arguments.count("gateway-auth-key"))
                    network.gateway_auth_key = arguments["gateway-auth-key"].as<std::string>();
            }
            alloc_ui_system(e);
            alloc_profile_provider(e);
            alloc_game_types(e);
            alloc_game_setup_provider(e);
            alloc_game_types_provider(e);
#if defined(FEATURE_ENABLE_Net)
            alloc_server_browser(e, e.subsystem_cast<NetworkConfig>().gateway_url, background_worker);
#endif
            /* The server decides the game; a client is told it */
            if(arguments.count("game-type") && !arguments.count("server"))
            {
                using game_type_t = GameSetup::game_type_t;
                auto const name   = arguments["game-type"].as<std::string>();
                auto&      setup  = e.subsystem_cast<GameSetup>();
                setup.game_type   = name == "ctf"                                ? game_type_t::ctf
                                    : name == "oddball" || name == "juggernaut" ? game_type_t::oddball
                                    : name == "koth"                            ? game_type_t::koth
                                    : name == "race"                            ? game_type_t::race
                                    : name == "infection"                       ? game_type_t::infection
                                                                                 : game_type_t::slayer;
                /* Juggernaut is one of Oddball's ball types */
                if(name == "juggernaut")
                    setup.options.emplace_back("ball_type", "2");
            }
            if(arguments.count("difficulty"))
            {
                auto const name = arguments["difficulty"].as<std::string>();
                constexpr std::array<std::string_view, 4> levels{"easy", "normal", "heroic", "legendary"};
                if(auto it = std::find(levels.begin(), levels.end(), name); it != levels.end())
                    e.subsystem_cast<GameSetup>().difficulty = static_cast<u16>(it - levels.begin());
                else
                    cWarning("Unknown difficulty {}", name);
            }
            if(arguments.count("game-variant") && !arguments.count("server"))
            {
                auto const name = arguments["game-variant"].as<std::string>();
                auto const& saved = e.subsystem_cast<GameTypes>().saved;
                auto const  custom = std::ranges::find(saved, utf8::utf8to16(name), &gametypes::game_type::name);
                if(auto index = variants::find(name))
                    variants::apply(e.subsystem_cast<GameSetup>(), *index);
                else if(custom != saved.end())
                    gametypes::apply(e.subsystem_cast<GameSetup>(), *custom, static_cast<libc_types::u16>(custom - saved.begin()));
                else
                    cWarning("Unknown game variant {}", name);
            }
            if(arguments.count("ctf-flag-at-home"))
                e.subsystem_cast<GameSetup>().ctf_flag_at_home = arguments["ctf-flag-at-home"].as<bool>();
            if(arguments.count("ctf-flag-must-reset"))
                e.subsystem_cast<GameSetup>().ctf_flag_must_reset = arguments["ctf-flag-must-reset"].as<bool>();
            if(arguments.count("game-option"))
                for(auto const& option : arguments["game-option"].as<std::vector<std::string>>())
                    if(auto const eq = option.find('='); eq != std::string::npos)
                        e.subsystem_cast<GameSetup>().options.emplace_back(option.substr(0, eq), option.substr(eq + 1));
            if(arguments.count("ctf-flag-return-time"))
                e.subsystem_cast<GameSetup>().ctf_flag_return_time = arguments["ctf-flag-return-time"].as<float>();
            alloc_objective_provider(e);
            alloc_networking(
                e,
                arguments.count("gateway-auth-key")
                    ? arguments["gateway-auth-key"].as<std::string>()
                    : std::string(),
                background_worker);
            alloc_ticks(e);
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
            /* Network scenarios script both ends on session time */
            e.subsystem_cast<comp_app::AppLoader>()
                .config<comp_app::dummy_plug::Config>()
                .session_clock = [&net = e.subsystem_cast<NetworkState>()]()
                -> std::optional<compo::clock::duration> {
                using namespace std::chrono;
                auto const origin = net.session_origin_us.load();
                if(origin == 0)
                    return std::nullopt;
                return microseconds(
                    duration_cast<microseconds>(
                        steady_clock::now().time_since_epoch())
                        .count() -
                    origin);
            };
            /* Input recordings are stamped by tick */
            {
                auto& plug = e.subsystem_cast<comp_app::AppLoader>()
                                 .config<comp_app::dummy_plug::Config>();
                plug.ticks_per_second = TickClock::rate;
                plug.tick_clock       = [&clock = e.subsystem_cast<TickClock>()]()
                    -> std::optional<libc_types::u64> { return clock.simulated(); };
                /* Plug time is the frame clock's */
                plug.tick_round = [&clock = e.subsystem_cast<TickClock>()](
                                      compo::clock::duration at) -> compo::clock::duration {
                    using std::chrono::microseconds;
                    libc_types::i64 const abs =
                        std::chrono::duration_cast<microseconds>(at).count();
                    libc_types::i64 const past = std::max<libc_types::i64>(abs - clock.origin_us(), 0);
                    libc_types::i64 const next = (past + TickClock::tick_us - 1) / TickClock::tick_us * TickClock::tick_us;
                    return at + microseconds(next - past);
                };
            }
#endif
#if defined(BLAM_CURSED_ENABLED)
            cursed::setup_cursed_loaders(e);
#endif
            alloc_forge_controller(e);
            alloc_player_controller(e);
            alloc_view_kick(e);

            {
                auto& postproc = e.subsystem_cast<PostProcessParameters>();
#if defined(SELECT_API_OPENGL)
                postproc.hdr_test = hdr.test_pattern ? 1 : 0;
                if(auto const& gl = e.subsystem_cast<comp_app::AppLoader>().config<comp_app::GLConfig>(); gl.hdr_active)
                {
                    postproc.hdr_headroom   = hdr.headroom;
                    postproc.hdr_highlights = hdr.highlights;
                    postproc.hdr_sky        = hdr.sky;
                    postproc.hdr_flares     = hdr.flares;
                    postproc.hdr_effects    = hdr.effects;
                    cDebug("HDR: highlights up to {}x SDR white", hdr.headroom);
                }
#endif
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
                auto& dummy = e.subsystem_cast<comp_app::AppLoader>()
                    .config<comp_app::dummy_plug::Config>();
                if(!dummy.enabled)
                    postproc.forge_overlay = true;
#else
                postproc.forge_overlay = true;
#endif
                /* Each game's colour handling, set as its map starts loading;
                 * Halo 1's own settings are kept while another game's map is up */
                struct colour_t
                {
                    f32  exposure, gamma;
                    bool auto_expose, tonemap;
                };
                struct state_t
                {
                    colour_t            halo1;
                    MapGameEvent::game_t last{MapGameEvent::halo1};
                };
                auto state = std::make_shared<state_t>();
                e.subsystem_cast<GameEventBus>().addEventFunction<MapGameEvent>(
                    0, [&e, state](GameEvent&, MapGameEvent* map) {
                        auto& post = e.subsystem_cast<PostProcessParameters>();
                        if(state->last == MapGameEvent::halo1)
                            state->halo1 = {post.exposure, post.gamma, post.auto_expose, post.tonemap};
                        state->last = map->game;
                        if(map->game == MapGameEvent::halo2)
                        {
                            /* Halo 2's colours want no Halo 1 tonemap: shown as authored */
                            post.exposure    = 1.f;
                            post.gamma       = 1.f;
                            post.auto_expose = false;
                            post.tonemap     = false;
                        } else
                        {
                            post.exposure    = state->halo1.exposure;
                            post.gamma       = state->halo1.gamma;
                            post.auto_expose = state->halo1.auto_expose;
                            post.tonemap     = state->halo1.tonemap;
                        }
                        /* Halo 3 renders linear HDR for its own tone curve */
                        post.tone_curve = map->game == MapGameEvent::halo3 ? 1 : 0;
                    });
            }

            using namespace ::platform::url::constructors;

            /* Figure out if have a map to load OR what's the map directory */
            Url map_filename;
            Url map_dir;

            map_filename = MkUrl(
                compile_info::supports_command_line
                    ? (arguments.unmatched().size() >=
                               (compile_info::implicit_resource_dir ? 1 : 2)
                           ? arguments.unmatched().at(
                                 compile_info::implicit_resource_dir ? 0 : 1)
                           : ".")
                : arguments.count("map")
                    ? offline_maps::resolve(arguments["map"].as<std::string>())
                    : ".",
                compile_info::supports_command_line ? RSCA::SystemFile
                                                    : RSCA::AssetFile);
            /* Maps uploaded with BlamMapUpload only exist in OPFS, so
             * loads under /maps never go to the network. Without
             * ?map=, boot this game version's uploaded ui.map if there is
             * one, instead of fetching the bundled one. */
            offline_maps::register_storage();

            bool map_was_selected{false};
            /* A folder picked on an earlier run (Android): its menu */
            if constexpr(compile_info::platform::is_android)
                if(auto* picker = e.service<comp_app::FilePicker>(); picker && !arguments.count("map"))
                    if(auto picked = picker->poll())
                    {
                        map_filename     = MkSysUrl(*picked + "/ui.map");
                        map_was_selected = true;
                    }
            if(!compile_info::supports_command_line && !arguments.count("map") && !map_was_selected)
                if(auto offline = offline_maps::default_map())
                {
                    map_filename = MkUrl(*offline, RSCA::AssetFile);
                    map_was_selected = true;
                }
            /* A remote directory cannot be stat'ed: on web, ?map= naming no
             * .map file is the directory maps are loaded from */
            const bool map_dir_given = !compile_info::supports_command_line &&
                                       arguments.count("map") &&
                                       !map_filename.internUrl.ends_with(".map");
            if(map_dir_given)
            {
                while(map_filename.internUrl.size() > 1 &&
                      map_filename.internUrl.ends_with('/'))
                    map_filename.internUrl.pop_back();
                map_dir          = map_filename;
                map_filename     = {};
                map_was_selected = true;
            } else if(auto info = platform::file::file_info(map_filename);
                      info.has_value())
            {
                if(info.value().mode == platform::file::mode_t::directory)
                {
                    map_dir      = map_filename;
                    map_filename = {};
                    /* Asked for over the config's */
                    map_was_selected = compile_info::supports_command_line &&
                                       arguments.unmatched().size() >=
                                           (compile_info::implicit_resource_dir ? 1 : 2);
                } else if(info.value().mode == platform::file::mode_t::file)
                {
                    map_dir =
                        map_filename.path().dirname().url(map_filename.flags);
                }
            } else
            {
                map_dir = map_filename.path().dirname().url(map_filename.flags);
            }

            auto& gbus = e.subsystem_cast<GameEventBus>();

            e.subsystem_cast<BlamFiles<halo_version>>().map_directory = map_dir;

            {
                auto& sim = e.subsystem_cast<NetworkState>().simulation;
                if(arguments.count("net-lag"))
                    sim.lag_ms = arguments["net-lag"].as<libc_types::u32>();
                if(arguments.count("net-jitter"))
                    sim.jitter_ms = arguments["net-jitter"].as<libc_types::f32>();
                if(arguments.count("net-loss"))
                    sim.loss_pct = arguments["net-loss"].as<libc_types::f32>();
            }

            if(arguments.count("server"))
            {
                /* When we're a client, skip trying to load a map on startup */
                GameEvent              event{GameEvent::MapRequestListing};
                MapRequestListingEvent request{};
                gbus.inject(event, &request);
                event = {GameEvent::ServerConnect};
                ServerConnectEvent connect{
                    .type   = ServerConnectEvent::Server,
                    .remote = arguments["server"].as<std::string>(),
                };
                connect.relay_only = arguments["relay-only"].as<bool>();
                connect.spectator  = arguments.count("spectate") > 0;
                if(arguments.count("password"))
                    connect.password = arguments["password"].as<std::string>();
                if(arguments.count("server-key"))
                    connect.server_public_key =
                        arguments["server-key"].as<std::string>();
                gbus.inject(event, &connect);
            } else
            {
                GameEvent    event{GameEvent::MapLoadStart};
                MapLoadEvent load{
                    .directory = map_dir,
                };
                if(map_filename.valid())
                {
                    load.file = map_filename;
                    map_was_selected = true;
                } else
                    load.file = map_dir_given ? map_dir / "ui.map"
                                              : MkUrl("ui.map", RSCA::AssetFile);
                gbus.inject(event, &load);

                if(arguments.count("listen"))
                {
                    GameEvent          event{GameEvent::ServerConnect};
                    ServerConnectEvent connect{
                        .type   = ServerConnectEvent::Listen,
                        .remote = arguments["listen"].as<std::string>(),
                    };
                    connect.relay_only    = arguments["relay-only"].as<bool>();
                    connect.allow_freecam = !arguments["no-freecam"].as<bool>();
                    if(arguments.count("password"))
                        connect.password = arguments["password"].as<std::string>();
                    if(arguments.count("server-name"))
                        connect.server_name = arguments["server-name"].as<std::string>();
                    if(arguments.count("max-clients"))
                        connect.max_clients = arguments["max-clients"].as<libc_types::u32>();
                    e.subsystem_cast<NetworkConfig>().register_with_gateway(connect);
                    gbus.inject(event, &connect);
                }
            }

            setup_config(e, map_was_selected);
            /* An explicit --gateway (empty clears it) is remembered */
            if(arguments.count("gateway"))
                save_settings(e);
            if(arguments.count("streamer-mode"))
                e.subsystem_cast<ChatState>().streamer_mode = true;
            if(arguments.count("bots"))
                e.subsystem_cast<GameSetup>().bots = static_cast<u16>(std::clamp(arguments["bots"].as<int>(), 0, 255));
            if(arguments.count("bot-skill"))
                e.subsystem_cast<GameSetup>().bot_skill = static_cast<u16>(std::clamp(arguments["bot-skill"].as<int>(), 0, 3));
            if(arguments["relay-only"].as<bool>())
                e.subsystem_cast<NetworkConfig>().relay_only = true;

#if defined(COFFEE_EMSCRIPTEN) && defined(FEATURE_ENABLE_Net)
            platform::env::set_var("COFFEE_REPORT_URL", EMBEDDED_REPORT_URL);
            Net::ProfilingExport();
#endif
        },
        [](EntityContainer&,
           BlamData<halo_version>&,
           time_point const&,
           duration const&) {
            /* Players are driven by the PlayerController subsystem */
        },
        [](EntityContainer&, BlamData<halo_version>&, time_point const&) {

        });

    return comp_app::ExecLoop<comp_app::BundleData>::exec(e);
}

COFFEE_APPLICATION_MAIN_CUSTOM(blam_main, 0x1 | 0x2)
