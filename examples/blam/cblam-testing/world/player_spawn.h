#pragma once

#include "../components.h"

#include <blam/common/projectile.h>

#include <span>

namespace world {

/*! The Halo 1 loader creates the seats from the scenario; a Halo 2 or 3 map
 * creates the local player itself. Returns it when it was created */
PlayerInfo* ensure_local_player(compo::EntityContainer& container);

/*! Whether `info` is this machine's player in `seat` */
inline bool is_local_seat(PlayerInfo const& info, u32 seat = 0)
{
    return info.seat_idx == seat && !info.is_remote();
}

/*! A Halo 1 map after another game's starts its local players as Halo 1
 * does, flying, rather than as the last map left them */
void reset_players_between_games(compo::EntityContainer& container);

/*! The player index a local seat goes by: its own, or on a client the
 * server's for it, out of the server's index space until it has joined */
u32 seat_player_idx(compo::EntityContainer& container, u32 seat);

/*! Puts the local players' cameras (their eyes) at `position` facing `yaw`.
 * With a `unit` they walk as it does, on whatever ground the map gives
 * Physics; without one they fly */
void place_local_cameras(
    compo::EntityContainer&           container,
    Vecf3 const&                      position,
    f32                               yaw,
    PlayerInfo::biped_shape_t const* unit = nullptr);

/*! What a player starts with: weapons in hand then slung, and grenades */
struct loadout_t
{
    std::array<BipedEquipment::weapon_t, 2>  weapons;
    std::vector<BipedEquipment::equipment_t> grenades;

    /*! `kinds` of `game`, as many of each as `counts` */
    void carry(MapGameEvent::game_t game, std::span<blam::grenade_kind_t const> kinds, std::span<u16 const> counts);
};

/*! Hands the local players the loadout, and nothing else */
void arm_local_players(compo::EntityContainer& container, loadout_t const& loadout);

} // namespace world
