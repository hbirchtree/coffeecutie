#pragma once

#include "../game_events.h"

#include <coffee/components/subsystem.h>

#include <vector>

namespace world {

/*! Weapons lying in a Halo 2/3 map that a player can take: each one's
 * entity and its game's tag. Halo 1's go by their Model's tag instead */
struct GameItems : compo::SubsystemBase
{
    using type = GameItems;

    struct item_t
    {
        libc_types::u64                  entity{0};
        GameTag<blam::tag_class_t::weap> weapon{};
    };

    std::vector<item_t> items;
};

} // namespace world
