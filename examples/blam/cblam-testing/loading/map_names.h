#pragma once

#include "game_events.h"

#include <string>
#include <string_view>

/*! A map by game and file name, where only a string goes: menus, lobbies and
 * server lists. Halo 1's are the bare name, the others "halo2/coagulation" */
struct map_ref_t
{
    MapGameEvent::game_t game{MapGameEvent::halo1};
    std::string          name{};

    static map_ref_t parse(std::string_view key)
    {
        if(key.starts_with("halo2/"))
            return {MapGameEvent::halo2, std::string(key.substr(6))};
        if(key.starts_with("halo3/"))
            return {MapGameEvent::halo3, std::string(key.substr(6))};
        return {MapGameEvent::halo1, std::string(key)};
    }

    std::string key() const
    {
        return game == MapGameEvent::halo2   ? "halo2/" + name
               : game == MapGameEvent::halo3 ? "halo3/" + name
                                             : name;
    }

    /*! As shown to a player: "coagulation (Halo 2)" */
    std::string title() const
    {
        return game == MapGameEvent::halo2   ? name + " (Halo 2)"
               : game == MapGameEvent::halo3 ? name + " (Halo 3)"
                                             : name;
    }
};
