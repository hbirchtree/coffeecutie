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
