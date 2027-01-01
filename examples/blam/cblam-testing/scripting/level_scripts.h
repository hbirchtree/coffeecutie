#pragma once

#include "../game_events.h"

#include <blam/common/script_program.h>

#include <coffee/components/entity_container.h>

#include <optional>
#include <string_view>
#include <vector>

/*! What a Halo 2 or 3 level gives its scripts to work with */
struct ScriptLevel
{
    struct flag_t
    {
        Vecf3 position{};
        f32   yaw{0.f};
    };

    MapGameEvent::game_t                   game{MapGameEvent::halo2};
    blam::hsc::program_t                   program;
    std::vector<WorldReadyEvent::volume_t> volumes; /*!< Trigger volumes, in the scenario's order */
    std::vector<flag_t>                    flags;   /*!< Cutscene flags, likewise */
    std::vector<std::string_view>          objectives; /*!< Halo 3's, by name */
    i32                                    zone{-1}; /*!< Halo 3's zone set, Halo 2's structure BSP */
    std::optional<i32>                     zone_wanted; /*!< For its loader to switch to */
};

/*! Runs Halo 2 and 3 levels' scripts on Halo 1's script machine, against what
 * their loaders put in the world */
void alloc_level_scripts(compo::EntityContainer& e);

/*! A level is loaded: its scripts start with the next tick */
void start_level_scripts(compo::EntityContainer& e, ScriptLevel level);
void stop_level_scripts(compo::EntityContainer& e);

/*! The running level's, for its loader to keep up; none without one */
ScriptLevel* script_level(compo::EntityContainer& e);
