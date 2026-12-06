#pragma once

#include "map.h"
#include "particle.h"

#include <vector>

namespace blam::dimeter::obj {

/*! One thing an effect event creates: a sound, particles, a decal, ... */
struct alignas(4) effect_part_t
{
    u16                  create_in;
    u16                  violence_mode;
    i16                  location;
    u16                  flags;
    u32                  runtime_base_group; /*!< The type's group, e.g. 'snd!' */
    tag_reference<>      type;
    std::array<u8, 0x24> unknown_0; /*!< Velocity, scales */
};

static_assert(sizeof(effect_part_t) == 0x38);

/*! A moment of an effect and the parts it creates */
struct alignas(4) effect_event_t
{
    u32                      flags;
    f32                      skip_fraction;
    Vecf2                    delay;
    Vecf2                    duration;
    tag_block<effect_part_t>     parts;
    tag_block<u8>                beams;
    tag_block<u8>                accelerations;
    tag_block<particle_system_t> particle_systems;
};

static_assert(offsetof(effect_event_t, parts) == 0x18);
static_assert(sizeof(effect_event_t) == 0x38);

/*! effe, as far as what its events create */
struct alignas(4) effect_t
{
    static constexpr tag_class_t tag_class = tag_class_t::effe;

    u32                       flags;
    i16                       loop_start_event;
    i16                       local_location;
    f32                       damage_radius;
    tag_block<u8>             locations; /*!< 4 each, not decoded */
    tag_block<effect_event_t> events;
    std::array<u8, 0x14>      unknown_0;
};

static_assert(offsetof(effect_t, events) == 0x14);
static_assert(sizeof(effect_t) == 0x30);

/*! The sounds an effect's events play */
template<typename V, typename Ref>
inline std::vector<tag_reference<> const*> effect_sounds(map_container<V> const& map, Ref const& effect)
{
    std::vector<tag_reference<> const*> out;
    auto const                          data = map.template get<effect_t>(effect);
    if(!data)
        return out;
    for(auto const& event : map.span(data->events))
        for(auto const& part : map.span(event.parts))
            if(part.type.matches(tag_class_t::snd))
                out.push_back(&part.type);
    return out;
}

} // namespace blam::dimeter::obj
