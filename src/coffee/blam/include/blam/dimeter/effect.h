#pragma once

#include "map.h"
#include "particle.h"

#include <blam/common/effect_types.h>

#include <vector>

namespace blam::dimeter::obj {

enum class effect_part_flags_t : u16
{
    none                             = 0x0,
    face_down_regardless_of_location = 0x1,
    offset_origin_away_from_geometry = 0x2,
    never_attached_to_object         = 0x4,
    disabled_for_debugging           = 0x8,
    draw_regardless_of_distance      = 0x10,
};
C_FLAGS(effect_part_flags_t, u16);

/*! One thing an effect event creates: a sound, particles, a decal, ... */
struct alignas(4) effect_part_t
{
    effect_environment_t create_in;
    effect_violence_t    violence_mode;
    i16                  location;
    effect_part_flags_t  flags;
    u32                  runtime_base_group; /*!< The type's group, e.g. 'snd!' */
    tag_reference<>      type;
    std::array<u8, 0x24> unknown_0; /*!< Velocity, scales */
};

static_assert(sizeof(effect_part_t) == 0x38);

enum class effect_event_flags_t : u32
{
    none                   = 0x0,
    disabled_for_debugging = 0x1,
};
C_FLAGS(effect_event_flags_t, u32);

/*! A moment of an effect and the parts it creates */
struct alignas(4) effect_event_t
{
    effect_event_flags_t     flags;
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

enum class effect_flags_t : u32
{
    none                                = 0x0,
    deleted_when_attachment_deactivates = 0x1,
};
C_FLAGS(effect_flags_t, u32);

/*! effe, as far as what its events create */
struct alignas(4) effect_t
{
    static constexpr tag_class_t tag_class = tag_class_t::effe;

    effect_flags_t            flags;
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
