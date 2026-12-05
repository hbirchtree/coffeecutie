#pragma once

#include "map.h"
#include "particle.h"

#include <blam/common/effect_types.h>

#include <vector>

namespace blam::elegy {

enum class effect_part_flags_t : u16
{
    none                             = 0x0,
    face_down_regardless_of_location = 0x1,
    offset_origin_away_from_geometry = 0x2,
    never_attached_to_object         = 0x4,
    disabled_for_debugging           = 0x8,
    draw_regardless_of_distance      = 0x10,
    make_every_tick                  = 0x20,
    inherit_parent_variant           = 0x40,
    batch_aoe_damage                 = 0x80,
};
C_FLAGS(effect_part_flags_t, u16);

/*! effect_camera_mode_t, as a part stores it */
enum class effect_part_camera_mode_t : u8
{
    independent,
    first_person_only,
    third_person_only,
    first_and_third,
};

/*! One thing an effect event creates: a sound, particles, a decal, ... */
struct effect_part_t
{
    be<effect_environment_t> create_in;
    be<effect_violence_t> violence_mode;
    be<i16>              location;
    be<i16>              secondary_location;
    be<effect_part_flags_t> flags;
    effect_priority_t    priority;
    effect_part_camera_mode_t camera_mode;
    be<u32>              runtime_base_group; /*!< The type's group, e.g. 'snd!' */
    tag_reference<>      type;
    std::array<u8, 0x40> unknown_0; /*!< Velocity, orientation, scales */
};

static_assert(sizeof(effect_part_t) == 0x60);

enum class effect_event_flags_t : u32
{
    none                           = 0x0,
    disabled_for_debugging         = 0x1,
    particles_die_when_effect_ends = 0x2,
};
C_FLAGS(effect_event_flags_t, u32);

/*! A moment of an effect and the parts it creates */
struct effect_event_t
{
    be<u32>                  name;
    be<effect_event_flags_t> flags;
    effect_priority_t        priority;
    u8                       unknown_0;
    be<i16>                  unknown_1;
    be<f32>                  skip_fraction;
    be<Vecf2>                delay;
    be<Vecf2>                duration;
    tag_block<effect_part_t>     parts;
    tag_block<u8>                accelerations; /*!< 0x20 each */
    tag_block<particle_system_t> particle_systems;
};

static_assert(offsetof(effect_event_t, parts) == 0x20);
static_assert(sizeof(effect_event_t) == 0x44);

enum class effect_flags_t : u32
{
    none                                      = 0x0,
    deleted_when_attachment_deactivates       = 0x1,
    run_events_in_parallel                    = 0x2,
    do_not_reuse_parts_when_looping           = 0x4,
    age_creators_weapon                       = 0x8,
    use_parent_position_but_world_orientation = 0x10,
    can_penetrate_walls                       = 0x20,
    cannot_be_restarted                       = 0x40,
    force_use_own_lightprobe                  = 0x80,
    heavy_performance                         = 0x100,
    half_resolution                           = 0x200,
};
C_FLAGS(effect_flags_t, u32);

/*! effect ("effe"), as far as what its events create */
struct effect_t
{
    static constexpr tag_class_t tag_class = tag_class_t::effe;

    be<effect_flags_t>        flags;
    be<i32>                   fixed_random_seed;
    be<f32>                   restart_if_within;
    be<f32>                   continue_if_within;
    be<f32>                   death_delay;
    effect_priority_t         priority;
    u8                        unknown_0;
    be<i16>                   unknown_1;
    be<i16>                   loop_start_event;
    be<i16>                   local_location;
    be<f32>                   danger_radius;
    tag_block<u8>             locations; /*!< 0xC each, not decoded */
    tag_block<effect_event_t> events;
    std::array<u8, 0x30>      unknown_2;
};

static_assert(offsetof(effect_t, events) == 0x2C);
static_assert(sizeof(effect_t) == 0x68);

/*! The sounds an effect's events play */
inline std::vector<tag_reference<> const*> effect_sounds(map_container const& map, tag_reference<> const& effect)
{
    std::vector<tag_reference<> const*> out;
    auto const               data = map.get<effect_t>(effect);
    if(!data)
        return out;
    for(auto const& event : map.span(data->events))
        for(auto const& part : map.span(event.parts))
            if(part.type.matches(tag_class_t::snd))
                out.push_back(&part.type);
    return out;
}

} // namespace blam::elegy
