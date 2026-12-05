#pragma once

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>

/* What Halo 2 and 3's effect and particle tags enumerate alike */
namespace blam {

using libc_types::u16;
using libc_types::u32;
using libc_types::u8;

enum class effect_environment_t : u16
{
    any,
    air_only,
    water_only,
    space_only,
};

enum class effect_violence_t : u16
{
    either,
    violent_only,
    nonviolent_only,
};

enum class effect_camera_mode_t : u16
{
    independent,
    first_person_only,
    third_person_only,
    first_and_third,
};

enum class effect_priority_t : u8
{
    normal,
    high,
    essential,
};

enum class particle_movement_type_t : u16
{
    physics,
    collider,
    swarm,
    wind,
};

enum class particle_movement_flags_t : u32
{
    none                   = 0x0,
    physics                = 0x1,
    collide_with_structure = 0x2,
    collide_with_media     = 0x4,
    collide_with_scenery   = 0x8,
    collide_with_vehicles  = 0x10,
    collide_with_bipeds    = 0x20,
    swarm                  = 0x40,
    wind                   = 0x80,
};
C_FLAGS(particle_movement_flags_t, u32);

} // namespace blam
