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
    particle_movement_type_t                 type;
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
    particle_movement_flags_t      flags;
    tag_block<particle_movement_t> movements;
};

static_assert(sizeof(particle_physics_t) == 0x14);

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

/*! What of a contrail state an effect's scale applies to */
enum class contrail_state_flags_t : u32
{
    none                      = 0x0,
    duration                  = 0x1,
    duration_delta            = 0x2,
    transition_duration       = 0x4,
    transition_duration_delta = 0x8,
    width                     = 0x10,
    color                     = 0x20,
};
C_FLAGS(contrail_state_flags_t, u32);

/*! What a contrail's points look like as they age; each lasts `duration` */
struct alignas(4) contrail_state_t
{
    Vecf2           duration;
    Vecf2           transition_duration;
    tag_reference<> physics;
    f32             width;
    Vecf4           color_lower; /*!< argb */
    Vecf4           color_upper;
    contrail_state_flags_t scale_flags;
};

static_assert(sizeof(contrail_state_t) == 0x40);

enum class decal_flags_t : u16
{
    none                             = 0x0,
    geometry_inherited_by_next_decal = 0x1,
    interpolate_color_in_hsv         = 0x2,
    more_colors                      = 0x4,
    no_random_rotation               = 0x8,
    snap_to_axis                     = 0x20,
    incremental_counter              = 0x40,
    preserve_aspect                  = 0x100,
};
C_FLAGS(decal_flags_t, u16);

enum class decal_type_t : u16
{
    scratch,
    splatter,
    burn,
    painted_sign,
};

/*! How a decal blends with what it lies on */
enum class decal_layer_t : u16
{
    lit_alpha_blend_prelight,
    lit_alpha_blend,
    double_multiply,
    multiply,
    max,
    add,
    error,
};

/*! decal ("deca"), as Halo 1's: a mark lying across what is struck */
struct alignas(4) decal_t
{
    static constexpr tag_class_t tag_class = tag_class_t::deca;

    decal_flags_t        flags;
    decal_type_t         type;
    decal_layer_t        layer;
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

enum class contrail_flags_t : u16
{
    none                             = 0x0,
    first_point_unfaded              = 0x1,
    last_point_unfaded               = 0x2,
    points_start_pinned_to_media     = 0x4,
    points_start_pinned_to_ground    = 0x8,
    points_always_pinned_to_media    = 0x10,
    points_always_pinned_to_ground   = 0x20,
    edge_effect_fades_slowly         = 0x40,
    dont_inherit_object_change_color = 0x80,
};
C_FLAGS(contrail_flags_t, u16);

/*! What of a contrail an effect's scale applies to */
enum class contrail_scale_flags_t : u16
{
    none                        = 0x0,
    point_generation_rate       = 0x1,
    point_velocity              = 0x2,
    point_velocity_delta        = 0x4,
    point_velocity_cone_angle   = 0x8,
    inherited_velocity_fraction = 0x10,
    sequence_animation_rate     = 0x20,
    texture_scale_u             = 0x40,
    texture_scale_v             = 0x80,
    texture_animation_u         = 0x100,
    texture_animation_v         = 0x200,
};
C_FLAGS(contrail_scale_flags_t, u16);

enum class contrail_render_t : u16
{
    vertical_orientation,
    horizontal_orientation,
    media_mapped,
    ground_mapped,
    viewer_facing,
    double_marker_linked,
};

enum class contrail_shader_flags_t : u16
{
    none                    = 0x0,
    sort_bias               = 0x1,
    nonlinear_tint          = 0x2,
    dont_overdraw_fp_weapon = 0x4,
};
C_FLAGS(contrail_shader_flags_t, u16);

enum class framebuffer_blend_t : u16
{
    alpha_blend,
    multiply,
    double_multiply,
    add,
    subtract,
    component_min,
    component_max,
    alpha_multiply_add,
    constant_color_blend,
    inverse_constant_color_blend,
    none,
};

/*! contrail ("cont"), as Halo 1's: points left along the path */
struct alignas(4) contrail_t
{
    static constexpr tag_class_t tag_class = tag_class_t::cont;

    contrail_flags_t            flags;
    contrail_scale_flags_t      scale_flags;
    f32                         point_rate; /*!< Per second */
    Vecf2                       point_velocity;
    f32                         point_velocity_cone; /*!< Radians */
    f32                         inherited_velocity;
    contrail_render_t           render_type;
    u16                         unknown_0;
    std::array<f32, 5>          texture_animation;
    tag_reference<>             bitmap;
    i16                         first_sequence;
    i16                         sequence_count;
    std::array<u8, 0x28>        unknown_1;
    contrail_shader_flags_t     shader_flags;
    framebuffer_blend_t         blend;
    std::array<u8, 0x80>        unknown_2; /*!< Fade, secondary map */
    tag_block<contrail_state_t> states;
};

static_assert(offsetof(contrail_t, bitmap) == 0x30);
static_assert(offsetof(contrail_t, blend) == 0x66);
static_assert(offsetof(contrail_t, states) == 0xE8);

enum class light_volume_flags_t : u32
{
    none                          = 0x0,
    force_linear_radius_function  = 0x1,
    force_linear_offset           = 0x2,
    force_differential_evaluation = 0x4,
    fuzzy                         = 0x8,
    not_scaled_by_event_duration  = 0x10,
    scaled_by_marker              = 0x20,
};
C_FLAGS(light_volume_flags_t, u32);

/*! One light volume: sprites strung along an axis, each placed, sized and
 * lit by its curves over the string (0 at the head, 1 at the tail) */
struct alignas(4) light_volume_volume_t
{
    light_volume_flags_t flags;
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
