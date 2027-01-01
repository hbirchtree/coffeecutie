#pragma once

#include "../game_events.h"

#include <coffee/components/subsystem.h>

#include <array>
#include <optional>
#include <vector>

namespace world {

/*! Weapons lying in a Halo 2/3 map that a player can take: each one's
 * entity and its game's tag. Halo 1's go by their Model's tag instead.
 * Also what is to be put in the world: weapons dropped, projectiles let fly */
struct GameItems : compo::SubsystemBase
{
    using type = GameItems;

    struct item_t
    {
        libc_types::u64                  entity{0};
        GameTag<blam::tag_class_t::weap> weapon{};
        /*! A dropped weapon's rounds, kept for whoever takes it; none: a full one */
        std::optional<std::array<libc_types::u16, 2>> rounds{};
    };

    /*! A weapon let go of, for its game's loader to put in the world */
    struct drop_t
    {
        GameTag<blam::tag_class_t::weap> weapon{};
        typing::vector_types::Vecf3      at{};
        std::array<libc_types::u16, 2>   rounds{}; /*!< Loaded, total */
    };

    /*! A projectile let fly, for its game's loader to put in the world */
    struct launch_t
    {
        GameTag<blam::tag_class_t::proj> projectile{};
        typing::vector_types::Vecf3      at{};
        typing::vector_types::Vecf3      velocity{}; /*!< World units per second */
        libc_types::u64                  shooter{0};
    };

    std::vector<item_t>   items;
    std::vector<drop_t>   drops;
    std::vector<launch_t> launches;
};

} // namespace world
