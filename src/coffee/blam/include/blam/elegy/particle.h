#pragma once

#include "geometry.h"
#include "shader.h"
#include "structures.h"

#include <blam/common/mapping_function.h>

namespace blam::elegy {

/*! A particle property: a mapping function of an input, between its range,
 * optionally added to or times another input */
struct particle_property_t
{
    u8             input;
    u8             range;
    u8             modifier; /*!< 0 none, 1 plus, 2 times */
    u8             modifier_input;
    data_reference function;
    be<f32>        constant; /*!< The value when it does not vary */
    u8             runtime_flags;
    u8             unknown_0;
    be<i16>        unknown_1;

    template<typename Map>
    inline mapping_function decode(Map const& map) const
    {
        return mapping_function::decode(function.span(map.magic()), std::endian::big);
    }
};

static_assert(sizeof(particle_property_t) == 0x20);

/*! A vector property: its function moves it from one end to the other */
struct particle_vector_t
{
    particle_property_t mapping;
    be<Vecf3>           from;
    be<Vecf3>           to;
};

static_assert(sizeof(particle_vector_t) == 0x38);

enum class emission_shape_t : u8
{
    sprayer,
    disc,
    globe,
    implode,
    tube,
    halo,
    impact_contour,
    impact_area,
    debris,
    line,
    breakable_surface,
};

/*! One numbered input of a particle movement; physics: gravity scale, drag */
struct particle_movement_parameter_t
{
    be<i32>             id;
    particle_property_t value;
};

static_assert(sizeof(particle_movement_parameter_t) == 0x24);

/*! How particles move: physics, collision, swarming or wind */
struct particle_movement_t
{
    be<u16>                                  type; /*!< physics, collider, swarm, wind */
    be<u16>                                  unknown_0;
    tag_block<particle_movement_parameter_t> parameters;
    be<u32>                                  runtime_constant_parameters;
    be<u32>                                  runtime_used_states;
};

static_assert(sizeof(particle_movement_t) == 0x18);

/*! particle physics ("pmov") */
struct particle_physics_t
{
    static constexpr tag_class_t tag_class = tag_class_t::pmov;

    tag_reference<>                template_;
    be<u32>                        flags;
    tag_block<particle_movement_t> movements;
};

static_assert(sizeof(particle_physics_t) == 0x20);

/*! One emitter of a particle system: where particles start, how many, and
 * how each moves and looks over its life */
struct particle_emitter_t
{
    string_id            name;
    emission_shape_t     shape;
    u8                   flags;
    u8                   model_axis;
    u8                   reference_axis;
    be<f32>              bounding_radius;
    be<f32>              bounding_radius_override;
    be<Vecf2>            uv_scrolling;
    particle_vector_t    offset;
    particle_property_t  direction;
    std::array<u8, 0x18> direction_ends; /*!< Radius and euler angles, from and to */
    particle_property_t  emission_radius;
    particle_property_t  emission_angle; /*!< Degrees */
    particle_property_t  emission_axis_angle;
    particle_property_t  starting_count;
    particle_property_t  maximum_count; /*!< 0 = unlimited */
    particle_property_t  emission_rate; /*!< Per second */
    particle_property_t  lifespan;      /*!< Seconds */
    tag_reference<>      movement_template; /*!< pmov */
    be<u32>              movement_flags;
    tag_block<particle_movement_t> movements; /*!< The template's, as the emitter overrides them */
    particle_vector_t    self_acceleration;
    particle_property_t  initial_velocity; /*!< World units per second */
    particle_property_t  rotation;         /*!< Turns */
    particle_property_t  rotation_rate;    /*!< Turns per second */
    particle_property_t  size;             /*!< World units */
    particle_property_t  scale;
    particle_property_t  tint;
    particle_property_t  alpha;
    particle_property_t  alpha_black_point;
    std::array<u8, 0x30> runtime;
};

static_assert(offsetof(particle_emitter_t, offset) == 0x18);
static_assert(offsetof(particle_emitter_t, emission_radius) == 0x88);
static_assert(offsetof(particle_emitter_t, lifespan) == 0x148);
static_assert(offsetof(particle_emitter_t, movement_template) == 0x168);
static_assert(offsetof(particle_emitter_t, self_acceleration) == 0x188);
static_assert(offsetof(particle_emitter_t, initial_velocity) == 0x1C0);
static_assert(offsetof(particle_emitter_t, alpha_black_point) == 0x2A0);
static_assert(sizeof(particle_emitter_t) == 0x2F0);

/*! An effect event's particle system: a prt3 and its emitters */
struct particle_system_t
{
    u8                            priority;
    u8                            unknown_0;
    be<i16>                       unknown_1;
    tag_reference<>               particle; /*!< prt3 */
    be<i32>                       location;
    be<u16>                       coordinate_system;
    be<u16>                       environment;
    be<u16>                       disposition;
    be<u16>                       camera_mode;
    be<i16>                       sort_bias;
    be<u16>                       flags;
    std::array<be<f32>, 10>       fades; /*!< Pixel budget, near fade, LOD in and out */
    tag_block<particle_emitter_t> emitters;
    be<u32>                       unknown_2;
};

static_assert(offsetof(particle_system_t, emitters) == 0x4C);
static_assert(sizeof(particle_system_t) == 0x5C);

/*! One contrail of a contrail system: profiles left along the path, each
 * living and looking by its properties */
struct contrail_t
{
    string_id               name;
    std::array<be<f32>, 8>  fades; /*!< Origin and edge fade, LOD */
    particle_property_t     emission_rate; /*!< Profiles per second */
    particle_property_t     lifespan;
    particle_vector_t       self_acceleration;
    particle_property_t     size;
    particle_property_t     offset;
    be<Vecf2>               offset_from;
    be<Vecf2>               offset_to;
    particle_property_t     rotation;
    particle_property_t     rotation_rate;
    be<u16>                 appearance_flags;
    u8                      shape;
    u8                      sides;
    render_method_t         method;
    std::array<u8, 0x10>    unknown_0;
    particle_property_t     color;
    particle_property_t     alpha;
    particle_property_t     secondary_alpha;
    particle_property_t     black_point;
    particle_property_t     palette;
    particle_property_t     intensity;
    std::array<u8, 0x2C>    runtime;
};

static_assert(offsetof(contrail_t, emission_rate) == 0x24);
static_assert(offsetof(contrail_t, size) == 0x9C);
static_assert(offsetof(contrail_t, rotation) == 0xEC);
static_assert(offsetof(contrail_t, method) == 0x130);
static_assert(offsetof(contrail_t, color) == 0x180);
static_assert(sizeof(contrail_t) == 0x26C);

/*! contrail system ("cntl") */
struct contrail_system_t
{
    static constexpr tag_class_t tag_class = tag_class_t::cntl;

    tag_block<contrail_t> contrails;
};

/*! One kind of mark a decal system leaves */
struct decal_t
{
    string_id       name;
    be<u32>         flags;
    render_method_t method;
    be<Vecf2>       radius;
    be<Vecf2>       decay_time; /*!< Seconds fading out */
    be<Vecf2>       lifespan;   /*!< Seconds before it fades */
    be<f32>         clamp_angle;
    be<f32>         cull_angle;
    std::array<u8, 0xC> unknown_0; /*!< Runtime */
};

static_assert(offsetof(decal_t, radius) == 0x48);
static_assert(sizeof(decal_t) == 0x74);

/*! decal system ("decs") */
struct decal_system_t
{
    static constexpr tag_class_t tag_class = tag_class_t::decs;

    be<u32>            flags;
    be<i32>            maximum_overlapping;
    be<f32>            overlapping_threshold;
    be<Vecf2>          distance_fade_range;
    tag_block<decal_t> decals;
    be<f32>            runtime_maximum_radius;
};

static_assert(sizeof(decal_system_t) == 0x24);

/*! particle ("prt3"): how a particle looks; its own render method */
struct particle_t
{
    static constexpr tag_class_t tag_class = tag_class_t::prt3;

    be<u32>                 flags;
    tag_block<u8>           attachments; /*!< 0x14 each */
    be<u32>                 appearance_flags;
    be<u16>                 billboard;
    be<i16>                 first_sequence;
    be<i16>                 sequence_count;
    be<u16>                 unknown_0;
    be<Vecf2>               center_offset;
    be<f32>                 curvature;
    std::array<be<f32>, 5>  fades_and_blur; /*!< Angle fade, motion blur scales */
    render_method_t         method;
    std::array<u8, 0xE4>    unknown_1; /*!< Properties, runtime */
    tag_reference<>         model;     /*!< pmdf, for model particles */
};

static_assert(offsetof(particle_t, billboard) == 0x14);
static_assert(offsetof(particle_t, method) == 0x3C);
static_assert(offsetof(particle_t, model) == 0x160);

/*! particle model ("pmdf"): geometry each model particle draws */
struct particle_model_t
{
    static constexpr tag_class_t tag_class = tag_class_t::pmdf;

    render_geometry_t geometry;
    tag_block<u8>     variants; /*!< 0x10 each, runtime */
};

static_assert(sizeof(particle_model_t) == 0x90);

} // namespace blam::elegy
