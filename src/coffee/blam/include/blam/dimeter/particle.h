#pragma once

#include "structures.h"

#include <blam/common/effect_types.h>
#include <blam/common/mapping_function.h>

namespace blam::dimeter::obj {

/*! What a particle property varies by */
enum class particle_input_t : u16
{
    particle_age,
    particle_emit_time,
    particle_random_1,
    particle_random_2,
    emitter_age,
    emitter_random_1,
    emitter_random_2,
    system_lod,
    game_time,
    effect_a_scale,
    effect_b_scale,
    particle_rotation,
    explosion_animation,
    explosion_rotation,
    particle_random_3,
    particle_random_4,
    location_random,
};

enum class output_modifier_t : u16
{
    none,
    plus,
    times,
};

/*! A particle property: a mapping function of an input, between its range,
 * optionally added to or times another input */
struct alignas(4) particle_property_t
{
    particle_input_t  input;
    particle_input_t  range;
    output_modifier_t modifier;
    particle_input_t  modifier_input;
    data_reference<>  function;

    template<typename Map>
    inline mapping_function decode(Map const& map) const
    {
        return mapping_function::decode_halo2(function.span(map.magic()));
    }
};

static_assert(sizeof(particle_property_t) == 0x10);

enum class emission_shape_t : u32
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
};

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
    emission_shape_t    shape;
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

enum class coordinate_system_t : u16
{
    world,
    local,
    parent,
};

enum class particle_system_flags_t : u16
{
    none                    = 0x0,
    glow                    = 0x1,
    cinematics              = 0x2,
    looping_particle        = 0x4,
    disabled_for_debugging  = 0x8,
    inherit_effect_velocity = 0x10,
    dont_render_system      = 0x20,
    render_when_zoomed      = 0x40,
    spread_between_ticks    = 0x80,
    persistent_particle     = 0x100,
    expensive_visibility    = 0x200,
};
C_FLAGS(particle_system_flags_t, u16);

/*! An effect event's particle system: a particle tag and its emitters */
struct alignas(4) particle_system_t
{
    tag_reference<>               particle;
    i16                           location;
    i16                           unknown_0;
    coordinate_system_t           coordinate_system;
    effect_environment_t          environment;
    effect_violence_t             disposition;
    effect_camera_mode_t          camera_mode;
    i16                           sort_bias;
    particle_system_flags_t       flags;
    std::array<f32, 6>            lod;
    tag_block<particle_emitter_t> emitters;
};

static_assert(offsetof(particle_system_t, emitters) == 0x30);
static_assert(sizeof(particle_system_t) == 0x38);

enum class particle_parameter_type_t : u16
{
    bitmap,
    value,
    color,
    switch_,
};

/*! A particle shader's parameter: a bitmap or a constant, by name */
struct alignas(4) particle_parameter_t
{
    string_id       name;
    particle_parameter_type_t type;
    u16             unknown_0;
    tag_reference<> bitmap;
    f32             constant;
    Vecf3           color;
    tag_block<u8>   animation; /*!< 0x18 each */
};

static_assert(sizeof(particle_parameter_t) == 0x28);

enum class particle_flags_t : u32
{
    none                        = 0x0,
    spins                       = 0x1,
    random_u_mirror             = 0x2,
    random_v_mirror             = 0x4,
    frame_animation_one_shot    = 0x8,
    select_random_sequence      = 0x10,
    disable_frame_blending      = 0x20,
    receive_lightmap_lighting   = 0x40,
    tint_from_diffuse_texture   = 0x80,
    dies_at_rest                = 0x100,
    dies_on_structure_collision = 0x200,
    dies_in_media               = 0x400,
    dies_in_air                 = 0x800,
    bitmap_authored_vertically  = 0x1000,
    has_sweetener               = 0x2000,
};
C_FLAGS(particle_flags_t, u32);

/*! How a particle's quad stands; Halo 3 numbers its own differently */
enum class particle_billboard_t : u16
{
    screen_facing,
    parallel_to_direction,
    perpendicular_to_direction,
    vertical,
    horizontal,
};

/*! particle ("prt3"): how a particle looks, through a shader template */
struct alignas(4) particle_t
{
    static constexpr tag_class_t tag_class = tag_class_t::prt3;

    particle_flags_t                flags;
    particle_billboard_t            billboard;
    u16                             unknown_0;
    i16                             first_sequence;
    i16                             sequence_count;
    tag_reference<>                 shader_template;
    tag_block<particle_parameter_t> parameters;
};

static_assert(offsetof(particle_t, shader_template) == 0xC);
static_assert(offsetof(particle_t, parameters) == 0x14);

} // namespace blam::dimeter::obj
