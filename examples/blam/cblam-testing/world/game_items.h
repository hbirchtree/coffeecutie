#pragma once

#include "../game_events.h"

#include <coffee/components/subsystem.h>

#include <array>
#include <optional>
#include <vector>

namespace world {

/*! Weapons and equipment lying in a Halo 2/3 map that a player can take: each
 * one's entity and its game's tag. Halo 1's go by their Model's tag instead.
 * Also what is to be put in the world: weapons dropped, projectiles let fly */
struct GameItems : compo::SubsystemBase
{
    using type = GameItems;

    static constexpr libc_types::f32 default_time = 30.f; /*!< Seconds, as Halo 1's */

    using id_t = GameTag<blam::tag_class_t::weap, blam::tag_class_t::eqip>;

    /*! Where the map puts an item back once it is taken */
    struct spot_t
    {
        typing::vector_types::Vecf3 at{};
        typing::vector_types::Quatf rotation{1.f, 0.f, 0.f, 0.f};
        libc_types::f32             after{0.f}; /*!< Seconds */
    };

    struct item_t
    {
        libc_types::u64 entity{0};
        id_t            id{};
        /*! A dropped weapon's rounds, kept for whoever takes it; none: a full one */
        std::optional<std::array<libc_types::u16, 2>> rounds{};
        std::optional<spot_t>                         spot{};
        libc_types::f32                               waited{0.f}; /*!< Seconds since it was taken */
    };

    /*! An item let go of, for its game's loader to put in the world */
    struct drop_t
    {
        id_t                                          id{};
        typing::vector_types::Vecf3                   at{};
        std::optional<std::array<libc_types::u16, 2>> rounds{}; /*!< Loaded, total; none: a full one */
        typing::vector_types::Quatf                   rotation{1.f, 0.f, 0.f, 0.f};
        std::optional<spot_t>                         spot{};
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
    std::vector<item_t>   taken; /*!< To be put back */

    /*! Lists what a loader placed or dropped */
    void lay(libc_types::u64 entity, drop_t const& drop)
    {
        items.push_back({.entity = entity, .id = drop.id, .rounds = drop.rounds, .spot = drop.spot});
    }

    /*! Off the list and into someone's hands: its entity is theirs to remove */
    libc_types::u64 take(std::vector<item_t>::iterator item)
    {
        libc_types::u64 const entity = item->entity;
        if(item->spot)
            taken.push_back({.id = item->id, .spot = item->spot});
        items.erase(item);
        return entity;
    }

    void respawn(libc_types::f32 elapsed)
    {
        for(auto& item : taken)
            item.waited += elapsed;
        std::erase_if(taken, [this](item_t const& item) {
            if(item.waited < item.spot->after)
                return false;
            drops.push_back({.id = item.id, .at = item.spot->at, .rotation = item.spot->rotation, .spot = item.spot});
            return true;
        });
    }

    void clear()
    {
        items.clear();
        drops.clear();
        launches.clear();
        taken.clear();
    }
};

} // namespace world
