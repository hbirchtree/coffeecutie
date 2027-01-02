#include "player_spawn.h"

#include "loading/blam_files.h"
#include "physics.h"
#include "selected_version.h"

void update_camera_aspect(compo::EntityContainer& e);

namespace world {

PlayerInfo* ensure_local_player(compo::EntityContainer& container)
{
    for([[maybe_unused]] auto const& p : container.select<PlayerInfo>())
        return nullptr;
    auto ref = container.create_entity(shared_recipes::player_recipe);
    for(size_t frame = 0; frame < Visibility::type::frame_count_v; frame++)
        container.get_at<Visibility>(ref.id(), frame)->skip_render_for = 0;
    auto& info      = ref.get<PlayerInfo>();
    info.player_idx = 0;
    info.seat_idx   = 0;
    auto& camera    = ref.get<PlayerCamera>();
    camera.keyboard.enabled = true;
    camera.controller.index = 0;
    return &info;
}

void reset_players_between_games(compo::EntityContainer& container)
{
    auto last = std::make_shared<MapGameEvent::game_t>(MapGameEvent::halo1);
    container.subsystem_cast<GameEventBus>().addEventFunction<MapGameEvent>(
        0, [&container, last](GameEvent&, MapGameEvent* map) {
            bool const back_to_halo1 = map->game == MapGameEvent::halo1 && *last != MapGameEvent::halo1;
            *last                    = map->game;
            if(!back_to_halo1)
                return;
            for(auto entity : container.select<PlayerInfo>())
            {
                auto& info = entity.get<PlayerInfo>();
                if(info.is_remote())
                    continue;
                info.mode.physics = false;
                info.biped        = {};
            }
        });
}

void move_players(compo::EntityContainer& e)
{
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
}

void place_local_cameras(
    compo::EntityContainer& container, Vecf3 const& position, f32 yaw, PlayerInfo::biped_shape_t const* unit)
{
    static const glm::mat3 bsp_basis_inv{{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};
    for(auto entity : container.select<PlayerCamera, PlayerInfo, PlayerInput>())
    {
        auto [cam, info, input] = entity.components();
        if(info.is_remote())
            continue;
        cam.controller.opts.sens.move = {.1f, .1f};
        cam.controller.opts.curve     = 200.f;
        cam.camera_opts.accel.alt     = 50.f;
        cam.camera_opts.world_basis   = bsp_basis_inv;
        cam.camera.position           = position;
        cam.camera.rotation           = glm::angleAxis(glm::pi<f32>() - yaw, Vecf3{0.f, 1.f, 0.f});
        if(unit)
            info.biped = *unit;
        info.mode.physics = unit != nullptr;
        input.input_mode  = PlayerInput::input_mode_t::game;
    }
    update_camera_aspect(container);
}

void arm_local_players(
    compo::EntityContainer& container, std::array<BipedEquipment::weapon_t, 2> const& loadout)
{
    u32 const generation = container.subsystem_cast<BlamFiles<halo_version>>().load_generation;
    for(auto entity : container.select<PlayerInfo, BipedEquipment>())
    {
        if(entity.get<PlayerInfo>().is_remote())
            continue;
        auto& equip           = entity.get<BipedEquipment>();
        equip                 = {};
        equip.weapons         = loadout;
        equip.load_generation = generation;
    }
}

} // namespace world
