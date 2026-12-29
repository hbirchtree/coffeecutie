#pragma once

#include "../common/damage.h"
#include "../common/powerup.h"
#include "../common/vehicle.h"
#include "structures.h"

namespace blam::elegy {

/*! Which object a placement uses, by index into its palette */
struct palette_entry_t
{
    tag_reference<>         object;
    std::array<u32, 8>    unknown_0;
};

static_assert(sizeof(palette_entry_t) == 0x30);

enum class placement_flags_t : u32
{
    none              = 0x0,
    not_automatically = 0x1, /*!< Created by script, not at load */
    not_on_easy       = 0x2,
    not_on_normal     = 0x4,
    not_on_hard       = 0x8,
    never_placed       = 0x40,
    create_at_rest     = 0x100,
    store_orientations = 0x200, /*!< Posed by node_orientations */
};
C_FLAGS(placement_flags_t, u32);

/*!
 * \brief A posed object's nodes, relative to their parents. The flags are two
 * node bit vectors back to back, rotations then translations; the shorts
 * follow node by node, four for a rotation (i, j, k, w over 32767), three
 * for a translation.
 */
struct node_orientations_t
{
    be<i16>            node_count;
    be<i16>            unknown_0;
    tag_block<u8>      node_flags;
    tag_block<be<i16>> orientations;
};

static_assert(sizeof(node_orientations_t) == 0x1C);

/*!
 * \brief Head every object placement in the scenario shares (scenery,
 * machines, crates, ...). Rotation is yaw/pitch/roll in radians.
 */
struct object_placement_t
{
    block_index<palette_entry_t> palette;
    be<i16>                      name;
    be<placement_flags_t>        placement_flags;
    be<Vecf3>                    position;
    be<Vecf3>                    rotation;
    be<f32>                      scale;
    tag_block<node_orientations_t> node_orientations;
    be<u16>                      transform_flags;
    be<u16>                      bsp_flags; /*!< One bit per structure BSP, none = all */
    string_id                    light_airprobe;
    datum_index                  unique_id;
    be<i16>                      origin_bsp;
    u8                           type;
    u8                           source;
    u8                           bsp_policy;
    u8                           unknown_0;
    be<i16>                      editor_folder;
    u16                          unknown_1;
    be<i16>                      parent_name;
    string_id                    parent_marker;
    string_id                    connection_marker;
    be<u16>                      attach_bsp_flags;
    u16                          unknown_2;
    string_id                    variant;
    be<u32>                      active_change_colors;
    std::array<be<u32>, 4>       change_colors;

    /*! Whether the level creates it when it loads */
    inline bool placed_at_load() const
    {
        return !stl_types::any_flag_of(
            placement_flags.value(),
            placement_flags_t::not_automatically | placement_flags_t::never_placed);
    }

    /*! Whether it exists in structure BSP `bsp`; no flags means all */
    inline bool in_bsp(i16 bsp) const
    {
        return bsp >= 0 && bsp < 16 && in_bsps(1u << bsp);
    }

    /*! Whether it exists in any of the structure BSPs in `mask` */
    inline bool in_bsps(u32 mask) const
    {
        u16 const flags = bsp_flags;
        return !flags || (flags & mask);
    }

    /*! Scale, with 0 read as 1 */
    inline f32 scale_or_one() const
    {
        f32 const s = scale;
        return s > 0.f ? s : 1.f;
    }

    /*! Yaw, pitch and roll: turns about +Z, then +Y, then +X */
    Quatf orientation() const;

    /*! Position, orientation and scale */
    Matf4 transform() const;
};

static_assert(offsetof(object_placement_t, rotation) == 0x14);
static_assert(offsetof(object_placement_t, bsp_flags) == 0x32);
static_assert(offsetof(object_placement_t, origin_bsp) == 0x3C);
static_assert(offsetof(object_placement_t, variant) == 0x54);
static_assert(sizeof(object_placement_t) == 0x6C);

/*! The game types an object is for, none meaning all */
enum class game_engine_flags_t : u16
{
    none             = 0x0,
    capture_the_flag = 0x1,
    slayer           = 0x2,
    oddball          = 0x4,
    king_of_the_hill = 0x8,
    juggernaut       = 0x10,
    territories      = 0x20,
    assault          = 0x40,
    vip              = 0x80,
    infection        = 0x100,
    target_training  = 0x200,
};
C_FLAGS(game_engine_flags_t, u16);

struct scenery_placement_t
{
    static constexpr u16 neutral_team = 8;

    object_placement_t      object;
    std::array<u8, 0x18>    unknown_0;
    be<game_engine_flags_t> game_engines;
    be<u16>                 team;
    std::array<u8, 0x2C>    unknown_1;
};

static_assert(offsetof(scenery_placement_t, game_engines) == 0x84);

static_assert(sizeof(scenery_placement_t) == 0xB4);

/*! Placements of other object types: the same head up to the variant, then
 * their own fields. Machines diverge after 0x54. */
template<size_t Size>
struct placement_t
{
    object_placement_t                object;
    std::array<u8, Size - sizeof(object_placement_t)> unknown_0;
};

/*! Sound scenery: the head up to 0x54 holds, its own volume type, height,
 * distance and cone overrides take the place of the variant */
using sound_scenery_placement_t = placement_t<0x70>;

using biped_placement_t     = placement_t<0x74>;
using vehicle_placement_t   = placement_t<0xA8>;
using machine_placement_t   = placement_t<0x70>;
using crate_placement_t     = placement_t<0xB0>;

/*! Its own fields start where others have their change colours */
struct equipment_placement_t : placement_t<0x8C>
{
    /*! Seconds until multiplayer puts it back once taken, 0 = never */
    inline i16 spawn_time() const
    {
        return static_cast<i16>(object.change_colors[2].value() >> 16);
    }
};

static_assert(sizeof(equipment_placement_t) == 0x8C);

struct weapon_placement_t
{
    object_placement_t   object;
    std::array<u8, 0x14> unknown_0;
    be<i16>              spawn_time_raw;
    std::array<u8, 0x26> unknown_1;

    /*! Seconds until multiplayer puts it back once taken, 0 = never */
    inline i16 spawn_time() const
    {
        return spawn_time_raw.value();
    }
};

static_assert(offsetof(weapon_placement_t, spawn_time_raw) == 0x80);
static_assert(sizeof(weapon_placement_t) == 0xA8);

struct starting_location_t
{
    be<Vecf3> position;
    be<Vecf2> facing; /*!< yaw, pitch in radians */
    be<i16>   bsp;
    be<i16>   player_type;
};

static_assert(sizeof(starting_location_t) == 0x18);

/*! What a player spawns with */
struct starting_profile_t
{
    std::array<char, 0x20> name;
    be<f32>                health_damage;
    be<f32>                shield_damage;
    tag_reference<>          primary_weapon;
    be<i16>                primary_rounds_loaded;
    be<i16>                primary_rounds_total;
    tag_reference<>          secondary_weapon;
    be<i16>                secondary_rounds_loaded;
    be<i16>                secondary_rounds_total;
    std::array<u8, 4>      grenade_counts; /*!< frag, plasma, spike, firebomb */
};

static_assert(sizeof(starting_profile_t) == 0x54);

enum class multiplayer_object_flags_t : u16
{
    none                 = 0x0,
    editor_only          = 0x1, /*!< Forge and spawn helpers */
    initial_player_spawn = 0x2,
    fixed_boundary       = 0x4,
};
C_FLAGS(multiplayer_object_flags_t, u16);

enum class multiplayer_object_type_t : u8
{
    ordinary = 0,
    weapon,
    grenade,
    projectile,
    powerup,
    equipment,
    light_land_vehicle,
    heavy_land_vehicle,
    flying_vehicle,
    teleporter_two_way,
    teleporter_sender,
    teleporter_receiver,
    player_spawn_location,
    player_respawn_zone,
    oddball_spawn_location,
    ctf_flag_spawn_location,
    target_spawn_location,
    ctf_flag_return_area,
    koth_hill_area,
    infection_safe_area,
    territory_area,
    vip_influence_area,
    vip_destination_zone,
    juggernaut_destination_zone,
};

struct multiplayer_object_t
{
    be<game_engine_flags_t>        game_engines;
    multiplayer_object_type_t      type;
    u8                             teleporter_passability;
    be<multiplayer_object_flags_t> flags;
    u16                            unknown_0;
    be<i16>                        default_spawn_time; /*!< Seconds, where its placement has none */
    std::array<u8, 0xBA>           unknown_1;
};

static_assert(offsetof(multiplayer_object_t, default_spawn_time) == 0x8);
static_assert(sizeof(multiplayer_object_t) == 0xC4);

/*! Something attached at a marker of an object's model: a light, an
 * effect, a looping sound */
struct object_attachment_t
{
    tag_reference<> type;
    string_id     marker;
    be<i16>       change_color;
    be<i16>       unknown_0;
    string_id     primary_scale;
    string_id     secondary_scale;
};

static_assert(sizeof(object_attachment_t) == 0x20);

/*! object ("obje") head, shared by scen, bloc, mach, ...: the model and
 * how multiplayer treats it */
/*! A starting colour of a change colour: picked by weight, between the bounds */
struct change_color_permutation_t
{
    be<f32>   weight;
    be<Vecf3> lower_bound;
    be<Vecf3> upper_bound;
    string_id variant; /*!< Empty: any model variant */
};

static_assert(sizeof(change_color_permutation_t) == 0x20);

/*! One of an object's change colours (primary, secondary, ...) */
struct change_color_t
{
    tag_block<change_color_permutation_t> initial_permutations;
    tag_block<std::array<u8, 0x28>>       functions;
};

static_assert(sizeof(change_color_t) == 0x18);

enum class sweetener_mode_t : u8
{
    default_,
    enabled,
    disabled,
};

/*! What a material sounds or looks like for one kind of effect */
struct material_response_t
{
    tag_reference<> tag;
    tag_reference<> secondary;
    string_id       material; /*!< Global material name */
    be<i16>         material_index;
    sweetener_mode_t sweetener_mode;
    u8              unknown_0;
};

static_assert(sizeof(material_response_t) == 0x28);

/*! One kind of effect (a footstep, ...), per material */
struct material_effect_t
{
    tag_block<std::array<u8, 0x2C>> old_materials;
    tag_block<material_response_t>  sounds;
    tag_block<material_response_t>  effects;
};

static_assert(sizeof(material_effect_t) == 0x24);

/*! material_effects ("foot"): an object's footsteps and impacts by the
 * material they land on; animation events index the effects */
struct material_effects_t
{
    static constexpr tag_class_t tag_class = tag_class_t::foot;

    tag_block<material_effect_t> effects;
};

struct object_t
{
    std::array<u8, 0x34>            unknown_0;
    tag_reference<>                   model;
    std::array<u8, 0x3C>            unknown_1;
    tag_reference<>                 material_effects; /*!< foot */
    std::array<u8, 0x2C>            unknown_6;
    tag_block<object_attachment_t>  attachments;
    std::array<u8, 0xC>             unknown_2;
    tag_block<change_color_t>       change_colors;
    std::array<u8, 0xC>             unknown_3;
    tag_block<multiplayer_object_t> multiplayer;

    inline bool editor_only(tag_magic const& magic) const
    {
        for(auto const& mp :
            multiplayer.data(magic).value_or(Span<multiplayer_object_t const>()))
            if(enum_helpers::feval(
                   mp.flags.value(), multiplayer_object_flags_t::editor_only))
                return true;
        return false;
    }
};

static_assert(sizeof(object_t) == 0xF8);
static_assert(offsetof(object_t, model) == 0x34);
static_assert(offsetof(object_t, material_effects) == 0x80);
static_assert(offsetof(object_t, attachments) == 0xBC);
static_assert(offsetof(object_t, change_colors) == 0xD4);

enum class damage_flags_t : u32
{
    none                                = 0x0,
    does_not_hurt_owner                 = 0x1,
    can_cause_headshots                 = 0x2,
    pings_resistant_units               = 0x4,
    does_not_hurt_friends               = 0x8,
    does_not_ping_units                 = 0x10,
    detonates_explosives                = 0x20,
    only_hurts_shields                  = 0x40,
    causes_flaming_death                = 0x80,
    damage_indicators_always_point_down = 0x100,
    skips_shields                       = 0x200,
    only_hurts_one_infection_form       = 0x400,
    transfer_damage_always_uses_minimum = 0x800,
    infection_form_pop                  = 0x1000,
    ignore_seat_scale_for_direct_damage = 0x2000,
    forces_hard_ping_if_body_damage     = 0x4000,
    does_not_hurt_players               = 0x8000,
    does_not_overcombine                = 0x10000,
    enables_special_death               = 0x20000,
    cannot_cause_betrayals              = 0x40000,
    uses_old_emp_behavior               = 0x80000,
    ignores_damage_resistance           = 0x100000,
    force_special_kill_on_death         = 0x200000,
    cause_magic_deceleration            = 0x400000,
};
C_FLAGS(damage_flags_t, u32);

/*! damage effect ("jpt!"), as far as how much it hurts */
struct damage_effect_t
{
    static constexpr tag_class_t tag_class = tag_class_t::jpt;

    be<Vecf2>            radius; /*!< Full damage within x, none past y */
    std::array<u8, 0xC>  unknown_0;
    be<damage_flags_t>   damage_flags;
    std::array<u8, 4>    unknown_1;
    be<f32>              damage_lower_bound;
    be<Vecf2>            damage_upper_bound;
    std::array<u8, 0x18> unknown_2;
    be<f32>              instantaneous_acceleration;
    std::array<u8, 0xC>  unknown_3;
    string_id            general_damage;
    string_id            specific_damage;
};

static_assert(offsetof(damage_effect_t, damage_lower_bound) == 0x1C);
static_assert(offsetof(damage_effect_t, instantaneous_acceleration) == 0x40);
static_assert(offsetof(damage_effect_t, general_damage) == 0x50);

enum class character_weapons_flags_t : u32
{
    none                            = 0x0,
    bursting_inhibits_movement      = 0x1,
    must_crouch_to_shoot            = 0x2,
    use_extended_safe_to_save_range = 0x4,
    fixed_aiming_vector             = 0x8,
    aim_at_feet                     = 0x10,
};
C_FLAGS(character_weapons_flags_t, u32);

struct character_weapons_t
{
    be<character_weapons_flags_t> flags;
    tag_reference<>        weapon;
    std::array<u8, 0xCC>   unknown_0;
};

static_assert(sizeof(character_weapons_t) == 0xE0);

/*! character ("char"), as far as what it is and what it carries; empty
 * fields are its parent's */
struct character_t
{
    static constexpr tag_class_t tag_class = tag_class_t::char_;

    be<u32>                        flags; /* TODO: bits unknown */
    tag_reference<>                parent;
    tag_reference<>                unit;
    std::array<u8, 0x150>          unknown_0;
    tag_block<character_weapons_t> weapons;
};

static_assert(offsetof(character_t, unit) == 0x14);
static_assert(offsetof(character_t, weapons) == 0x174);

enum class projectile_flags_t : u32
{
    none                                = 0x0,
    oriented_along_velocity             = 0x1,
    ai_must_use_ballistic_aiming        = 0x2,
    detonation_maximum_time_if_attached = 0x4,
    has_super_combining_explosion       = 0x8,
    damage_scales_based_on_distance     = 0x10,
    travels_instantaneously             = 0x20,
    steering_adjusts_orientation        = 0x40,
    dont_noise_up_steering              = 0x80,
    can_track_behind_itself             = 0x100,
    robotron_steering                   = 0x200,
    affected_by_phantom_volumes         = 0x400,
    expensive_chubby_test               = 0x800,
    notifies_target_units               = 0x1000,
    use_ground_detonation_when_attached = 0x2000,
    ai_minor_tracking_threat            = 0x4000,
    dangerous_when_inactive             = 0x8000,
    ai_stimulus_when_attached           = 0x10000,
    overpenetration_detonation          = 0x20000,
    no_impact_effects_on_bounce         = 0x40000,
    rc1_overpenetration_fixes           = 0x80000,
};
C_FLAGS(projectile_flags_t, u32);

/*! What starts a projectile's timer, as Halo 2's */
enum class detonation_timer_t : u16
{
    immediately,
    after_first_bounce_off_floor,
    when_at_rest,
    after_first_bounce_off_any_surface,
};

/*! What a projectile does where it lands */
enum class projectile_response_t : u16
{
    impact_detonate,
    fizzle,
    overpenetrate,
    attach,
    bounce,
    bounce_dud,
    fizzle_ricochet,
    turn_physical,
};

enum class response_flags_t : u16
{
    none                       = 0x0,
    only_against_units         = 0x1,
    never_against_units        = 0x2,
    never_against_wuss_players = 0x4,
};
C_FLAGS(response_flags_t, u16);

/*! How a projectile answers landing on one global material */
struct projectile_material_t
{
    be<u16>                   flags; /*!< 0x1: cannot be overpenetrated */
    be<projectile_response_t> default_response;
    string_id                 material;
    be<i16>                   material_index;
    be<i16>                   unknown_0;
    be<projectile_response_t> potential_response;
    be<response_flags_t>      response_flags;
    be<f32>                   chance_fraction;
    be<Vecf2>                 between_angle; /*!< Radians */
    be<Vecf2>                 and_velocity;  /*!< World units per second */
    be<u16>                   scale_effects_by;
    be<i16>                   unknown_1;
    be<f32>                   angular_noise;
    be<f32>                   velocity_noise;
    be<f32>                   initial_friction;
    be<f32>                   maximum_distance;
    be<f32>                   parallel_friction;
    be<f32>                   perpendicular_friction;
};

static_assert(offsetof(projectile_material_t, potential_response) == 0xC);
static_assert(offsetof(projectile_material_t, parallel_friction) == 0x38);
static_assert(sizeof(projectile_material_t) == 0x40);

/*! projectile ("proj"), as far as flying goes */
struct projectile_t
{
    static constexpr tag_class_t tag_class = tag_class_t::proj;

    object_t               object;
    be<projectile_flags_t> projectile_flags;
    be<detonation_timer_t> detonation_timer_starts;
    be<u16>                impact_noise;
    be<f32>                collision_radius;
    be<f32>                arming_time;
    be<f32>                danger_radius;
    be<Vecf2>              timer; /*!< Seconds */
    be<f32>                minimum_velocity;
    be<f32>                maximum_range;
    be<f32>                bounce_maximum_range;
    be<u16>                detonation_noise;
    be<i16>                super_detonation_projectile_count;
    be<f32>                super_detonation_time;
    tag_reference<>        detonation_started;         /*!< effe */
    tag_reference<>        airborne_detonation_effect; /*!< effe */
    tag_reference<>        ground_detonation_effect;   /*!< effe */
    tag_reference<>        detonation_damage;          /*!< jpt!, around where it goes off */
    tag_reference<>        attached_detonation_damage; /*!< jpt! */
    tag_reference<>        super_detonation;           /*!< effe */
    tag_reference<>        super_detonation_damage;    /*!< jpt! */
    tag_reference<>        detonation_sound;
    std::array<u8, 0x48>   unknown_0;
    tag_reference<>        impact_damage; /*!< jpt! */
    std::array<u8, 0x24>   unknown_1;
    be<f32>                air_gravity_scale;
    be<Vecf2>              air_damage_range;
    be<f32>                water_gravity_scale;
    be<Vecf2>              water_damage_range;
    be<f32>                initial_velocity; /*!< World units per second */
    be<f32>                final_velocity;
    std::array<u8, 0x8>    unknown_2;
    be<Vecf2>              guided_angular_velocity; /*!< Radians per second */
    std::array<u8, 0x1C>   unknown_3;
    tag_block<projectile_material_t> material_responses;
};

static_assert(offsetof(projectile_t, projectile_flags) == 0xF8);
static_assert(offsetof(projectile_t, timer) == 0x10C);
static_assert(offsetof(projectile_t, airborne_detonation_effect) == 0x138);
static_assert(offsetof(projectile_t, detonation_damage) == 0x158);
static_assert(offsetof(projectile_t, detonation_sound) == 0x198);
static_assert(offsetof(projectile_t, impact_damage) == 0x1F0);
static_assert(offsetof(projectile_t, air_gravity_scale) == 0x224);
static_assert(offsetof(projectile_t, initial_velocity) == 0x23C);
static_assert(offsetof(projectile_t, guided_angular_velocity) == 0x24C);
static_assert(offsetof(projectile_t, material_responses) == 0x270);
static_assert(offsetof(object_t, multiplayer) == 0xEC);

/*! A weapon's first-person model and animations, per player representation */
struct weapon_first_person_t
{
    tag_reference<> model;      /*!< mode */
    tag_reference<> animations; /*!< jmad */
};

static_assert(sizeof(weapon_first_person_t) == 0x20);

/*! biped ("bipd"), as far as moving one goes */
struct biped_t
{
    static constexpr tag_class_t tag_class = tag_class_t::bipd;

    object_t              object;
    std::array<u8, 4>     unit_0; /*!< unit_t, mostly not decoded */
    be<i16>               default_team; /*!< As a squad's team; 0: none */
    std::array<u8, 0x16A> unit_1;
    tag_block<tag_reference<>> hud_interfaces; /*!< chdt */
    std::array<u8, 0xC>   unit_3;
    be<f32>               grenade_velocity; /*!< World units per second */
    std::array<u8, 0x94>  unit_2;
    be<f32>               jump_velocity; /*!< World units per second */
    std::array<u8, 0x1C>  unknown_0;
    be<f32>               standing_camera_height;
    be<f32>               crouching_camera_height;
    be<f32>               crouch_transition_time;
    std::array<u8, 0x4C>  unknown_1;
    be<f32>               height_standing;
    be<f32>               height_crouching;
    be<f32>               radius;
    std::array<u8, 0x34>  unknown_2;
    be<f32>               maximum_slope_angle;
    std::array<u8, 0x18>  unknown_3;
    be<f32>               cosine_maximum_slope_angle;
    std::array<u8, 0xF0>  unknown_4;
};

static_assert(offsetof(biped_t, default_team) == 0xFC);
static_assert(offsetof(biped_t, hud_interfaces) == 0x268);
static_assert(offsetof(biped_t, grenade_velocity) == 0x280);
static_assert(offsetof(biped_t, jump_velocity) == 0x318);
static_assert(offsetof(biped_t, standing_camera_height) == 0x338);
static_assert(offsetof(biped_t, height_standing) == 0x390);
static_assert(offsetof(biped_t, maximum_slope_angle) == 0x3D0);
static_assert(offsetof(biped_t, cosine_maximum_slope_angle) == 0x3EC);
static_assert(sizeof(biped_t) == 0x4E0);

/*! trak: a chase camera's path */
struct camera_track_t
{
    static constexpr tag_class_t tag_class = tag_class_t::trak;

    be<u32>                                             flags; /* TODO: bits unknown */
    tag_block<camera_control_point_t<std::endian::big>> control_points;
};

static_assert(sizeof(camera_track_t) == 0x10);

struct powered_seat_t
{
    be<f32> driver_powerup_time;
    be<f32> driver_powerdown_time;
};

/*! A place in a vehicle or turret */
struct seat_t
{
    be<unit_seat_flags_t>      flags;
    string_id                  seat_animation;
    string_id                  seat_marker_name;
    string_id                  entry_marker_name;
    std::array<u8, 0x30>       unknown_0; /*!< Boarding, acceleration */
    be<i16>                    ai_seat_type;
    be<i16>                    boarding_seat;
    std::array<u8, 0x28>       unknown_1; /*!< Turn rates */
    string_id                  camera_marker_name;
    string_id                  camera_submerged_marker_name;
    be<f32>                    pitch_auto_level;
    be<Vecf2>                  pitch_range;
    tag_block<tag_reference<>> camera_tracks;
    std::array<u8, 0x18>       unknown_2; /*!< Camera springs */
    tag_block<tag_reference<>> hud_interfaces;
    string_id                  enter_seat_string;
    be<Vecf2>                  yaw_range;
    tag_reference<>            built_in_gunner;
    be<f32>                    entry_radius;
    be<f32>                    entry_marker_cone_angle;
    be<f32>                    entry_marker_facing_angle;
    be<f32>                    maximum_relative_velocity;
    string_id                  invisible_seat_region;
    be<i32>                    invisible_seat_region_index;
};

static_assert(offsetof(seat_t, camera_marker_name) == 0x6C);
static_assert(offsetof(seat_t, camera_tracks) == 0x80);
static_assert(offsetof(seat_t, enter_seat_string) == 0xB0);
static_assert(sizeof(seat_t) == 0xE4);

/*! How a vehicle of each kind drives: a tag has the block of its own kind */
struct human_tank_t
{
    std::array<u8, 0x2C>               unknown_0; /*!< Turning by differential */
    be<f32>                            engine_moment;
    be<f32>                            engine_maximum_angular_velocity;
    tag_block<gear_t<std::endian::big>> gears;
    tag_reference<>                    gear_shift_sound;
    be<f32>                            wheel_circumference;
    be<f32>                            gravity_adjust;
};

static_assert(sizeof(human_tank_t) == 0x58);

struct human_jeep_t
{
    be<f32>                            overdampen_cusp_angle;
    be<f32>                            overdampen_exponent;
    be<f32>                            maximum_left_turn;
    be<f32>                            maximum_right_turn;
    be<f32>                            turn_rate;
    be<f32>                            engine_moment;
    be<f32>                            engine_maximum_angular_velocity;
    tag_block<gear_t<std::endian::big>> gears;
    tag_reference<>                    gear_shift_sound;
    be<f32>                            wheel_circumference;
    be<f32>                            gravity_adjust;
};

static_assert(sizeof(human_jeep_t) == 0x40);

struct vehicle_speeds_t
{
    be<f32> maximum_forward_speed;
    be<f32> maximum_reverse_speed;
    be<f32> speed_acceleration;
    be<f32> speed_deceleration;
    be<f32> maximum_left_slide;
    be<f32> maximum_right_slide;
    be<f32> slide_acceleration;
    be<f32> slide_deceleration;
};

struct human_plane_t
{
    vehicle_speeds_t     speeds;
    std::array<u8, 0x2C> unknown_0; /*!< Rising, thrust, roll */
};

static_assert(sizeof(human_plane_t) == 0x4C);

struct alien_scout_t
{
    be<f32>              overdampen_cusp_angle;
    be<f32>              overdampen_exponent;
    vehicle_speeds_t     speeds;
    std::array<u8, 0x48> unknown_0; /*!< Engine functions */
};

static_assert(sizeof(alien_scout_t) == 0x70);

struct alien_fighter_t
{
    be<f32>              overdampen_cusp_angle;
    be<f32>              overdampen_exponent;
    be<f32>              maximum_left_turn;
    be<f32>              maximum_right_turn;
    be<f32>              turn_rate;
    vehicle_speeds_t     speeds;
    std::array<u8, 0x30> unknown_0; /*!< Tricks, boosting */
};

static_assert(sizeof(alien_fighter_t) == 0x64);

/*! Hornets and falcons */
struct vtol_t
{
    be<f32>              maximum_left_turn;
    be<f32>              maximum_right_turn;
    be<f32>              turn_rate;
    std::array<u8, 0x68> unknown_0; /*!< Lift, drag */
};

static_assert(sizeof(vtol_t) == 0x74);

struct chopper_t
{
    be<f32>                            overdampen_cusp_angle;
    be<f32>                            overdampen_exponent;
    be<f32>                            maximum_left_turn;
    be<f32>                            maximum_right_turn;
    be<f32>                            turn_rate;
    be<f32>                            engine_moment;
    be<f32>                            engine_maximum_angular_velocity;
    tag_block<gear_t<std::endian::big>> gears;
    std::array<u8, 0x48>               unknown_0;
};

static_assert(sizeof(chopper_t) == 0x70);

/*! vehicle ("vehi"), as far as riding and driving one goes */
struct vehicle_t
{
    static constexpr tag_class_t tag_class = tag_class_t::vehi;

    object_t                             object;
    std::array<u8, 0x190>                unit_0;
    tag_block<powered_seat_t>            powered_seats;
    tag_block<tag_reference<>>           weapons;
    tag_block<seat_t>                    seats;
    std::array<u8, 0x64>                 unit_1;
    tag_block<human_tank_t>              tank;
    tag_block<human_jeep_t>              jeep;
    tag_block<human_plane_t>             plane;
    tag_block<alien_scout_t>             scout;
    tag_block<alien_fighter_t>           fighter;
    tag_block<u8>                        turret;
    tag_block<u8>                        mantis;
    tag_block<vtol_t>                    vtol;
    tag_block<chopper_t>                 chopper;
    tag_block<u8>                        guardian;
    be<u32>                              physics_flags; /* TODO: bits unknown */
    be<f32>                              ground_friction;
    be<f32>                              ground_depth;
    be<f32>                              ground_damp_factor;
    be<f32>                              ground_moving_friction;
    be<Vecf2>                            ground_maximum_slope;
    be<f32>                              maximum_normal_force_contribution;
    be<f32>                              anti_gravity_bank_lift;
    be<f32>                              steering_bank_reaction_scale;
    be<f32>                              gravity_scale;
    be<f32>                              radius;
    std::array<be<f32>, 3>               update_limits;
    tag_block<anti_gravity_point_t<std::endian::big>> anti_gravity_points;
    tag_block<friction_point_t<std::endian::big>>     friction_points;
    tag_block<u8>                        phantom_shapes; /*!< elem 0x330 */
};

static_assert(offsetof(vehicle_t, powered_seats) == 0x288);
static_assert(offsetof(vehicle_t, seats) == 0x2A0);
static_assert(offsetof(vehicle_t, tank) == 0x310);
static_assert(offsetof(vehicle_t, chopper) == 0x370);
static_assert(offsetof(vehicle_t, ground_friction) == 0x38C);
static_assert(offsetof(vehicle_t, anti_gravity_points) == 0x3C4);

/*! An ammo pack for a magazine */
struct magazine_equipment_t
{
    be<i16>         rounds; /*!< 0 = all it can hold */
    be<i16>         unknown_0;
    tag_reference<> equipment;
};

static_assert(sizeof(magazine_equipment_t) == 0x14);

/*! A weapon's magazine, as far as loading and reloading go */
struct magazine_t
{
    be<u32>                flags;
    be<i16>                rounds_recharged;
    be<i16>                rounds_total_initial;
    be<i16>                rounds_total_maximum;
    be<i16>                rounds_loaded_maximum;
    be<i16>                rounds_inventory_maximum;
    be<i16>                unknown_0;
    be<f32>                reload_time;
    be<i16>                rounds_reloaded;
    be<i16>                unknown_1;
    be<f32>                chamber_time;
    std::array<u8, 0x58>   unknown_2; /*!< Effects */
    tag_block<magazine_equipment_t> equipment;
};

static_assert(sizeof(magazine_t) == 0x80);

enum class trigger_behavior_t : u16
{
    spew = 0,
    latch,
    latch_autofire,
    charge,
    latch_zoom,
    latch_rocketlauncher,
    spew_charge,
    sword_charge,
};

/*! A weapon's trigger: how it is pulled, and the barrels it fires */
struct trigger_t
{
    be<u32>                flags;
    be<u16>                input;
    be<trigger_behavior_t> behavior;
    be<i16>                primary_barrel;
    be<i16>                secondary_barrel;
    be<u16>                prediction;
    be<i16>                unknown_0;
    be<f32>                autofire_time;
    be<f32>                autofire_throw;
    be<u16>                secondary_action;
    be<u16>                primary_action;
    be<f32>                charging_time;
    be<f32>                charged_time;
    be<u16>                overcharged_action;
    be<i16>                cancelled_trigger_throw;
    std::array<u8, 0x68>   unknown_1; /*!< Effects, lock-on */
};

static_assert(sizeof(trigger_t) == 0x90);

/*! What a barrel plays as it fires, by shot count */
struct barrel_firing_effect_t
{
    std::array<be<i16>, 2> shot_count; /*!< Lower, upper */
    tag_reference<>        firing_effect;
    tag_reference<>        misfire_effect;
    tag_reference<>        empty_effect;
    tag_reference<>        secondary_firing_effect;
    std::array<u8, 0x80>   unknown_0; /*!< Damage effects */
};

static_assert(sizeof(barrel_firing_effect_t) == 0xC4);

enum class barrel_prediction_t : u16
{
    none,
    continuous,
    instant,
};

enum class firing_noise_t : u16
{
    silent,
    medium,
    loud,
    shout,
    quiet,
};

/*! How a shot's projectiles spread */
enum class distribution_function_t : u16
{
    point,
    horizontal_fan,
};

/*! A weapon's barrel: its rate, rounds and magazine */
struct barrel_t
{
    be<u32>                flags;
    be<Vecf2>              rounds_per_second;
    be<f32>                acceleration_time;
    be<f32>                deceleration_time;
    be<f32>                barrel_spin_scale;
    be<f32>                blurred_rate_of_fire;
    std::array<be<i16>, 2> shots_per_fire;
    be<f32>                fire_recovery_time;
    be<f32>                soft_recovery_fraction;
    be<i16>                magazine;
    be<i16>                rounds_per_shot;
    be<i16>                minimum_rounds_loaded;
    be<i16>                rounds_between_tracers;
    be<u32>                optional_barrel_marker_name;
    be<barrel_prediction_t> prediction_type;
    be<firing_noise_t>     firing_noise;
    be<f32>                error_acceleration_time;
    be<f32>                error_deceleration_time;
    std::array<u8, 0x24>   unknown_0;
    be<f32>                minimum_error; /*!< Radians */
    be<Vecf2>              error_angle;   /*!< Radians, at rest .. firing */
    be<f32>                dual_wield_damage_scale;
    be<distribution_function_t> distribution_function;
    be<i16>                projectiles_per_shot;
    be<f32>                distribution_angle; /*!< Radians */
    be<f32>                minimum_error_2;
    be<Vecf2>              error_angle_2;
    std::array<u8, 0x10>   unknown_1;
    tag_reference<>        projectile; /*!< proj */
    std::array<u8, 0x38>   unknown_7; /*!< Secondary projectile, damage */
    be<f32>                illumination_recovery_time;
    be<f32>                heat_generated_per_round;
    be<f32>                age_generated_per_round;
    std::array<u8, 0x3C>   unknown_2; /*!< Angle change, recovery rates */
    tag_block<barrel_firing_effect_t> firing_effects;
};

static_assert(offsetof(barrel_t, magazine) == 0x28);
static_assert(offsetof(barrel_t, error_acceleration_time) == 0x38);
static_assert(offsetof(barrel_t, minimum_error) == 0x64);
static_assert(offsetof(barrel_t, projectiles_per_shot) == 0x76);
static_assert(offsetof(barrel_t, projectile) == 0x98);
static_assert(offsetof(barrel_t, error_angle_2) == 0x80);
static_assert(offsetof(barrel_t, firing_effects) == 0x128);
static_assert(offsetof(barrel_t, illumination_recovery_time) == 0xE0);
static_assert(sizeof(barrel_t) == 0x134);

/*! Multiplayer's powerups, by colour */
enum class powerup_flavor_t : u32
{
    red = 0,
    blue,
    yellow, /*!< Its traits are the game type's */
};

/*! equipment ("eqip"): grenades to pick up, and what can be deployed */
struct equipment_t
{
    static constexpr tag_class_t tag_class = tag_class_t::eqip;

    object_t                          object;
    std::array<u8, 0x1D0 - sizeof(object_t)> unknown_0;
    tag_block<be<powerup_flavor_t>>   multiplayer_powerup;
    std::array<u8, 0x64>              unknown_2;
    tag_reference<>                   pickup_sound;
    std::array<u8, 0x30>              unknown_1; /*!< Activation effects */
};

static_assert(offsetof(equipment_t, multiplayer_powerup) == 0x1D0);
static_assert(offsetof(equipment_t, pickup_sound) == 0x240);
static_assert(sizeof(equipment_t) == 0x280);

/*! weapon ("weap") */
struct weapon_t
{
    static constexpr tag_class_t tag_class = tag_class_t::weap;

    object_t                         object;
    std::array<u8, 0xEC>             unknown_0;
    be<f32>                          heat_recovery_threshold;
    be<f32>                          overheated_threshold;
    be<f32>                          heat_detonation_threshold;
    be<f32>                          heat_detonation_fraction;
    be<f32>                          heat_loss_per_second;
    be<f32>                          heat_illumination;
    be<f32>                          overheated_heat_loss_per_second;
    std::array<u8, 0x1C0>            unknown_1;
    tag_reference<>                  pickup_sound;
    std::array<u8, 0x2C>             unknown_4;
    string_id                        weapon_class; /*!< Its holder's stance, e.g. rifle */
    string_id                        weapon_name;
    std::array<u8, 0x18>             unknown_3;
    tag_block<weapon_first_person_t> first_person;
    tag_reference<>                  hud_interface;
    tag_block<u8>                    predicted_resources;
    tag_block<magazine_t>            magazines;
    tag_block<trigger_t>             triggers;
    tag_block<barrel_t>              barrels;
    std::array<u8, 0x70>             unknown_2;
    be<Vecf3>                        first_person_offset;
};

static_assert(offsetof(weapon_t, heat_recovery_threshold) == 0x1E4);
static_assert(offsetof(weapon_t, heat_loss_per_second) == 0x1F4);
static_assert(offsetof(weapon_t, pickup_sound) == 0x3C0);
static_assert(offsetof(weapon_t, weapon_class) == 0x3FC);
static_assert(offsetof(weapon_t, first_person) == 0x41C);
static_assert(offsetof(weapon_t, magazines) == 0x444);
static_assert(offsetof(weapon_t, barrels) == 0x45C);
static_assert(offsetof(weapon_t, first_person_offset) == 0x4D8);

enum class light_type_t : u16
{
    sphere  = 0,
    frustum = 1,
};

/*! A function a light's colour or intensity follows, as an input (or a
 * constant) maps through it; see function_t */
struct light_function_t
{
    string_id      input;
    string_id      range;
    be<u16>        output_modifier;
    be<i16>        unknown_0;
    string_id      output_modifier_input;
    data_reference function;
};

static_assert(sizeof(light_function_t) == 0x24);

/*! light ("ligh"): a dynamic light, sphere or frustum */
struct light_t
{
    static constexpr tag_class_t tag_class = tag_class_t::ligh;

    be<u32>          flags;
    be<light_type_t> type;
    be<i16>          unknown_0;
    be<f32>          maximum_distance;
    be<f32>          frustum_near_width;
    be<f32>          frustum_height_scale;
    be<f32>          frustum_field_of_view;
    light_function_t color;
    light_function_t intensity;
    tag_reference<>    gel;
    be<f32>          distance_diffusion;
    be<f32>          angular_smoothness;
    be<f32>          percent_spherical;
    be<f32>          destroy_after;
    std::array<u8, 4> priority;
    tag_reference<>    lens_flare;
};

static_assert(offsetof(light_t, color) == 0x18);
static_assert(offsetof(light_t, intensity) == 0x3C);
static_assert(offsetof(light_t, gel) == 0x60);
static_assert(offsetof(light_t, lens_flare) == 0x84);

/*! A model's damage info, as far as how much it takes */
struct model_damage_response_t
{
    be<damage_response_type_t>  type;
    be<u16>                     constraint_damage;
    string_id                   constraint;
    be<damage_response_flags_t> flags;
    be<f32>                     damage_threshold; /*!< Of the section left, 1 = unhurt */
    tag_reference<>             generic_transition_effect;
    tag_reference<>             specific_transition_effect;
    tag_reference<>             transition_damage;
    string_id                   region;
    be<u16>                     new_state;
    be<i16>                     runtime_region;
    std::array<u8, 0x18>        unknown_0; /*!< Second region, markers, custom behaviour */
    be<f32>                     delay; /*!< s */
    tag_reference<>             delay_effect;
    string_id                   delay_marker;
    string_id                   ejecting_seat;
    be<f32>                     skip_fraction;
    string_id                   destroyed_child_marker;
    be<f32>                     total_damage_threshold;
};

static_assert(offsetof(model_damage_response_t, delay) == 0x60);
static_assert(sizeof(model_damage_response_t) == 0x88);

struct model_damage_section_t
{
    string_id                          name;
    be<damage_section_flags_t>         flags;
    be<f32>                            vitality_percentage;
    tag_block<model_damage_response_t> responses;
    std::array<u8, 0x2C>               unknown_0; /*!< Recharge, resurrection */
};

static_assert(sizeof(model_damage_section_t) == 0x44);

struct model_damage_info_t
{
    be<u32>              flags; /* TODO: not decoded */
    string_id            indirect_material_name;
    be<i16>              indirect_damage_section;
    std::array<u8, 0x1E> unknown_0;
    be<f32>              maximum_vitality;
    be<f32>              minimum_stun_damage;
    be<f32>              stun_time;     /*!< s unhurt before it comes back */
    be<f32>              recharge_time; /*!< s from nothing to full */
    be<f32>              recharge_fraction;
    std::array<u8, 0x40> unknown_1;
    be<f32>              maximum_shield_vitality;
    string_id            shield_material_name;
    be<f32>              shield_minimum_stun_damage;
    be<f32>              shield_stun_time;
    be<f32>              shield_recharge_time;
    std::array<u8, 0x34> unknown_2;
    tag_block<model_damage_section_t> damage_sections;
    std::array<u8, 0x30> unknown_3;
};

static_assert(offsetof(model_damage_info_t, damage_sections) == 0xC4);

static_assert(offsetof(model_damage_info_t, maximum_shield_vitality) == 0x7C);
static_assert(sizeof(model_damage_info_t) == 0x100);

/*! What a collision material of the model counts as */
struct model_material_t
{
    string_id name;
    be<i16>   unknown_0;
    be<i16>   damage_section;
    be<i16>   collision_global_material;
    be<i16>   damage_global_material;
    string_id global_material_name;
    be<i16>   global_material;
    be<i16>   unknown_1;
};

static_assert(sizeof(model_material_t) == 0x14);

/*! model ("hlmt"): the render model and its LOD, and how much it takes */
struct model_t
{
    static constexpr tag_class_t tag_class = tag_class_t::hlmt;

    tag_reference<>        render_model;
    tag_reference<>        collision_model;
    tag_reference<>        animation;
    tag_reference<>        physics_model;
    std::array<u8, 0x14> unknown_0;
    tag_reference<>        lod_render_model;
    std::array<u8, 0x18>   unknown_1;
    tag_block<model_material_t>    materials;
    tag_block<model_damage_info_t> damage_info;
};

static_assert(offsetof(model_t, lod_render_model) == 0x54);
static_assert(offsetof(model_t, damage_info) == 0x88);

} // namespace blam::elegy
