#pragma once

#include "map.h"
#include "particle.h"

#include <vector>

namespace blam::elegy {

/*! One thing an effect event creates: a sound, particles, a decal, ... */
struct effect_part_t
{
    be<u16>              create_in;
    be<u16>              violence_mode;
    be<i16>              location;
    be<i16>              secondary_location;
    be<u16>              flags;
    u8                   priority;
    u8                   camera_mode;
    be<u32>              runtime_base_group; /*!< The type's group, e.g. 'snd!' */
    tag_reference<>      type;
    std::array<u8, 0x40> unknown_0; /*!< Velocity, orientation, scales */
};

static_assert(sizeof(effect_part_t) == 0x60);

/*! A moment of an effect and the parts it creates */
struct effect_event_t
{
    be<u32>                  name;
    be<u32>                  flags;
    u8                       priority;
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

/*! effect ("effe"), as far as what its events create */
struct effect_t
{
    static constexpr tag_class_t tag_class = tag_class_t::effe;

    be<u32>                   flags;
    be<i32>                   fixed_random_seed;
    be<f32>                   restart_if_within;
    be<f32>                   continue_if_within;
    be<f32>                   death_delay;
    u8                        priority;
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
