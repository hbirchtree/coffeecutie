#include "caching/resource_creation.h"

#include "components.h"
#include "data.h"

#include <coffee/comp_app/subsystems.h>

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
