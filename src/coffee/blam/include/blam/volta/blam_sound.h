#pragma once

#include "../common/tag_class.h"
#include "blam_base_types.h"
#include "blam_tag_classes.h"
#include "blam_tag_ref.h"

#include <peripherals/enum/helpers.h>

namespace blam::sound {

enum class sample_flags_t : u32
{
    none     = 0x0,
    external = 0x1, /*!< In sounds.map, else in the map */
};

C_FLAGS(sample_flags_t, u32);

struct pitch_permutation_t
{
    bl_string name;
    f32       skip_fraction;
    f32       gain;

    enum codec_t : u16
    {
        pcm,
        xbox_adpcm,
        ima_adpcm,
        ogg,
    } codec;

    /* Next chunk of the same piece, -1 when the piece ends */
    i16 next_permutation_idx;
    u32 unknown2[2];
    u32 samples_pointer;
    u32 decoded_size; /* Ogg: bytes of 16-bit PCM once decoded */

    u32 buffer_size;
    /* Three 20-byte data refs follow: samples, mouth aperture, subtitles */
    u32 sample_size;
    sample_flags_t sample_flags;
    u32 sample_offset;
    u32 pad[2];

    /* Mouth openness, a byte per tick of the samples */
    u32 mouth_size;
    u32 mouth_flags;
    u32 mouth_offset;
    u32 mouth_pointer;
    u32 mouth_unused;

    u32 subtitle_size;
    u32 subtitle_flags;
    u32 subtitle_offset;
    u32 subtitle_pointer;
    u32 subtitle_unused;

    reference<u8> mouth_data() const
    {
        return {mouth_size, mouth_pointer};
    }

    reference<char, xbox_t, atlas_type_t::sounds> sample_data() const
    {
        return {
            sample_size,
            sample_offset,
        };
    }
};

static_assert(sizeof(pitch_permutation_t) == 124);

struct pitch_range_t
{
    bl_string name;
    f32       natural_pitch;
    Vecf2     bend_bounds;
    /* Permutations [0, actual_permutation_count) each start a piece (or are
     * a standalone variant); the rest are follow-on chunks reached only
     * through next_permutation_idx. When a piece ends, playback picks
     * another starting permutation, never the index after the last chunk. */
    i16       actual_permutation_count;
    f32       playback_rate;
    i32       padding[2];
    reference<pitch_permutation_t, grbx_t, atlas_type_t::sounds> permutations_;

    // inline std::optional<gsl::span<const pitch_permutation_t>> permutations(
    //     map_ptr const& map) const
    // {
    //     if(map.file_offset && permutations_.offset > map.file_offset)
    //     {
    //         if(auto ptr = permutations_.data(map); ptr.has_value())
    //             return ptr.value();
    //         return std::nullopt;
    //     }
    //     auto base_ptr = reinterpret_cast<const u8*>(&this[0]);
    //     return gsl::span(
    //         reinterpret_cast<const pitch_permutation_t*>(
    //             &base_ptr[permutations_.offset]),
    //         permutations_.count);
    // }
};

struct sound
{
    static constexpr tag_class_t tag_class = tag_class_t::snd;

    enum flags_t : u32
    {
        none                               = 0x0,
        fit_to_adpcm_blocksize             = 0x1,
        split_long_sound_into_permutations = 0x2,
    } flags;

    enum type_t : u16
    {
        projectile_impact,
        projectile_detonation,
        weapon_fire = 4,
        weapon_ready,
        weapon_reload,
        weapon_empty,
        weapon_charge,
        weapon_overheat,
        weapon_idle,
        object_impacts = 13,
        particle_impacts,
        slow_particle_impacts,
        unit_footsteps = 18,
        unit_dialog,
        vehicle_collision = 22,
        vehicle_engine,
        device_door = 26,
        device_force_field,
        device_machinery,
        device_nature,
        device_computers,
        music = 32,
        ambient_nature,
        ambient_machinery,
        ambient_computers,
        first_person_damage    = 39,
        scripted_dialog_player = 44,
        scripted_effect,
        scripted_dialog_other,
        scripted_dialog_force_unspatialized,
        game_event = 50,
    } type;

    enum sample_rate_t : u16
    {
        _22kHz,
        _44kHz,
    } sample_rate;

    f32 min_distance;
    f32 max_distance;
    f32 skip_fraction; /* 0 = always play, 1 = only play 1/2 times, 2 = only
                          play 1/4 times */
    Vecf2 random_pitch_bounds;
    f32   inner_cone_angle;
    f32   outer_cone_angle;
    f32   outer_cone_gain;
    f32   gain_modifier;
    f32   maximum_bend_per_second;
    u32   padding[3];
    /* Scale modifiers: a played sound's scale (0..1) moves between the
     * values at zero and at one; 0 means unmodified */
    f32   zero_skip_fraction_modifier;
    f32   zero_gain_modifier;
    f32   zero_pitch_modifier;
    u32   padding1[3];
    f32   one_skip_fraction_modifier;
    f32   one_gain_modifier;
    f32   one_pitch_modifier;
    u32   padding2[3];

    enum channels_t : u16
    {
        mono,
        stereo,
    } channels;

    enum codec_t : u16
    {
        pcm,
        xbox_adpcm,
        ima_adpcm,
        ogg,
    } codec;

    tagref_typed_t<tag_class_t::snd>                       promotion_sound;
    i16                                                    promotion_count;
    i32                                                    maximum_play_time;
    i32                                                    unknown[4];
    reference<pitch_range_t, grbx_t, atlas_type_t::sounds> pitch_ranges_;

    /*! Its pitch modifier at `scale` */
    inline f32 scaled_pitch(f32 scale) const
    {
        f32 const zero = zero_pitch_modifier == 0.f ? 1.f : zero_pitch_modifier;
        f32 const one  = one_pitch_modifier == 0.f ? 1.f : one_pitch_modifier;
        return zero + (one - zero) * scale;
    }

    // inline std::optional<gsl::span<const pitch_range_t>> pitch_ranges(
    //     map_ptr const& map) const
    // {
    //     if(auto ptr = pitch_ranges_.data(map); ptr.has_value())
    //         return ptr.value();
    //     if(map.file_offset && pitch_ranges_.offset > map.file_offset)
    //         return std::nullopt;
    //     auto* base_ptr = reinterpret_cast<const pitch_range_t*>(&this[1]);
    //     return gsl::span(base_ptr, pitch_ranges_.count);
    // }
};

static_assert(sizeof(sound) == 164);

/* Minimum and maximum distance by sound class, for tags that leave
 * them 0 (the defaults tool and Invader compile in) */
inline Vecf2 default_distances(sound::type_t type)
{
    using sound_t = sound;
    switch(type)
    {
    case sound_t::device_machinery:
    case sound_t::device_force_field:
    case sound_t::ambient_machinery:
    case sound_t::ambient_nature:
    case sound_t::device_door:
    case sound_t::music:
    case sound_t::device_nature:
        return {.9f, 5.f};
    case sound_t::weapon_empty:
    case sound_t::weapon_idle:
    case sound_t::weapon_ready:
    case sound_t::weapon_reload:
    case sound_t::weapon_charge:
    case sound_t::weapon_overheat:
        return {1.f, 9.f};
    case sound_t::scripted_dialog_other:
    case sound_t::scripted_dialog_player:
    case sound_t::game_event:
    case sound_t::unit_dialog:
    case sound_t::scripted_dialog_force_unspatialized:
        return {3.f, 20.f};
    case sound_t::first_person_damage:
    case sound_t::object_impacts:
    case sound_t::ambient_computers:
    case sound_t::particle_impacts:
    case sound_t::device_computers:
    case sound_t::slow_particle_impacts:
        return {.5f, 3.f};
    case sound_t::vehicle_engine:
    case sound_t::projectile_impact:
    case sound_t::vehicle_collision:
        return {1.4f, 8.f};
    case sound_t::weapon_fire:
        return {4.f, 70.f};
    case sound_t::scripted_effect:
        return {2.f, 5.f};
    case sound_t::projectile_detonation:
        return {8.f, 120.f};
    case sound_t::unit_footsteps:
        return {.9f, 10.f};
    default:
        return {};
    }
}

struct track_t
{
    enum flags_t : u32
    {
        none              = 0x0,
        fade_in_at_start  = 0x1,
        fade_out_at_stop  = 0x2,
        fade_in_alternate = 0x4,
    } flags;

    f32 gain;
    f32 fade_in_duration;
    f32 fade_out_duration;

    u32 padding1[8];

    tagref_typed_t<tag_class_t::snd> start;
    tagref_typed_t<tag_class_t::snd> loop;
    tagref_typed_t<tag_class_t::snd> end;

    u32 padding2[8];

    tagref_typed_t<tag_class_t::snd> alternate_loop;
    tagref_typed_t<tag_class_t::snd> alternate_end;
};

static_assert(sizeof(track_t) == 160);

struct detail_sound_t
{
    tagref_typed_t<tag_class_t::snd> sound;
    Vecf2                            random_period_bounds;
    f32                              gain;

    enum flags_t : u32
    {
        none                        = 0x0,
        dont_play_with_alternate    = 0x1,
        dont_play_without_alternate = 0x2,
    } flags;

    u32 padding[12];

    Vecf2 yaw_bounds;
    Vecf2 pitch_bounds;
    Vecf2 distance_bounds;
};

static_assert(sizeof(detail_sound_t) == 104);

struct looping_sound
{
    static constexpr tag_class_t tag_class = tag_class_t::lsnd;

    enum flags_t : u32
    {
        none            = 0x0,
        defeaning_to_ai = 0x1,
        not_a_loop      = 0x2,
        stops_music     = 0x4,
    } flags;

    f32 zero_detail_sound_period;

    u32 padding_because_effort[13];

    reference<track_t>        tracks;
    reference<detail_sound_t> detail_sounds;
};

static_assert(sizeof(looping_sound) == 84);

/* Reverb parameters, already linear (EFX/EAX reverb units) */
struct environment
{
    static constexpr tag_class_t tag_class = tag_class_t::snde;

    u32 flags;
    i16 priority;
    u16 padding;
    f32 room_intensity;
    f32 room_intensity_hf;
    f32 room_rolloff;
    f32 decay_time;
    f32 decay_hf_ratio;
    f32 reflections_intensity;
    f32 reflections_delay;
    f32 reverb_intensity;
    f32 reverb_delay;
    f32 diffusion;
    f32 density;
    f32 hf_reference;
    u32 padding2[4];
};

static_assert(sizeof(environment) == 72);

} // namespace blam::sound
