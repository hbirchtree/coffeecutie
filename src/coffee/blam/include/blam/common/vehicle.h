#pragma once

#include "endian.h"
#include "string_id.h"

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <array>

/* What Halo 2's and 3's vehicle tags share, apart from byte order */
namespace blam {

using libc_types::f32;
using libc_types::i16;
using libc_types::i32;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

enum class unit_seat_flags_t : u32
{
    none                                       = 0x0,
    invisible                                  = 0x1,
    locked                                     = 0x2,
    driver                                     = 0x4,
    gunner                                     = 0x8,
    third_person_camera                        = 0x10,
    allows_weapons                             = 0x20,
    third_person_on_enter                      = 0x40,
    first_person_camera_slaved_to_gun          = 0x80,
    allow_vehicle_communication_animations     = 0x100,
    not_valid_without_driver                   = 0x200,
    allow_ai_noncombatants                     = 0x400,
    boarding_seat                              = 0x800,
    ai_firing_disabled_by_maximum_acceleration = 0x1000,
    boarding_enters_seat                       = 0x2000,
    boarding_need_any_passenger                = 0x4000,
    controls_open_and_close                    = 0x8000,
    invalid_for_player                         = 0x10000,
    invalid_for_non_player                     = 0x20000,
    gunner_player_only                         = 0x40000,
    invisible_under_major_damage               = 0x80000,
};
C_FLAGS(unit_seat_flags_t, u32);

enum class anti_gravity_flags_t : u32
{
    none                    = 0x0,
    gets_damage_from_region = 0x1,
};
C_FLAGS(anti_gravity_flags_t, u32);

enum class friction_point_flags_t : u32
{
    none                    = 0x0,
    gets_damage_from_region = 0x1,
    powered                 = 0x2,
    front_turning           = 0x4,
    rear_turning            = 0x8,
    attached_to_e_brake     = 0x10,
    can_be_destroyed        = 0x20,
};
C_FLAGS(friction_point_flags_t, u32);

enum class friction_type_t : u16
{
    point = 0,
    forward,
};

/*! Where a hovering vehicle is held off the ground, at a marker */
template<std::endian E>
struct anti_gravity_point_t
{
    basic_string_id<E>                    marker;
    endian_value<anti_gravity_flags_t, E> flags;
    endian_value<f32, E>                  strength;
    endian_value<f32, E>                  offset;
    endian_value<f32, E>                  height;
    endian_value<f32, E>                  damp_factor;
    endian_value<f32, E>                  normal_k1;
    endian_value<f32, E>                  normal_k0;
    endian_value<f32, E>                  radius;
    std::array<u8, 0xE>                   unknown_0;
    endian_value<i16, E>                  damage_source_region_index;
    basic_string_id<E>                    damage_source_region;
    std::array<endian_value<f32, E>, 5>   damage_errors; /*!< By model state */
};

static_assert(sizeof(anti_gravity_point_t<std::endian::big>) == 0x4C);

/*! Where a vehicle rolls or drags on the ground, at a marker: a wheel */
template<std::endian E>
struct friction_point_t
{
    basic_string_id<E>                      marker;
    endian_value<friction_point_flags_t, E> flags;
    endian_value<f32, E>                    fraction_of_mass;
    endian_value<f32, E>                    radius;
    endian_value<f32, E>                    damaged_radius;
    endian_value<friction_type_t, E>        friction_type;
    endian_value<i16, E>                    unknown_0;
    endian_value<f32, E>                    moving_friction_velocity;
    endian_value<f32, E>                    e_brake_moving_friction;
    endian_value<f32, E>                    e_brake_friction;
    endian_value<f32, E>                    e_brake_moving_friction_velocity;
    std::array<u8, 0x14>                    unknown_1;
    basic_string_id<E>                      material;
    endian_value<i16, E>                    material_index;
    endian_value<u16, E>                    destroyed_state;
    basic_string_id<E>                      region;
    endian_value<i32, E>                    region_index;
};

static_assert(sizeof(friction_point_t<std::endian::big>) == 0x4C);

/*! A gear of a wheeled or tracked vehicle's engine */
template<std::endian E>
struct gear_t
{
    std::array<endian_value<f32, E>, 6> loaded_torque;
    std::array<endian_value<f32, E>, 6> cruising_torque;
    endian_value<f32, E>                minimum_time_to_up_shift;
    endian_value<f32, E>                up_shift_scale;
    endian_value<f32, E>                ratio;
    endian_value<f32, E>                minimum_time_to_down_shift;
    endian_value<f32, E>                down_shift_scale;
};

static_assert(sizeof(gear_t<std::endian::big>) == 0x44);

/*! A point of a chase camera's path; the points run from looking straight
 *  down to straight up */
template<std::endian E>
struct camera_control_point_t
{
    endian_value<Vecf3, E> position;
    endian_value<Vecf4, E> orientation;
};

static_assert(sizeof(camera_control_point_t<std::endian::big>) == 0x1C);

} // namespace blam
