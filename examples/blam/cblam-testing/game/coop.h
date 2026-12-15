#pragma once

#include "components.h"

#include <optional>

/* Campaign co-op keeps its players in one part of the level */
namespace coop {

using libc_types::f32;
using libc_types::u32;
using libc_types::u64;

/* Inside the actors' dormancy range and one step past it */
constexpr f32 stray_warn = 20.f; /* wu from the leader before the HUD calls a player back */
constexpr f32 stray_pull = 30.f; /* wu before it is brought back */

struct leader_t
{
    u64   id{0};
    u32   player_idx{0};
    u64   vehicle{0};
    Vecf3 eye{};
};

/* The first player still standing. Every peer picks the same one */
template<typename Proxy>
std::optional<leader_t> leader(Proxy& p)
{
    std::optional<leader_t> out;
    for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo, BipedStatus>())
    {
        auto [info, cam, net, status] = player.components();
        if(info.bot || status.dead || !biped_shown(info, cam, net) || (out && out->player_idx < info.player_idx))
            continue;
        out = leader_t{
            .id         = player.id(),
            .player_idx = info.player_idx,
            .vehicle    = info.riding.vehicle,
            .eye        = cam.camera.position,
        };
    }
    return out;
}

/* Riding along with the leader is never straying */
inline bool strays(leader_t const& lead, u64 id, PlayerInfo const& info, PlayerCamera const& cam, f32 reach)
{
    if(id == lead.id || (lead.vehicle != 0 && info.riding.vehicle == lead.vehicle))
        return false;
    return glm::distance(cam.camera.position, lead.eye) > reach;
}

} // namespace coop
