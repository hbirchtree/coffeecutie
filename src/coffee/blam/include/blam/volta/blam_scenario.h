#pragma once

#include "../common/placements.h"
#include "../common/tag_class.h"
#include "blam_actor.h"
#include "blam_base_types.h"
#include "blam_bsp_structures.h"
#include "blam_domain_ptrs.h"
#include "blam_file_header.h"
#include "blam_magic_data.h"
#include "blam_recorded_animation.h"
#include "blam_reference.h"
#include "blam_tag_classes.h"
#include "blam_tag_index.h"
#include "blam_tag_ref.h"
#include "blam_unit.h"
#include "hsc/blam_bytecode.h"
#include "hsc/bytecode_common_v12.h"
#include "peripherals/enum/helpers.h"
#include "peripherals/typing/vectors/glm_vector_types.h"

#include <cstddef>
#include <peripherals/stl/range.h>

namespace blam::ui {

struct unicode_string;

}

namespace blam::scn {

template<typename T>
/*!
 * \brief Encapsulates a base and reference reflexive group
 */
struct reflex_group
{
    reference<T>                       instances;
    reference<std::array<tagref_t, 3>> palette;
};

/*! A group's placements with the objects its palette names, each binding
 * as [placement, object] */
template<typename T>
inline auto placements(reflex_group<T> const& group, map_ptr const& magic)
{
    using entry_t      = std::array<tagref_t, 3>;
    auto const instances = group.instances.data(magic);
    auto const palette   = group.palette.data(magic);
    bool const ok        = !instances.has_error() && !palette.has_error();
    auto const block     = ok ? semantic::Span<T const>(instances.value()) : semantic::Span<T const>();
    auto const entries   = ok ? semantic::Span<entry_t const>(palette.value()) : semantic::Span<entry_t const>();
    return blam::placements(block, [entries](T const& placement) -> tagref_t const* {
        auto const* entry = placement.ref.resolve(entries);
        return entry ? &(*entry)[0] : nullptr;
    });
}

using scn_chunk = u8[100];

/* Data which is not part of the structures proper */

union local_actor_type
{
    i16 data;

    inline operator i16() const
    {
        return data;
    }

    inline bool valid() const
    {
        return data != -1;
    }
};

struct object_name
{
    bl_string name;
    u32       unknown;
};

struct alignas(4) object_spawn
{
    enum class spawn_flags : u16
    {
        none      = 0x0,
        automatic = 0x1,
        on_easy   = 0x2,
        on_normal = 0x4,
        on_hard   = 0x8,
    };

    enum bsp_flags_t : u16
    {
        none = 0x0,
    };

    block_index<std::array<tagref_t, 3>> ref; /*!< Into the group's palette */
    scenario_ptr<object_name> name;
    spawn_flags               flags;
    u16                       desired_permutation; // model permutation
    Vecf3                     pos;
    Vecf3                     rot;
    bsp_flags_t               bsp_flags;
    u16                       padding;
};

C_FLAGS(object_spawn::spawn_flags, u16)
C_FLAGS(object_spawn::bsp_flags_t, u16)

struct biped_spawn : object_spawn
{
    u32 padding[9];

    enum biped_flags_t : u16
    {
        none = 0x0,
        dead = 0x1,
    };

    f32           vitality;
    biped_flags_t biped_flags;
    u32           padding2[10];
};
C_FLAGS(biped_spawn::biped_flags_t, u16)

static_assert(offsetof(biped_spawn, vitality) == 0x48);
static_assert(offsetof(biped_spawn, biped_flags) == 0x4c);
static_assert(sizeof(biped_spawn) == 120);

struct vehicle_spawn : object_spawn
{
    u32 padding[9];

    enum biped_flags_t : u16
    {
        none = 0x0,
        dead = 0x1,
    };
    enum multiplayer_spawn_flags_t : u16
    {
        none_spawn      = 0x0,
        slayer_default  = 0x1,
        ctf_default     = 0x2,
        king_default    = 0x4,
        oddball_default = 0x8,
        unused_1        = 0x10,
        unused_2        = 0x20,
        unused_3        = 0x40,
        unused_4        = 0x80,
        slayer_allowed  = 0x100,
        ctf_allowed     = 0x200,
        king_allowed    = 0x400,
        oddball_allowed = 0x800,
        unused_5        = 0x1000,
        unused_6        = 0x2000,
        unused_7        = 0x4000,
        unused_8        = 0x8000,
    };

    f32                       vitality;
    biped_flags_t             biped_flags;
    u16                       padding2;
    u32                       padding3[2];

    i16                       team_index;
    multiplayer_spawn_flags_t spawn_flags;
    u32                       padding4[7];
};

C_FLAGS(vehicle_spawn::biped_flags_t, u16)
C_FLAGS(vehicle_spawn::multiplayer_spawn_flags_t, u16)

static_assert(offsetof(vehicle_spawn, vitality) == 0x48);
static_assert(offsetof(vehicle_spawn, team_index) == 0x58);
static_assert(offsetof(vehicle_spawn, spawn_flags) == 0x5a);
static_assert(sizeof(vehicle_spawn) == 120);

struct equip_spawn : object_spawn
{
    enum equip_flags_t : u16
    {
        none              = 0x0,
        initially_at_rest = 0x1, /* Not affected by gravity */
        obsolete          = 0x2, /* Unused? */
        does_accelerate   = 0x4, /* Not affected by explosions */
    };

    equip_flags_t equip_flags;
    u16           padding;
};

C_FLAGS(equip_spawn::equip_flags_t, u16)

static_assert(offsetof(equip_spawn, equip_flags) == 0x24);
static_assert(sizeof(equip_spawn) == 40);

struct scenery_spawn : object_spawn
{
    u32 unknown_[9];
};

static_assert(sizeof(scenery_spawn) == 72);

struct weapon_spawn : object_spawn
{
    enum weapon_flags_t : u16
    {
        none              = 0x0,
        initially_at_rest = 0x1, // no gravity
        obsolete          = 0x2,
        does_accelerate   = 0x4, // moves due to external force
    };

    u32            padding_[9];
    u16            rounds_left;   // rounds held in reserve
    u16            rounds_loaded; // rounds in the magazine
    weapon_flags_t weapon_flags;

    u16 padding__;
    u32 unknown_[3];
};

C_FLAGS(weapon_spawn::weapon_flags_t, u16)

static_assert(offsetof(weapon_spawn, rounds_left) == 0x48);
static_assert(offsetof(weapon_spawn, weapon_flags) == 0x4c);
static_assert(sizeof(weapon_spawn) == 92);

struct device_group
{
    enum class device_group_flags : u32
    {
        none         = 0x0,
        changes_once = 0x1,
    };

    bl_string          name;
    f32                initial_value;
    device_group_flags flags;
    u32                unk[3];
};

C_FLAGS(device_group::device_group_flags, u32);

enum class device_flags_t : u32
{
    none              = 0x0,
    initially_on      = 0x1,
    initially_off     = 0x2,
    changes_once      = 0x4,
    position_reversed = 0x8,
    not_usable        = 0x10,
};

C_FLAGS(device_flags_t, u32);

struct machine_spawn : object_spawn
{
    enum class machine_flags_t : u32
    {
        none                           = 0x0,
        does_not_operate_automatically = 0x1,
        one_sided                      = 0x2,
        never_appears_locked           = 0x4,
        opened_by_melee                = 0x8,
    };

    /* Devices skip four more bytes than the other blocks before their own
     * data, which starts at 0x28. */
    u32                        padding_;
    scenario_ptr<device_group> power_group;
    scenario_ptr<device_group> position_group;
    device_flags_t             device_flags;
    machine_flags_t            machine_flags;

    u32 padding[3];
};

C_FLAGS(machine_spawn::machine_flags_t, u32);
static_assert(offsetof(machine_spawn, power_group) == 0x28);
static_assert(offsetof(machine_spawn, machine_flags) == 0x30);
static_assert(sizeof(machine_spawn) == 64);

struct control : object_spawn
{
    enum class control_flags_t : u32
    {
        none                   = 0x0,
        usable_from_both_sides = 0x1,
    };

    u32                        padding_;
    scenario_ptr<device_group> power_group;
    scenario_ptr<device_group> position_group;
    device_flags_t             device_flags;
    control_flags_t            control_flags;
    i16 dont_touch_this;
    u16 padding2;
    u32 padding[2];
};

C_FLAGS(control::control_flags_t, u32);
static_assert(offsetof(control, power_group) == 0x28);
static_assert(offsetof(control, control_flags) == 0x30);
static_assert(sizeof(control) == 64);

struct light_fixture_spawn : object_spawn
{
    u32                        padding_;
    scenario_ptr<device_group> power_group;
    scenario_ptr<device_group> position_group;
    device_flags_t             device_flags;
    Vecf3                      color;
    f32                        intensity;
    f32                        falloff_angle;
    f32                        cutoff_angle;

    u32 padding[4];
};

static_assert(offsetof(light_fixture_spawn, power_group) == 0x28);
static_assert(offsetof(light_fixture_spawn, color) == 0x30);
static_assert(offsetof(light_fixture_spawn, intensity) == 0x3c);
static_assert(sizeof(light_fixture_spawn) == 88);

struct palette
{
    tagref_t tag;
    u8   unk[32];
};

struct weapon_instance
{
    u32      reserved1[8];
    u32      unknown;
    tagref_t something;
};

using weapon_tagref = reference<weapon_instance>;

// struct scenery
// {
//     u32                               count;
//     string_ref                        name;
//     u32                               padding[8];
//     tagref_typed_t<tag_class_t::mod2> model;
// };

struct device_machine : object
{
};

struct sound_scenery : object_spawn
{
    u32 padding[1];
};

static_assert(sizeof(sound_scenery) == 40);

struct player_starting_location
{
    Vecf3      pos;
    f32        rot;
    u16        team_index;
    u16        bsp_index;
    gamemode_t types[4];
    u32        padding[6];
};

static_assert(sizeof(player_starting_location) == 52);

struct multiplayer_flag
{
    enum flag_type_t : u16
    {
       ctf_flag,
       ctf_vehicle,
       oddball_spawn,
       race_track,
       race_vehicle,
       vegas_bank,
       teleport_from,
       teleport_to,
       hill_flag,
    };

    Vecf3       pos;
    f32         yaw;
    flag_type_t type;
    u16         team_index;
    tagref_t    weapon_group; // this might be yet another misnomer?
    u32         unk2[28];
};

static_assert(sizeof(multiplayer_flag) == 148);

struct item_permutation
{
    u32      padding_[8];
    f32      weight;
    tagref_t item;
};

struct item_collection
{
    static constexpr tag_class_t tag_class = tag_class_t::itmc;

    reference<item_permutation> items;
    u16                         spawn_time; // in seconds, 0 = default
    u16                         padding_;
};

struct multiplayer_equipment
{
    enum class equipment_flag : u32
    {
        none     = 0x0,
        levitate = 0x1,
    };

    equipment_flag flags;

    gamemode_t types[4];

    u16 team_idx;
    u16 spawn_time; // in seconds, 0 = default

    u32 padding[12];

    Vecf3    pos;
    f32      facing;
    tagref_t item;
    u32      unk3[12];
};

static_assert(sizeof(multiplayer_equipment) == 144);

C_FLAGS(multiplayer_equipment::equipment_flag, u16);

struct player_starting_profile
{
    bl_string name;
    f32       health_modifier;
    f32       shield_modifier;
    tagref_t  primary_weapon;
    u16       rounds1_loaded;
    u16       rounds1_total;
    tagref_t  secondary_weapon;
    u16       rounds2_loaded;
    u16       rounds2_total;
    u8        frag_grenades;
    u8        plasma_nades;
    u8        c_nades;
    u8        d_nades;
    u32       padding2[5];
};

static_assert(sizeof(player_starting_profile) == 104);

struct move_positions
{
    bl_string unk1[32];
    u8    unk2[4];
    u32       offset;
    u32       unk[5];
};

struct editor_comment
{
    Vecf3     position;
    bl_string comment;
};

struct trigger_volume
{
    u32       unk;
    bl_string name;
    f32       parameters[3]; /* unused */
    Vecf3     forward;
    Vecf3     up;
    Vecf3     position; /* a corner */
    Vecf3     extents;  /* along forward, left (up x forward) and up */

    inline bool contains(Vecf3 const& point) const
    {
        auto in = [](f32 v, f32 extent) {
            return extent >= 0.f ? v >= 0.f && v <= extent : v <= 0.f && v >= extent;
        };
        Vecf3 const local = point - position;
        Vecf3 const left{
            up.y * forward.z - up.z * forward.y,
            up.z * forward.x - up.x * forward.z,
            up.x * forward.y - up.y * forward.x};
        auto dot = [&local](Vecf3 const& axis) {
            return local.x * axis.x + local.y * axis.y + local.z * axis.z;
        };
        return in(dot(forward), extents.x) && in(dot(left), extents.y) && in(dot(up), extents.z);
    }
};

static_assert(sizeof(trigger_volume) == 96);

/* "Structure BSP switch trigger volume": while `source` is the active
 * structure BSP and the player enters `trigger_volume`, the engine makes
 * `destination` the active BSP. Decoded from b40.map, where the referenced
 * trigger volumes are named 'bsp <source>,<destination>' and entries come
 * in bidirectional pairs. */
struct bsp_trigger
{
    scenario_ptr<scn::trigger_volume> trigger_volume; /* index into scenario trigger_volumes */

    bsp_ptr source;      /* index into scenario structure BSPs (bsp_info) */
    bsp_ptr destination; /* index into scenario structure BSPs (bsp_info) */

    i16 unknown; /* structured (paired like the volumes, -1 for
                  * script-only transitions) but undeciphered */
};

static_assert(sizeof(bsp_trigger) == 8);

enum class actor_flags_t : u32
{
    none                     = 0x0,
    see_in_darkness          = 0x1,
    sneak_uncovering_target  = 0x2,
    sneak_uncovering_pursuit = 0x4,
    /* unused */
    shoot_at_target_last_location = 0x10,
    stay_still_crouched           = 0x20,
    crouch_on_not_combat          = 0x40,
    crouch_on_guard               = 0x80,
    /* unused */
    crouch_shooter          = 0x100,
    panic_on_surprise       = 0x200,
    vehicle_with_player     = 0x400,
    fire_before_aim         = 0x800,
    no_strafe               = 0x1000,
    crouch_no_strafe        = 0x2000,
    defensive_crouch_charge = 0x4000,
    stalk                   = 0x8000,
    stalk_freeze_on_exposed = 0x10000,
    berserk_always          = 0x20000,
    berserk_panic_moving    = 0x40000,
    flying                  = 0x80000,
    panic_for_unstoppable   = 0x100000,
    crouch_on_hiding        = 0x200000,
    always_charge_attack    = 0x400000,
    dive_ledges             = 0x800000,
    swarm                   = 0x1000000,
    suicidal_melee          = 0x2000000,
    crouch_no_move          = 0x4000000,
    crouch_no_look          = 0x8000000,
    crouch_on_fire          = 0x10000000,
    avoid_friendly_fire     = 0x20000000,
};

enum class actor_ex_flags_t : u32
{
    none                       = 0x0,
    avoid_enemy_attack_vectors = 0x1,
    stand_to_fire              = 0x2,
    stop_to_fire               = 0x4,
    disallow_vehicle_combat    = 0x8,
    pathfind_ignore_danger     = 0x10,
    panic_in_group             = 0x20,
    no_corpse_shoot            = 0x40,
};

enum class actor_type_t : u32
{
    elite,
    jackal,
    grunt,
    hunter,
    engineer,
    assassin,
    player,
    marine,
    crew,
    combat_form,
    infection_form,
    carrier_form,
    monitor,
    sentinel,
    none,
    mounted_weapon,
};

enum class danger_trigger_t : u16
{
    never,
    visible,
    shooting,
    shooting_near_us,
    damaging_us,
    unused_1,
    unused_2,
    unused_3,
    unused_4,
    unused_5,
};

C_FLAGS(actor_flags_t, u32)

struct actor
{
    actor_flags_t    flags;
    actor_ex_flags_t extra_flags;
    u32              padding[3];
    actor_type_t     type; /* u16 and its pad */

    struct perception_t /* perception */
    {
        f32     max_vision_dist;
        angle_t central_vision;
        angle_t max_vision;
        u32     padding0;
        angle_t peripheral_vision;
        f32     peripheral_dist;
        u32     padding1;
        Vecf3   stand_gun_offset;
        Vecf3   crouch_gun_offset;
        f32     hearing_dist;
        f32     projectile_awareness; /* notice projectile chance, [0,1] */
        f32     vehicle_awareness;    /* notice vehicle chance, [0,1] */
        u32     padding2[2];
        f32     combat_perception_time;
        f32     guard_perception_time;
        f32     noncombat_perception_time;
        f32     inverse_perception_times[3]; /* cache, per tick */
        u32     padding3[2];
    } perception;

    struct movement_t
    {
        f32     dive_into_cover_change;
        f32     emerge_from_cover_chance;
        f32     dive_from_grenade_chance;
        f32     pathfinding_radius;
        f32     glass_ignorance_chance;
        f32     stationary_movement_dist;
        f32     free_flying_sidestep;
        angle_t begin_moving_angle;
        u32     padding;
    } movement;

    struct looking_t
    {
        bl_rotate_2 maximum_aim_deviation;
        bl_rotate_2 maximum_looking_deviation;
        f32         noncombat_look_delta_L;
        f32         noncombat_look_delta_R;
        f32         combat_look_delta_L;
        f32         combat_look_delta_R;
        bl_rotate_2 idle_aiming_range;
        bl_rotate_2 idle_looking_range;
        Vecf2       event_look_time_modifier;
        Vecf2       noncombat_idle_facing;
        Vecf2       noncombat_idle_aiming;
        Vecf2       noncombat_idle_looking;
        Vecf2       guard_idle_facing;
        Vecf2       guard_idle_aiming;
        Vecf2       guard_idle_looking;
        Vecf2       combat_idle_facing;
        Vecf2       combat_idle_aiming;
        Vecf2       combat_idle_looking;
        u32         padding0[2];
        u32         cache[4];
        tagref_t    do_not_use_1;
        u32         padding1[67];
        tagref_t    do_not_use_2;
    } looking;

    struct unopposable_t
    {
        danger_trigger_t unreachable_danger_trigger;
        danger_trigger_t vehicle_danger_trigger;
        danger_trigger_t player_danger_trigger;
        u16              padding0;
        Vecf2            danger_trigger_time;
        i16              friends_killed_trigger;
        i16              friends_retreating_trigger;
        u32              padding1[3];
        Vecf2            retreat_time;
        u32              padding2[2];
    } unopposable;

    struct panic_t
    {
        Vecf2        cowering_time;
        f32          friend_killed_panic_change;
        actor_type_t leader_type; /* u16 and its pad */
        f32          leader_killed_panic_change;
        f32          panic_damage_threshold;
        f32          surprise_distance;
        u32          padding[7];
    } panic;

    struct defensive_t
    {
        Vecf2 hide_behind_cover_time;
        f32   hide_target_not_visible_time;
        f32   hide_shield_fraction;
        f32   attack_shield_fraction;
        f32   pursue_shield_fraction;
        u32   padding0[4];
        u16   defensive_crouch_type;
        u16   padding1;
        f32   attacking_crouch_threshold;
        f32   defending_crouch_threshold;
        f32   min_stand_time;
        f32   min_crouch_time;
        f32   defending_hide_time_modifier;
        f32   attacking_evasion_threshold;
        f32   defending_evasion_threshold;
        f32   evasion_seek_cover_chance;
        f32   evasion_delay_time;
        f32   max_seek_cover_distance;
        f32   cover_damage_threshold;
        f32   stalking_discovery_time;
        f32   stalking_max_distance;
        angle_t stationary_facing_angle;
        f32   change_facing_stand_time;
        u32   padding2;
    } defensive;

    struct pursuit_t
    {
        Vecf2 uncover_delay_time;
        Vecf2 target_search_time;
        Vecf2 pursuit_position_time;
        i16   num_positions_coord;
        i16   num_positions_normal;
        u32   padding[8];
    } pursuit;

    struct berserk_t
    {
        f32   melee_attack_delay;
        f32   melee_fudge_distance;
        f32   melee_charge_time;
        Vecf2 melee_leap_range;
        f32   melee_leap_velocity;
        f32   melee_leap_chance;
        f32   melee_leap_ballistic;
        f32   berserk_damage_amount;
        f32   berserk_damage_threshold;
        f32   berserk_proximity;
        f32   suicide_sensing_dist;
        f32   berserk_grenade_chance;
        u32   padding[3];
    } berserk;

    struct firing_positions_t
    {
        Vecf2 guard_position_time;
        Vecf2 combat_position_time;
        f32   old_position_avoid_dist;
        f32   friend_avoid_dist;
        u32   padding[10];
    } firing_positions;

    struct communication_t
    {
        Vecf2 noncombat_idle_speech_time;
        Vecf2 combat_idle_speech_time;
    } communication;
};

static_assert(offsetof(actor, perception) == 24);
static_assert(offsetof(actor, perception) + offsetof(actor::perception_t, hearing_dist) == 76);
static_assert(offsetof(actor, movement) == 128);
static_assert(offsetof(actor, looking) == 164);
static_assert(offsetof(actor, unopposable) == 616);
static_assert(offsetof(actor, panic) == 664);
static_assert(offsetof(actor, defensive) == 720);
static_assert(offsetof(actor, pursuit) == 828);
static_assert(offsetof(actor, berserk) == 888);
static_assert(offsetof(actor, firing_positions) == 952);
static_assert(offsetof(actor, communication) == 1016);

using actor_variant_ref = tagref_t;

struct antenna
{
    static constexpr tag_class_t tag_class = tag_class_t::ant;

    struct vertex
    {
        f32   spring_strength_coeff; // larger value = stronger spring
        u32   padding[6];
        Vecf2 angle;  // yaw, pitch toward the next vertex
        f32   length; // to the next vertex
        i16   sequence_index;
        i16   padding1;
        Vecf4 color;     // argb
        Vecf4 lod_color; // argb, for the low-LOD line
        u32   padding2[13];
    };

    bl_string                         attachment_marker_name;
    tagref_typed_t<tag_class_t::bitm> bitmaps;
    tagref_typed_t<tag_class_t::pphy> physics;
    u32                               padding[20];
    f32                               spring_strength_coeff;
    f32                               falloff_pixels;
    f32                               cutoff_pixels;
    f32                               length; // cache only, all vertices
    u32                               padding1[9];
    reference<vertex>                 vertices;
};

static_assert(offsetof(antenna::vertex, angle) == 0x1c);
static_assert(offsetof(antenna::vertex, color) == 0x2c);
static_assert(sizeof(antenna::vertex) == 128);
static_assert(offsetof(antenna, spring_strength_coeff) == 0x90);
static_assert(offsetof(antenna, vertices) == 0xc4);

/* A cloth hung off its object's markers, e.g. the CTF flag's */
struct flag
{
    static constexpr tag_class_t tag_class = tag_class_t::flag;

    enum class trailing_edge_t : u16
    {
        flat,
        concave_triangular,
        convex_triangular,
        trapezoid_short_top,
        trapezoid_short_bottom,
    };

    enum class attached_edge_t : u16
    {
        flat,
        concave_triangular,
    };

    /* Down the attached edge: this marker, then `height_to_next` cells on */
    struct attachment_point
    {
        i16       height_to_next;
        u16       padding[9];
        bl_string marker_name;
    };

    u32               padding;
    trailing_edge_t   trailing_edge_shape;
    i16               trailing_edge_shape_offset;
    attached_edge_t   attached_edge_shape;
    u16               padding1;
    i16               width;  // cells out from the attached edge
    i16               height; // cells down it
    f32               cell_width;
    f32               cell_height;
    tagref_t          red_flag_shader;
    tagref_typed_t<tag_class_t::pphy> physics;
    f32               wind_noise;
    u32               padding2[2];
    tagref_t          blue_flag_shader;
    reference<attachment_point> attachment_points;
};

static_assert(sizeof(flag::attachment_point) == 52);
static_assert(offsetof(flag, red_flag_shader) == 0x18);
static_assert(offsetof(flag, blue_flag_shader) == 0x44);
static_assert(sizeof(flag) == 96);

namespace ai {

enum class state_t : i16
{
    none,
    sleeping,
    alert,
    moving_repeat_same_position,
    moving_loop,
    moving_loop_back_and_forth,
    moving_loop_randomly,
    moving_randomly,
    guarding,
    guarding_at_guard_position,
    searching,
    fleeing,
};

struct animation_ref
{
    bl_string                         name;
    tagref_typed_t<tag_class_t::antr> animation_graph;
    u32                               unk[3];
};

static_assert(sizeof(animation_ref) == 60);

struct script_ref
{
    bl_string_var<40> name;
};

static_assert(sizeof(script_ref) == 40);

struct recording_ref
{
    bl_string_var<40> script_name;
};

static_assert(sizeof(recording_ref) == 40);

struct platoon
{
    bl_string name;

    enum flags_t : u32
    {
        none,
        flee_when_maneuvering          = 0x1,
        say_advancing_when_maneuvering = 0x2,
        start_in_defending_state       = 0x4,
    } flags;

    u32 unused1[3];

    struct cause_t
    {
        enum event_t : u16
        {
            never,
            under_75_str,
            under_50_str,
            under_25_str,
            any_dead,
            dead_25,
            dead_50,
            dead_75,
            one_alive,
            all_dead,
        } event;

        i16 target; /*!< Platoon watched; none = the whole encounter */
        u32 padding;
    };

    cause_t change_attacking_defending;
    u32     unused2;
    cause_t maneuver_when;
    u32     padding[26];
};

static_assert(sizeof(platoon) == 172);

struct firing_position
{
    Vecf3 position;
    u16   group;   /* A = 0; squads select positions by these bits */
    u16   cluster; /* BSP cluster, cache only */
    u32   unknown[2];
};

/* Where an actor of a squad starts, and what it does from there */
struct squad_location
{
    enum flags_t : u8
    {
        none     = 0x0,
        required = 0x1,
    };

    Vecf3   position;
    f32     facing; /* radians */
    u16     unknown;
    u8      sequence_id;
    flags_t flags;
    state_t return_state;
    state_t initial_state;
    i16     actor_type;   /* into the actor palette, -1 = the squad's */
    i16     command_list; /* into the scenario's command lists, -1 = none */
};

static_assert(sizeof(squad_location) == 28);

/* A point a squad's actors walk between while nothing is happening */
struct squad_move_position
{
    Vecf3   position;
    angle_t facing;
    f32     weight;
    Vecf2   time; /* seconds to stay */
    i16     animation;
    u8      sequence_id;
    u8      padding0;
    u32     padding1[11];
    u32     surface_index; /* cache */
};

static_assert(sizeof(squad_move_position) == 80);

struct squad
{
    bl_string         name;
    local_actor_type  actor_type;
    u16               platoon;
    state_t           initial_state;
    state_t           return_state;

    enum class flags_t : u32
    {
        none                    = 0x0,
        never_search            = 0x2,
        start_timer_immediately = 0x4,  /*!< Not only once the encounter sees an enemy */
        no_timer_delay_forever  = 0x8,  /*!< Held until ai_timer_expire */
        magic_sight_after_timer = 0x10, /*!< Knows where the players are when it runs out */
        automatic_migration     = 0x20,
    } flags;

    /*! A named sergeant, by the permutations numbered for him, leads it */
    enum class unique_leader_t : u16
    {
        normal,
        none,
        random,
        sgt_johnson, /*!< Permutations numbered 100 */
        sgt_lehto,   /*!< 101 */
    } unique_leader;
    u16               padding_leader;
    u32               unk1[7];
    u16               unk1b;
    i16               maneuver_to_squad; /*!< Where its platoon's maneuver takes it, -1 = stays */
    f32               delay_time; /*!< Seconds the squad holds its posts once its timer runs */
    u32               attacking;
    u32               attacking_search;
    u32               attacking_guard;
    u32               defending;
    u32               defending_search;
    u32               defending_guard;
    u32               pursuing;
    u32               unk2[3];
    u16               normal_diff_count;
    u16               insane_diff_count;
    /*! How many of its actors are their variant's major instead, by the
     *  globals' chance for the difficulty */
    enum class major_upgrade_t : u16
    {
        normal,
        few,
        many,
        none,
        all,
    } major_upgrade;
    u16                       padding_major;
    u32                       unk3[16];
    reference<squad_move_position> move_positions;
    reference<squad_location> start_locations;
    u32                       unk4[3];
};

C_FLAGS(squad::flags_t, u32)

static_assert(offsetof(squad, start_locations) == 0xd0);
static_assert(sizeof(squad) == 232);

struct squad_spawn
{
    Vecf3      position;
    f32        yaw;
    u16        team_index;
    u16        bsp_index;
    gamemode_t types[4];
};

static_assert(sizeof(squad_spawn) == 28);

struct encounter
{
    bl_string name;

    enum flags_t : u32
    {
        none                       = 0x0,
        not_initially_created      = 0x1,
        respawn_enabled            = 0x2,
        initially_blind            = 0x4,
        initially_deaf             = 0x8,
        initially_braindead        = 0x10,
        _3d_firing_positions       = 0x20,
        manual_bsp_index_specified = 0x40,
    } flags;

    enum team_index_t : u16
    {
        default_by_unit,
        player,
        human,
        covenant,
        flood,
        sentinel,
        unused_6,
        unused_7,
        unused_8,
        unused_9,
    } team_index;

    u16 padding;

    enum search_behavior_t : u16
    {
        search_normal,
        search_never,
        search_tenacious,
    } search_behavior;

    i16                        manual_bsp_index;
    Vecf2                      respawn_delay;
    u32                        unk[19];
    reference<squad>           squads;
    reference<platoon>         platoons;
    reference<firing_position> firing_positions;
    reference<squad_spawn>     start_locations;
};

static_assert(offsetof(encounter, squads) == 0x80);
static_assert(sizeof(encounter) == 176);

struct command_list_command
{
    enum atom_type_t : u16
    {
        pause,
        go_to,
        goto_and_face,
        move_in_direction,
        look,
        animation_mode,
        crouch,
        shoot,
        grenade,
        vehicle,
        running_jump,
        targeted_jump,
        script_,
        animate,
        recording_,
        action,
        vocalize,
        targeting,
        initiative,
        wait,
        loop,
        die,
        move_immediate,
        look_random,
        look_player,
        look_object,
        set_radius,
        teleport,
    } atom_type;

    i16 atom_modifier;
    f32 param1;
    f32 param2;
    i16 point_1;     // pointing to points list
    i16 point_2;     // pointing to points list
    i16 animation;   // pointing to ai animation ref list
    i16 script;      // pointing to ai script ref list
    i16 recording;   // pointing to ai recording ref list
    i16 command;     // pointing into commands list
    i16 object_name; // points to object name list
    u16 padding[3];
};

static_assert(sizeof(command_list_command) == 32);

struct command_list_point
{
    Vecf3 position;
    u32   padding[2];
};

static_assert(sizeof(command_list_point) == 20);

struct command_list
{
    bl_string name;

    enum flags_t : u16
    {
        none                = 0x0,
        allow_initiative    = 0x1,
        allow_targeting     = 0x2,
        disable_looking     = 0x4,
        disable_comms       = 0x8,
        disable_fall_damage = 0x10,
        manual_bsp_index_   = 0x20,
    } flags;

    u16                             padding1;
    u32                             padding2[2];
    i16                             manual_bsp_index;
    u16                             padding3;
    reference<command_list_command> commands;
    reference<command_list_point>   points;
    u32                             padding4[6];
};

static_assert(sizeof(command_list) == 96);

struct conversation_participant
{
    u16 padding0;

    enum flags_t : u16
    {
        none           = 0x0,
        is_optional    = 0x1,
        has_alternate  = 0x2,
        is_alternative = 0x4,
    } flags;

    enum selection_type_t : u16
    {
        friendly_actor,
        disembodied,
        in_players_vehicle,
        not_in_a_vehicle,
        prefer_sergeant,
        any_actor,
        radio_unit,
        radio_sergeant,
    } selection_type;

    u16       actor_type;      // actor_type_t
    i16       use_this_object; // references object_names list
    i16       set_new_name;    // references object_names list
    u32       padding[6];
    bl_string encounter_name;
    u32       padding1[4];
};

static_assert(sizeof(conversation_participant) == 84);
static_assert(offsetof(conversation_participant, encounter_name) == 36);

struct conversation_line
{
    enum flags_t : u16
    {
        addressee_looking_at_speaker     = 0x1,
        everyone_look_at_speaker         = 0x2,
        everyone_look_at_addressee       = 0x4,
        wait_after_until_told_to_advance = 0x8,
        wait_until_speaker_nearby        = 0x10,
        wait_until_everyone_nearby       = 0x20,
    } flags;

    i16                              participant;
    i16                              addressee; /* 0 none, 1 player, 2 participant */
    i16                              addressee_participant;
    u32                              padding0;
    f32                              line_delay_time;
    u32                              padding1[3];
    tagref_typed_t<tag_class_t::snd> variants[6];
};

static_assert(sizeof(conversation_line) == 124);
static_assert(offsetof(conversation_line, variants) == 28);

struct conversation
{
    bl_string name;

    enum conversation_flags_t : u16
    {
        none                     = 0x0,
        stop_if_death            = 0x1,
        stop_if_damaged          = 0x2,
        stop_if_visible_enemy    = 0x4,
        stop_if_alerted_to_enemy = 0x8,
        player_must_be_visible   = 0x10,
        stop_other_actions       = 0x20,
        keep_trying_to_play      = 0x40,
        player_must_be_looking   = 0x80,
    } flags;

    f32                                 trigger_distance;
    f32                                 run_to_player_dist;
    u32                                 padding_[9];
    reference<conversation_participant> participants;
    reference<conversation_line>        lines;

    u32 padding[3];
};

static_assert(sizeof(conversation) == 116);

} // namespace ai

struct script_trigger
{
    u32       padding_1;
    bl_string name;
    Vecf3     pos;
    u32       some_value;
    u32       padding[10];
};

struct references
{
    u32       unk1;
    bl_string name;
    u32       unk[15];
};

struct decal
{
    i16   type; /*!< into the scenario's decal palette */
    i8    yaw;
    i8    pitch;
    Vecf3 position;
};

static_assert(sizeof(decal) == 16);

struct decal_ref
{
    tagref_typed_t<tag_class_t::deca> reference;
};

struct detail_object_collection_ref
{
    tagref_typed_t<tag_class_t::dobc> reference;
    u32                               padding[8];
};

static_assert(sizeof(detail_object_collection_ref) == 48);

struct detail_object_collection
{
    static constexpr tag_class_t tag_class = tag_class_t::dobc;

    enum class collection_type_t : u16
    {
        screen_facing,
        viewer_facing,
    };

    struct type_t
    {
        bl_string name;
        u8        sequence;
        u8        flags;
        u8        first_sprite;
        u8        sprite_count;
        f32       color_override;
        u32       padding[2];
        f32       near_fade;
        f32       far_fade;
        f32       size; /*!< world units per sprite pixel */
        u32       padding1;
        Vecf3     min_color;
        Vecf3     max_color;
        u32       ambient_color;
        u32       padding2;
    };

    collection_type_t                 collection_type;
    u16                               padding;
    f32                               global_z_offset;
    u32                               padding1[11];
    tagref_typed_t<tag_class_t::bitm> sprite_plate;
    reference<type_t>                 types;
    u32                               padding2[12];
};

static_assert(sizeof(detail_object_collection::type_t) == 96);
static_assert(offsetof(detail_object_collection, sprite_plate) == 0x34);
static_assert(sizeof(detail_object_collection) == 128);

struct shader_index
{
    u32 ShaderType;
    u32 ShaderIndex;
};

using skybox_ref = tagref_t;

/*! Planar fog: a volume under a BSP fog plane, denser with depth below it
 *  and with the distance seen through it */
struct fog
{
    static constexpr tag_class_t tag_class = tag_class_t::fog;

    enum class flags_t : u32
    {
        none                = 0x0,
        is_water            = 0x1,
        atmosphere_dominant = 0x2,
        fog_screen_only     = 0x4,
    };

    flags_t flags;
    u32     padding[21];
    f32     maximum_density;
    u32     padding2;
    f32     opaque_distance; /*!< wu seen through it, fully fogged */
    u32     padding3;
    f32     opaque_depth; /*!< wu below the plane, fully fogged */
    u32     padding4[2];
    f32     distance_to_water_plane;
    Vecf3   color;

    struct screen_layers_t
    {
        u16   flags;
        i16   layer_count;
        Vecf2 distance_gradient;
        Vecf2 density_gradient;
        f32   start_distance_from_plane;
        u32   padding;
        u32   color_argb;
        f32   rotation_multiplier;
        f32   strafing_multiplier;
        f32   zoom_multiplier;
        u32   padding2[2];
        f32   map_scale;
        tagref_typed_t<tag_class_t::bitm> map;
        f32   animation_period;
        u32   padding3;
        Vecf2 wind_velocity;
        Vecf2 wind_period;
        f32   wind_acceleration_weight;
        f32   wind_perpendicular_weight;
        u32   padding4[2];
    } screen;

    tagref_typed_t<tag_class_t::lsnd> background_sound;
    tagref_typed_t<tag_class_t::snde> sound_environment;
    u32                               padding5[30];
};

C_FLAGS(fog::flags_t, u32)

static_assert(offsetof(fog, maximum_density) == 88);
static_assert(offsetof(fog, color) == 120);
static_assert(offsetof(fog, screen) == 132);
static_assert(offsetof(fog, screen.map) == 188);
static_assert(offsetof(fog, background_sound) == 244);
static_assert(sizeof(fog) == 396);

struct skybox
{
    static constexpr tag_class_t tag_class = tag_class_t::sky;

    struct shader_function
    {
        bl_string global_func; // the global function that controls this shader value
    };

    struct animation
    {
        i16 anim_idx; // index of the animation in the animation graph
        u32 period;
    };

    struct light
    {
        enum class light_flags : u32
        {
            none              = 0x0,
            affects_exteriors = 0x1,
            affects_interiors = 0x2,
        };

        tagref_typed_t<tag_class_t::lens> lens_flare;
        i8                                marker_id;
        bl_string                         marker_name;

        u32 padding_2[6];

        struct radiosity_t
        {
            light_flags flags;
            Vecf3       color;
            f32         power;
            f32         test_distance;
            f32         unknown;
            Vecf2       direction; /* yaw, pitch */
            f32         diameter;
        } radiosity;
    };

    struct radiosity_opts
    {
        Vecf3 color;
        f32   power;
    };

    struct fog_opts
    {
        Vecf3 color;
        u32   padding[2];
        f32   density;
        f32   start_distance;
        f32   opaque_distance;
    };

    tagref_typed_t<tag_class_t::mod2> model;
    tagref_typed_t<tag_class_t::antr> anim_graph;

    u32 padding_1[6];

    radiosity_opts indoor_ambient;
    radiosity_opts outdoor_ambient;
    fog_opts       outdoor_fog;
    fog_opts       indoor_fog;
    tagref_t       indoor_fog_screen;

    u32 padding_3[1];

    reference<shader_function> shader_functions;
    reference<animation>       animations;
    reference<light>           lights;
};

C_FLAGS(skybox::light::light_flags, u16);
static_assert(sizeof(skybox) == 208);
static_assert(sizeof(skybox::light) == 116);
static_assert(offsetof(skybox, indoor_ambient) == 56);
static_assert(offsetof(skybox, lights) == 196);
static_assert(offsetof(skybox::light, radiosity) == 76);

/* What a multiplayer player starts with, by game type */
struct starting_equip
{
    enum class grenades_t : u32
    {
        none            = 0x0,
        no_grenades     = 0x1,
        plasma_grenades = 0x2, /*!< Instead of frags */
    };

    grenades_t              flags;
    gamemode_t              types[4];
    u32                     padding2[12];
    std::array<tagref_t, 6> items; /*!< itmc */
    u32                     padding3[12];
};

C_FLAGS(starting_equip::grenades_t, u32);
static_assert(offsetof(starting_equip, items) == 60);
static_assert(sizeof(starting_equip) == 204);

struct cutscene_flag
{
    u32       garbage;
    bl_string name;
    Vecf3     position;
    Vecf2     facing;
    u32       padding[9];
};

static_assert(sizeof(cutscene_flag) == 92);

struct cutscene_camera_position
{
    u32               padding; // no idea why there's garbage here
    bl_string_var<36> name;
    Vecf3             position;
    Vecf3             rotation; // components in radians, editor shows degrees!
    f32               fov;      // same as above

    u32 padding_[9];

    inline std::pair<Vecf3, Quatf> to_camera(
        typing::vector_types::Matf3 const& basis) const
    {
        return {
            position,
            glm::normalize(
                glm::angleAxis(rotation.y, basis[1]) *
                glm::angleAxis(rotation.x + glm::pi<f32>(), basis[0]) *
                glm::angleAxis(rotation.z, basis[2])),
        };
    }
};

static_assert(sizeof(cutscene_camera_position) == 104);

struct cutscene_title
{
    u32                              garbage;
    bl_string_var<36>                name;
    bl_rect                          text_bounds;
    scenario_ptr<ui::unicode_string> string_index; // Points to U16 text string, pending proper ref

    enum justification_t
    {
        left,
        right,
        center,
    } justification;

    bl_rgba_t text_color;
    bl_rgba_t shadow_color;
    f32       fade_time;     /* ticks */
    f32       up_time;       /* ticks */
    f32       fade_out_time; /* ticks */

    u32 padding_[5];
};

static_assert(sizeof(cutscene_title) == 96);

/*!
 * \brief A Blam! scenario descriptor
 */
template<typename V>
requires is_game_version<V>
struct scenario
{
    static constexpr tag_class_t tag_class = tag_class_t::scnr;

    enum class scenario_type : u16
    {
        solo,
        multiplayer,
        main_menu,
    };
    enum class scenario_flags : u16
    {
        none         = 0x0,
        cortana_hack = 0x1, // sort cortana in front of all other transparent geom
        demo_ui      = 0x2, // use alternate UI collection for demo
    };

    using bytecode_t = typename V::bytecode_type;

    struct scenario_info_t /* 260-byte block? */
    {
        tagref_t unk_bsp1; // Unused
        tagref_t unk_bsp2; // Unused
        tagref_t unk_sky;  // Unused

        reference<skybox_ref> skyboxes;

        scenario_type  type;
        scenario_flags flags;

        reference<tagref_t> child_scenarios;

        f32 local_north;

        reference<u32> predicted_resource;
        reference<u32> functions;

        u32 padding1[39];
    } info;

    struct editor_t /* 256-byte block */
    {
        i32                       scenario_size;
        u32                       unknown_2;
        reference<editor_comment> comments;
        u32                       padding2[59];
    } editor;

    struct objects_t /* 324-byte block, object spawns */
    {
        reference<object_name>            object_names;
        reflex_group<scenery_spawn>       scenery;
        reflex_group<biped_spawn>         bipeds;
        reflex_group<vehicle_spawn>       vehicles;
        reflex_group<equip_spawn>         equips;
        reflex_group<weapon_spawn>        weapon_spawns;
        reference<device_group>           device_groups;
        reflex_group<machine_spawn>       machines;
        reflex_group<control>             controls;
        reflex_group<light_fixture_spawn> light_fixtures;
        reflex_group<scn::sound_scenery>  sound_scenery;

        u32 padding3[21];
    } objects;

    struct player_start_t
    {
        reference<player_starting_profile>  profiles;
        reference<player_starting_location> locations;
    } player_start;

    reference<trigger_volume> trigger_volumes;
    reference<recorded_animation> recorded_animations;

    struct multiplayer_t /* 216-byte block */
    {
        reference<multiplayer_flag>      flags;
        reference<multiplayer_equipment> equipment;
    } netgame;

    reference<starting_equip>               starting_equipment;
    reference<bsp_trigger>                  bsp_switch_triggers;

    struct
    {
        reference<decal>     instances;
        reference<decal_ref> palette; /* 16-byte entries, unlike objects' */
    } decals;
    reference<detail_object_collection_ref> detail_object_collection;
    u32                                     padding4[21];

    struct ai_info_t /* 340-byte block */
    {
        reference<actor_variant_ref> actor_palette;
        reference<ai::encounter>     encounters;
        reference<ai::command_list>  command_lists;
        reference<ai::animation_ref> animation_references;
        reference<ai::script_ref>    script_references;
        reference<ai::recording_ref> recording_references;
        reference<ai::conversation>  conversations;
    } ai;

    struct script_t
    {
        u32                                    script_bytecode_size;
        u32                                    unknown_7;
        reference<hsc::script_ref<bytecode_t>> unknown_9;
        u32                                    script_function_table_offset;
        u32                                    script_function_table_size;
        reference<char>                        script_string_segment;
        reference<hsc::function_declaration>   scripts;
        reference<hsc::global>                 globals;
        reference<scn_chunk> references; /* references to what? */
        reference<scn_chunk> unknown1;
        reference<scn_chunk> unknown2;
        reference<scn_chunk> unknown3;
    } script;

    struct cutscene_t
    {
        reference<cutscene_flag>            flags;
        reference<cutscene_camera_position> camera_points;
        reference<cutscene_title>           titles;
    } cutscene;

    reference<scn_chunk> unknown7;
    reference<scn_chunk> unknown8;
    reference<scn_chunk> unknown9;
    reference<scn_chunk> unknown10;
    u32                  padding5[15];

    inline Span<hsc::opcode_layout<bytecode_t> const> bytecode(
        map_ptr const& magic) const
    {
        reference<hsc::opcode_layout<bytecode_t>> data{
            static_cast<u32>(
                (script.script_bytecode_size -
                 sizeof(hsc::script_ref<bytecode_t>)) /
                sizeof(hsc::opcode_layout<bytecode_t>)),
            script.unknown_9.offset + 36,
        };
        return data.data(magic).value();
    }

    inline result<string_segment_ref, error_msg> string_segment(
        map_ptr const& magic) const
    {
        /* Its size is the word before; some tools leave this count 0 (the
         * cursed-v2 and cursed-again maps), the strings still there */
        auto segment = script.script_string_segment;
        if(script.script_function_table_offset > 0)
            segment.count = script.script_function_table_offset;
        if(auto string_base_chunk = segment.data(magic);
           string_base_chunk.has_error())
            return stl_types::failure(string_base_chunk.error());
        else if(auto chunk = string_base_chunk.value(); true)
        {
            return string_segment_ref{
                .data = std::string_view(chunk.data(), chunk.size()),
            };
        }
    }

    inline Span<hsc::function_declaration const> function_table(
        map_ptr const& magic) const
    {
        return script.scripts.data(magic).value();
    }

    struct
    {
        tagref_t custom_object_names; /*!< Points to ui::unicode_ref */
        tagref_t cutscene_titles;     /*!< Points to ui::unicode_ref*/
        tagref_t hud_text;            /*!< Points to ui::hud_message */
    } ui_text;

    reference<bsp::info> bsp_info;
};

static_assert(sizeof(scenario<xbox_version_t>) == 1456);
static_assert(sizeof(scenario<pc_version_t>) == 1456);

// Add these checks so that, if something is moved or removed
// We have some reference points to find out where
static_assert(offsetof(scenario<pc_version_t>, objects) == 516);
static_assert(offsetof(scenario<pc_version_t>, ai) == 1056);
static_assert(offsetof(scenario<pc_version_t>, cutscene) == 1252);

template<typename V>
requires is_game_version<V>
inline scenario<V> const& get_scenario(
    file_header_t const* header, map_ptr const& magic)
{
    return tag_index_t<V>::from_header(header)
        .scenario(header)
        .template to_reflexive<scenario<V>>()
        .data(magic)[0];
}

} // namespace blam::scn

namespace blam::ui {

struct hud_symbol
{
    bl_string symbol;
    u16       offset;
    u16       unknown;
    u32       padding[7];
};

struct hud_message
{
    struct offset_pair
    {
        /* Could be a big-endian u16? */
        u8 pad;
        u8 size;
    };

    unicode_string         text;
    reference<offset_pair> offsets;
    reference<hud_symbol>  symbols;

    /* Get offset into unicode_ref for a string */
    inline std::optional<u16> str_offset(map_ptr const& magic, u32 idx) const
    {
        if(auto offset_data = offsets.data(magic); offset_data.has_error())
            return std::nullopt;
        else
        {
            u16 out = 0;
            for(auto i : stl_types::Range<>(idx))
            {
                out += offset_data.value()[i].size;
            }
            return out;
        }
    }

    inline std::optional<ucs_string> symbol_find(
        map_ptr const& magic, std::string_view const& sym) const
    {
        auto symbol_res = symbols.data(magic);
        if(symbol_res.has_error())
            return std::nullopt;
        auto symbol_data = std::move(symbol_res.value());
        for(hud_symbol const& s : symbol_data)
        {
            if(s.symbol != sym)
                continue;

            if(auto symbol = text.data.data(magic); symbol.has_error())
                continue;
            else
                return symbol.value()[0].view(text.length, s.offset);
        }

        return std::nullopt;
    }
};

} // namespace blam::ui
