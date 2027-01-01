#pragma once

#include "../components.h"
#include "seats.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace world {

/*! What a player's body sits in: clips by the label of the seat */
using seat_clips_t = std::unordered_map<std::string, libc_types::u32>;

/*! Names a rider's idle in a seat goes by, best first; a rider holds its
 *  weapon only where the seat lets it */
inline std::array<std::string, 4> seat_idles(vehicle_seat_t const& seat, std::string_view weapon_class)
{
    std::string_view const held = seat.is(seat_flags_t::armed) ? weapon_class : "unarmed";
    return {
        fmt::format("{}:{}:idle", seat.label, held),
        fmt::format("{}:any:idle", seat.label), /* Halo 3 */
        fmt::format("{}:unarmed:idle", seat.label),
        fmt::format("{}:rifle:idle", seat.label),
    };
}

/*! Another's body always shows, one's own only from the vehicle's camera */
inline bool shows_body(PlayerInfo const& info)
{
    return info.is_remote() || (info.riding.vehicle != 0 && info.riding.chase);
}

/*! The clip of the seat a player is in, -1 on foot or without one */
template<typename Container>
inline libc_types::i32 seated_clip(Container& e, PlayerInfo const& info, seat_clips_t const& clips)
{
    auto const* vehicle = info.riding.vehicle ? e.template get<Model>(info.riding.vehicle) : nullptr;
    if(!vehicle || !vehicle->seats || info.riding.seat < 0 ||
       static_cast<size_t>(info.riding.seat) >= vehicle->seats->size())
        return -1;
    auto const it = clips.find((*vehicle->seats)[static_cast<size_t>(info.riding.seat)].label);
    return it != clips.end() ? static_cast<libc_types::i32>(it->second) : -1;
}

/*! Every different seat of the vehicles there are */
template<typename Container, typename Visit>
inline void each_seat(Container& e, Visit&& visit)
{
    std::unordered_map<std::string, bool> seen;
    for(auto ent : e.template select<Model>())
        if(auto const& seats = ent.template get<Model>().seats)
            for(auto const& seat : *seats)
                if(std::exchange(seen[seat.label], true) == false)
                    visit(seat);
}

/*! The guns on the vehicles there are, each once */
template<typename Container>
inline std::vector<libc_types::u32> mounted_guns(Container& e, MapGameEvent::game_t game)
{
    std::vector<libc_types::u32> out;
    for(auto ent : e.template select<Model>())
        if(auto const& seats = ent.template get<Model>().seats)
            for(auto const& seat : *seats)
                if(seat.gun.valid() && seat.gun.game == game && std::ranges::find(out, seat.gun.tag) == out.end())
                    out.push_back(seat.gun.tag);
    return out;
}

} // namespace world
