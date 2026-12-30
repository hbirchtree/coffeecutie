/* BlamGraphics on the GameCube: graphics.cpp's setup with a GX renderer, pads
 * and GX audio, and none of GL. Joins the server in gateway.txt, if there is one */
#include "gx/faults.h"
#include "gx/gateway_link.h"
#include "gx/map_window.h"
#include "gx/renderer.h"

#include "ai/actors.h"
#include "ai/takeover.h"
#include "animation/animation_controller.h"
#include "audio/impact_sounds.h"
#include "audio/sounds.h"
#include "audio/vehicle_sounds.h"
#include "caching/caching.h"
#include "caching/resource_creation.h"
#include "combat/damage.h"
#include "combat/projectiles.h"
#include "combat/weapons.h"
#include "components.h"
#include "data.h"
#include "game/bots.h"
#include "game/checkpoint.h"
#include "game/game_mode.h"
#include "game/game_types.h"
#include "game/random.h"
#include "game/save_state.h"
#include "journal.h"
#include "loading/blam_files.h"
#include "loading/loading.h"
#include "loading/map_loading.h"
#include "network/networking.h"
#include "physics.h"
#include "player/camera_control.h"
#include "player/gameplay.h"
#include "player/player_controller.h"
#include "player/view_kick.h"
#include "render/effects.h"
#include "render/occluder.h"
#include "render/performance.h"
#include "render/texture_pack.h"
#include "scripting/script_component.h"
#include "selected_version.h"
#include "ticks.h"
#include "ui/chat_input.h"
#include "ui/hud.h"
#include "ui/ui.h"
#include "ui/ui_caching.h"
#include "ui/ui_game_setup.h"
#include "ui/ui_profile.h"
#include "world/devices.h"
#include "world/game_items.h"

#include <oaf/api_system.h>
#include <coffee/comp_app/app_main.h>
#include <coffee/comp_app/app_wrap.h>
#include <coffee/comp_app/fps_counter.h>
#include <coffee/comp_app/bundle.h>
#include <coffee/core/CApplication>
#include <coffee/core/task_queue/task.h>

using namespace platform::url::constructors;

template<typename... T>
static void add_components(compo::EntityContainer& e)
{
    (e.register_component_inplace<T>(), ...);
}

static void setup_game(compo::EntityContainer& e, std::string const& map)
{
    add_components<
        Actor, AnimationPlayback, Attachment, BipedEquipment, BipedStatus, BspReference, CameraLerp, DebugDraw,
        DepthInfo, DrawState, HeldObject, Light, MeshTrackingData, Model, MultiplayerSpawn, NetworkInfo, ObjectPhysics,
        ObjectSpawn, DeviceState, PlayerCamera, PlayerInfo, PlayerInput, Projectile, PhysicsData, ShaderData,
        SoundEffects, SubModel, TriggerVolume, Visibility, WorldInfo>(e);

    e.register_subsystem_inplace<comp_app::FrameCounter>();
    e.register_subsystem_inplace<GameEventBus>();
    e.register_subsystem_inplace<Journal>();
    e.register_subsystem_inplace<BlamFiles<halo_version>>();
    e.register_subsystem_inplace<LoadingStatus>();
    e.register_subsystem_inplace<world::GameItems>();
    e.register_subsystem_inplace<TexturePack>();
    alloc_save_state(e);
    alloc_game_random(e, std::nullopt);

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
    alloc_actors(e);
    alloc_bots(e);
    alloc_takeover(e);
    gx::alloc_map_staging(e);
    setup_load_eventhandlers(e);
    alloc_camera_control(e);
    gx::report_memory("systems");

    auto& params       = e.register_subsystem_inplace<RenderingParameters>();
    params.mipmap_bias = 0;
    auto& gfx          = e.register_subsystem_inplace<gfx::system>();

    auto& audio = e.register_subsystem_inplace<oaf::system>();
    audio.load();
    audio.set_distance_model(oaf::api::inverse);
    auto& sound_cache = e.register_subsystem_inplace<SoundCache<halo_version>>(&audio);
    alloc_sound_system(e, true);

    auto& bitm_cache   = e.register_subsystem_inplace<BitmapCache<halo_version>>(&gfx, &params);
    auto& shader_cache = e.register_subsystem_inplace<ShaderCache<halo_version>>(std::ref(bitm_cache));
    e.register_subsystem_inplace<ModelCache<halo_version>>(std::ref(bitm_cache), std::ref(shader_cache), &gfx);
    e.register_subsystem_inplace<DebugMarkers>().enabled = &params.debug_markers;
    e.register_subsystem_inplace<BSPCache<halo_version>>(
        std::ref(bitm_cache), std::ref(shader_cache), std::ref(sound_cache),
        e.service<comp_app::EventBus<SoundEvent>>());
    auto& font_cache = e.register_subsystem_inplace<FontCache<halo_version>>(&gfx);
    e.register_subsystem_inplace<UIElementCache<halo_version>>(std::ref(bitm_cache), std::ref(font_cache));

    /* There is one core: what would run in the background takes its turn here */
    auto* queue = rq::runtime_queue::GetCurrentQueue().value();
    create_resources(e, queue);
    alloc_frame_pressure(e);
    gx::alloc_renderer(e);
    e.register_subsystem_inplace<NetworkConfig>();
    alloc_ui_system(e);
    alloc_profile_provider(e);
    alloc_game_types(e);
    alloc_game_setup_provider(e);
    alloc_game_types_provider(e);
    alloc_objective_provider(e);
    alloc_networking(e, {}, queue);
    gx::link::alloc_link(e);
    alloc_ticks(e);
    alloc_player_controller(e);
    alloc_view_kick(e);
    gx::report_memory("caches");

    auto const file = MkUrl(map, semantic::RSCA::AssetFile);
    auto const dir  = file.path().dirname().url(file.flags);
    e.subsystem_cast<BlamFiles<halo_version>>().map_directory = dir;

    if(auto line = Coffee::Resource(dir / "gateway.txt"); Coffee::FileExists(line))
    {
        auto const text = C_OCAST<semantic::BytesConst>(line);
        gx::link::configure(std::string(reinterpret_cast<char const*>(text.data), text.size));
    }
    if(auto const server = gx::link::server())
    {
        GameEvent              event{GameEvent::MapRequestListing};
        MapRequestListingEvent request{};
        e.subsystem_cast<GameEventBus>().inject(event, &request);
        event = {GameEvent::ServerConnect};
        ServerConnectEvent connect{.type = ServerConnectEvent::Server, .remote = *server};
        e.subsystem_cast<GameEventBus>().inject(event, &connect);
        return;
    }
    GameEvent    event{GameEvent::MapLoadStart};
    MapLoadEvent load{.directory = dir, .file = file};
    e.subsystem_cast<GameEventBus>().inject(event, &load);
}

/* Throw() nests the exception in one saying where it came from */
static void report(std::exception const& ex)
{
    fmt::print("BlamGraphics stopped: {}\n", ex.what());
    try
    {
        std::rethrow_if_nested(ex);
    } catch(std::exception const& cause)
    {
        report(cause);
    }
}

i32 blam_main(i32 argc, char** argv)
{
    gx::log_faults();
    std::string map = "ui.map";
    for(i32 i = 1; i + 1 < argc; i++)
        if(argv[i] && std::string_view(argv[i]) == "--map")
            map = argv[i + 1];

    try
    {
        rq::runtime_queue::CreateNewQueue("BlamGraphics").assume_value();
        comp_app::app_error ec;
        auto&               e = comp_app::createContainer();
        comp_app::configureDefaults(e);
        comp_app::addDefaults(e, *e.service<comp_app::AppLoader>(), ec);

        comp_app::AppContainer<BlamData<halo_version>>::addTo(
            e,
            [map](compo::EntityContainer& e, BlamData<halo_version>&, compo::time_point const&) { setup_game(e, map); },
            [](compo::EntityContainer&, BlamData<halo_version>&, compo::time_point const&, compo::duration const&) {},
            [](compo::EntityContainer&, BlamData<halo_version>&, compo::time_point const&) {});
        return comp_app::ExecLoop<comp_app::BundleData>::exec(e);
    } catch(std::exception const& ex)
    {
        report(ex);
        return 1;
    }
}

COFFEE_APPLICATION_MAIN(blam_main)
