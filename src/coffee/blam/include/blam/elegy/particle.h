#pragma once

#include "geometry.h"
#include "shader.h"
#include "structures.h"

#include <blam/common/effect_types.h>
#include <blam/common/mapping_function.h>

namespace blam::elegy {

/*! What a particle's property varies by */
enum class particle_input_t : u8
{
    particle_age,
    system_age,
    particle_random,
    system_random,
    particle_correlation_1,
    particle_correlation_2,
    particle_correlation_3,
    particle_correlation_4,
    system_correlation_1,
    system_correlation_2,
    particle_emission_time,
    location_lod,
    game_time,
    effect_a_scale,
    effect_b_scale,
    particle_rotation,
    location_random,
    distance_from_emitter,
    explosion_animation,
    explosion_rotation,
    invalid,
};

/*! What a contrail's property varies by */
enum class contrail_input_t : u8
{
    profile_age,
    profile_random,
    profile_correlation_1,
    profile_correlation_2,
    profile_correlation_3,
    profile_correlation_4,
    game_time,
    contrail_age,
    contrail_random,
    contrail_correlation_1,
    contrail_correlation_2,
    contrail_speed,
    contrail_lod,
    effect_a_scale,
    effect_b_scale,
    invalid,
};

enum class output_modifier_t : u8
{
    none,
    plus,
    times,
};

/*! What the game knows of a property's function beforehand */
enum class property_flags_t : u8
{
    none     = 0x0,
    zero     = 0x8,
    one      = 0x10,
    constant = 0x20,
    /* TODO: bits unknown */
};
C_FLAGS(property_flags_t, u8);

/*! A property: a mapping function of an input, between its range,
 * optionally added to or times another input */
template<typename Input>
struct property_t
{
    Input             input;
    Input             range;
    output_modifier_t modifier;
    Input             modifier_input;
    data_reference    function;
    be<f32>           constant; /*!< The value when it does not vary */
    property_flags_t  runtime_flags;
    u8                unknown_0;
    be<i16>           unknown_1;

    template<typename Map>
    inline mapping_function decode(Map const& map) const
    {
        return mapping_function::decode(function.span(map.magic()), std::endian::big);
    }
};

using particle_property_t = property_t<particle_input_t>;
using contrail_property_t = property_t<contrail_input_t>;

static_assert(sizeof(particle_property_t) == 0x20);

/*! A vector property: its function moves it from one end to the other */
template<typename Input>
struct vector_property_t
{
    property_t<Input> mapping;
    be<Vecf3>         from;
    be<Vecf3>         to;
};

using particle_vector_t = vector_property_t<particle_input_t>;
using contrail_vector_t = vector_property_t<contrail_input_t>;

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
    be<particle_movement_type_t>             type;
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
    be<particle_movement_flags_t>  flags;
    tag_block<particle_movement_t> movements;
};

static_assert(sizeof(particle_physics_t) == 0x20);

/*! Model particles: where their axis points */
enum class particle_axis_t : u8
{
    constant,
    cone,
    disc,
    globe,
};

enum class reference_axis_t : u8
{
    x,
    y,
    z,
};

/*! One emitter of a particle system: where particles start, how many, and
 * how each moves and looks over its life */
struct particle_emitter_t
{
    string_id            name;
    emission_shape_t     shape;
    u8                   flags; /* TODO: bits unknown */
    particle_axis_t      model_axis;
    reference_axis_t     reference_axis;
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
    be<particle_movement_flags_t> movement_flags;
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

enum class coordinate_system_t : u16
{
    world,
    local,
};

enum class particle_system_flags_t : u16
{
    none                                = 0x0,
    freeze_when_offscreen               = 0x1,
    continue_when_offscreen             = 0x2,
    lod_always_one                      = 0x4,
    lod_same_in_splitscreen             = 0x8,
    disabled_in_3_and_4_way_splitscreen = 0x10,
    disabled_for_debugging              = 0x20,
    inherit_effect_velocity             = 0x40,
    dont_render_system                  = 0x80,
    render_when_zoomed                  = 0x100,
    force_cpu_updating                  = 0x200,
    force_gpu_updating                  = 0x400,
    override_near_fade                  = 0x800,
    die_when_effect_ends                = 0x1000,
    gpu_occlusion                       = 0x2000,
};
C_FLAGS(particle_system_flags_t, u16);

/*! An effect event's particle system: a prt3 and its emitters */
struct particle_system_t
{
    effect_priority_t             priority;
    u8                            unknown_0;
    be<i16>                       unknown_1;
    tag_reference<>               particle; /*!< prt3 */
    be<i32>                       location;
    be<coordinate_system_t>       coordinate_system;
    be<effect_environment_t>      environment;
    be<effect_violence_t>         disposition;
    be<effect_camera_mode_t>      camera_mode;
    be<i16>                       sort_bias;
    be<particle_system_flags_t>   flags;
    std::array<be<f32>, 10>       fades; /*!< Pixel budget, near fade, LOD in and out */
    tag_block<particle_emitter_t> emitters;
    be<u32>                       unknown_2;
};

static_assert(offsetof(particle_system_t, emitters) == 0x4C);
static_assert(sizeof(particle_system_t) == 0x5C);

enum class contrail_appearance_flags_t : u16
{
    none                         = 0x0,
    tint_from_lightmap           = 0x1,
    double_sided                 = 0x2,
    profile_opacity_from_scale_a = 0x4,
    random_u_offset              = 0x8,
    random_v_offset              = 0x10,
};
C_FLAGS(contrail_appearance_flags_t, u16);

enum class contrail_shape_t : u8
{
    aligned_ribbon,
    cross,
    n_gon,
};

/*! One contrail of a contrail system: profiles left along the path, each
 * living and looking by its properties */
struct contrail_t
{
    string_id               name;
    std::array<be<f32>, 8>  fades; /*!< Origin and edge fade, LOD */
    contrail_property_t     emission_rate; /*!< Profiles per second */
    contrail_property_t     lifespan;
    contrail_vector_t       self_acceleration;
    contrail_property_t     size;
    contrail_property_t     offset;
    be<Vecf2>               offset_from;
    be<Vecf2>               offset_to;
    contrail_property_t     rotation;
    contrail_property_t     rotation_rate;
    be<contrail_appearance_flags_t> appearance_flags;
    contrail_shape_t        shape;
    u8                      sides;
    render_method_t         method;
    std::array<u8, 0x10>    unknown_0;
    contrail_property_t     color;
    contrail_property_t     alpha;
    contrail_property_t     secondary_alpha;
    contrail_property_t     black_point;
    contrail_property_t     palette;
    contrail_property_t     intensity;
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
    be<u32>         flags; /* TODO: bits unknown */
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

enum class decal_system_flags_t : u32
{
    none                        = 0x0,
    random_rotation             = 0x1,
    random_u_mirror             = 0x2,
    random_v_mirror             = 0x4,
    force_quad                  = 0x8,
    force_planar                = 0x10,
    restrict_to_single_material = 0x20,
    use_primary_collision_only  = 0x40,
    dont_collide_with_structure = 0x80,
    dont_collide_with_instances = 0x100,
};
C_FLAGS(decal_system_flags_t, u32);

/*! decal system ("decs") */
struct decal_system_t
{
    static constexpr tag_class_t tag_class = tag_class_t::decs;

    be<decal_system_flags_t> flags;
    be<i32>            maximum_overlapping;
    be<f32>            overlapping_threshold;
    be<Vecf2>          distance_fade_range;
    tag_block<decal_t> decals;
    be<f32>            runtime_maximum_radius;
};

static_assert(sizeof(decal_system_t) == 0x24);

enum class particle_flags_t : u32
{
    none                        = 0x0,
    dies_at_rest                = 0x1,
    dies_on_structure_collision = 0x2,
    dies_in_media               = 0x4,
    dies_in_air                 = 0x8,
    has_sweetener               = 0x10,
};
C_FLAGS(particle_flags_t, u32);

enum class particle_appearance_flags_t : u32
{
    none                       = 0x0,
    random_u_mirror            = 0x1,
    random_v_mirror            = 0x2,
    random_starting_rotation   = 0x4,
    tint_from_lightmap         = 0x8,
    tint_from_diffuse_texture  = 0x10,
    bitmap_authored_vertically = 0x20,
    intensity_affects_alpha    = 0x40,
    fade_when_viewed_edge_on   = 0x80,
    motion_blur                = 0x100,
    double_sided               = 0x200,
};
C_FLAGS(particle_appearance_flags_t, u32);

/*! How a particle's quad stands; Halo 2 numbers its own differently */
enum class particle_billboard_t : u16
{
    screen_facing,
    camera_facing,
    parallel_to_direction,
    perpendicular_to_direction,
    vertical,
    horizontal,
    local_vertical,
    local_horizontal,
    world, /*!< Particle models */
    velocity_horizontal,
};

/*! particle ("prt3"): how a particle looks; its own render method */
struct particle_t
{
    static constexpr tag_class_t tag_class = tag_class_t::prt3;

    be<particle_flags_t>    flags;
    tag_block<u8>           attachments; /*!< 0x14 each */
    be<particle_appearance_flags_t> appearance_flags;
    be<particle_billboard_t> billboard;
    be<i16>                 first_sequence;
    be<i16>                 sequence_count;
    be<u16>                 unknown_0;
    be<Vecf2>               center_offset;
    be<f32>                 curvature;
    std::array<be<f32>, 5>  fades_and_blur; /*!< Angle fade, motion blur scales */
    render_method_t         method;
    particle_property_t     aspect_ratio;
    particle_property_t     color;
    particle_property_t     intensity;
    particle_property_t     alpha;
    std::array<u8, 0x64>    unknown_1; /*!< Animation, runtime */
    tag_reference<>         model;     /*!< pmdf, for model particles */
};

static_assert(offsetof(particle_t, billboard) == 0x14);
static_assert(offsetof(particle_t, method) == 0x3C);
static_assert(offsetof(particle_t, alpha) == 0xDC);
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
