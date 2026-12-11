#pragma once

#include "structures.h"

#include <blam/common/mapping_function.h>

namespace blam::dimeter::obj {

/*! A particle property: a mapping function of an input, between its range,
 * optionally added to or times another input */
struct alignas(4) particle_property_t
{
    u16              input;
    u16              range;
    u16              modifier; /*!< 0 none, 1 plus, 2 times */
    u16              modifier_input;
    data_reference<> function;

    template<typename Map>
    inline mapping_function decode(Map const& map) const
    {
        return mapping_function::decode_halo2(function.span(map.magic()));
    }
};

static_assert(sizeof(particle_property_t) == 0x10);

/*! One numbered input of a particle movement; physics: gravity scale, drag */
struct alignas(4) particle_movement_parameter_t
{
    i32                 id;
    particle_property_t value;
};

static_assert(sizeof(particle_movement_parameter_t) == 0x14);

/*! How particles move: physics, collision, swarming or wind */
struct alignas(4) particle_movement_t
{
    u16                                      type; /*!< physics, collider, swarm, wind */
    u16                                      unknown_0;
    tag_block<particle_movement_parameter_t> parameters;
    std::array<u8, 0x8>                      unknown_1;
};

static_assert(sizeof(particle_movement_t) == 0x14);

/*! particle physics ("pmov") */
struct alignas(4) particle_physics_t
{
    static constexpr tag_class_t tag_class = tag_class_t::pmov;

    tag_reference<>                template_;
    u32                            flags;
    tag_block<particle_movement_t> movements;
};

static_assert(sizeof(particle_physics_t) == 0x14);

/*! One emitter of a particle system: how fast it emits, where, and how each
 * particle moves and looks over its life */
struct alignas(4) particle_emitter_t
{
    tag_reference<>     physics; /*!< pmov */
    particle_property_t emission_rate; /*!< Per tick */
    particle_property_t lifespan;      /*!< Seconds */
    particle_property_t velocity;      /*!< World units per second */
    particle_property_t angular_velocity; /*!< Degrees per second */
    particle_property_t size;          /*!< World units */
    particle_property_t tint;
    particle_property_t alpha;
    u32                 shape;
    particle_property_t emission_radius;
    particle_property_t emission_angle; /*!< Degrees */
    Vecf3               offset;
    Vecf2               direction; /*!< Degrees, yaw and pitch */
    u32                 unknown_0;
    u32                 unknown_1;
};

static_assert(offsetof(particle_emitter_t, shape) == 0x78);
static_assert(offsetof(particle_emitter_t, offset) == 0x9C);
static_assert(sizeof(particle_emitter_t) == 0xB8);

/*! An effect event's particle system: a particle tag and its emitters */
struct alignas(4) particle_system_t
{
    tag_reference<>               particle;
    i16                           location;
    i16                           unknown_0;
    u16                           coordinate_system;
    u16                           environment;
    u16                           disposition;
    u16                           camera_mode;
    i16                           sort_bias;
    u16                           flags;
    std::array<f32, 6>            lod;
    tag_block<particle_emitter_t> emitters;
};

static_assert(offsetof(particle_system_t, emitters) == 0x30);
static_assert(sizeof(particle_system_t) == 0x38);

/*! What a contrail's points look like as they age; each lasts `duration` */
struct alignas(4) contrail_state_t
{
    Vecf2           duration;
    Vecf2           transition_duration;
    tag_reference<> physics;
    f32             width;
    Vecf4           color_lower; /*!< argb */
    Vecf4           color_upper;
    u32             scale_flags;
};

static_assert(sizeof(contrail_state_t) == 0x40);

/*! decal ("deca"), as Halo 1's: a mark lying across what is struck */
struct alignas(4) decal_t
{
    static constexpr tag_class_t tag_class = tag_class_t::deca;

    u16                  flags;
    u16                  type;  /*!< scratch, splatter, burn, sign */
    u16                  layer; /*!< Its blending: lit alpha blend (prelight, lit), double multiply, multiply, max, add */
    i16                  maximum_overlapping;
    tag_reference<>      next_decal_in_chain;
    Vecf2                radius;
    f32                  radius_overlapping_rejection;
    Vecf3                color_lower;
    Vecf3                color_upper;
    Vecf2                lifetime;   /*!< Seconds */
    Vecf2                decay_time; /*!< Seconds, fading out */
    std::array<u8, 0x28> unknown_0;
    i16                  animation_loop_frame;
    i16                  animation_speed;
    std::array<u8, 0x18> unknown_1;
    tag_reference<>      map;
    std::array<u8, 0x14> unknown_3;
    f32                  maximum_sprite_extent;
    u32                  unknown_4;
};

static_assert(offsetof(decal_t, radius) == 0x10);
static_assert(offsetof(decal_t, lifetime) == 0x34);
static_assert(offsetof(decal_t, map) == 0x88);
static_assert(sizeof(decal_t) == 0xAC);

/*! contrail ("cont"), as Halo 1's: points left along the path */
struct alignas(4) contrail_t
{
    static constexpr tag_class_t tag_class = tag_class_t::cont;

    u16                         flags;
    u16                         scale_flags;
    f32                         point_rate; /*!< Per second */
    Vecf2                       point_velocity;
    f32                         point_velocity_cone; /*!< Radians */
    f32                         inherited_velocity;
    u16                         render_type;
    u16                         unknown_0;
    std::array<f32, 5>          texture_animation;
    tag_reference<>             bitmap;
    i16                         first_sequence;
    i16                         sequence_count;
    std::array<u8, 0x28>        unknown_1;
    u16                         shader_flags;
    u16                         blend; /*!< 3 add, 7 alpha-multiply add */
    std::array<u8, 0x80>        unknown_2; /*!< Fade, secondary map */
    tag_block<contrail_state_t> states;
};

static_assert(offsetof(contrail_t, bitmap) == 0x30);
static_assert(offsetof(contrail_t, blend) == 0x66);
static_assert(offsetof(contrail_t, states) == 0xE8);

/*! One light volume: sprites strung along an axis, each placed, sized and
 * lit by its curves over the string (0 at the head, 1 at the tail) */
struct alignas(4) light_volume_volume_t
{
    u32                  flags;
    tag_reference<>      bitmap;
    i32                  sprite_count;
    data_reference<>     offset;     /*!< World units back along the axis */
    data_reference<>     radius;
    data_reference<>     brightness;
    data_reference<>     color;
    data_reference<>     facing;
    tag_block<u8>        aspect; /*!< 0x1C each */
    std::array<u8, 0x58> unknown_0;
};

static_assert(offsetof(light_volume_volume_t, offset) == 0x10);
static_assert(offsetof(light_volume_volume_t, aspect) == 0x38);
static_assert(sizeof(light_volume_volume_t) == 0x98);

/*! light volume ("MGS2"): glowing sprites along a projectile or beam */
struct alignas(4) light_volume_t
{
    static constexpr tag_class_t tag_class = tag_class_t::MGS2;

    f32                              falloff_distance;
    f32                              cutoff_distance;
    tag_block<light_volume_volume_t> volumes;
};

/*! A particle shader's parameter: a bitmap or a constant, by name */
struct alignas(4) particle_parameter_t
{
    string_id       name;
    u16             type;
    u16             unknown_0;
    tag_reference<> bitmap;
    f32             constant;
    Vecf3           color;
    tag_block<u8>   animation; /*!< 0x18 each */
};

static_assert(sizeof(particle_parameter_t) == 0x28);

/*! particle ("prt3"): how a particle looks, through a shader template */
struct alignas(4) particle_t
{
    static constexpr tag_class_t tag_class = tag_class_t::prt3;

    u32                             flags;
    u16                             billboard;
    u16                             unknown_0;
    i16                             first_sequence;
    i16                             sequence_count;
    tag_reference<>                 shader_template;
    tag_block<particle_parameter_t> parameters;
};

static_assert(offsetof(particle_t, shader_template) == 0xC);
static_assert(offsetof(particle_t, parameters) == 0x14);

} // namespace blam::dimeter::obj
