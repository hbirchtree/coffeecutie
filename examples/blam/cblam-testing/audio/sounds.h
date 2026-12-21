#pragma once

#include <array>
#include "data.h"
#include "game_events.h"

#include <peripherals/concepts/sound_api.h>

struct SoundEvent
{
    enum type_t
    {
        loop_sound,
        play_sound,
        clear_all,
        stop_sound,
        background_sound_transition,
        update_sound,
        class_gain,
        alternate, /*!< sound_looping_set_alternate: AlternateSoundEvent */
    } type;

    libc_types::u64 entity_id{0};

    /* entity_id range for scenario sound scenery ('SSCE' << 32) */
    static constexpr libc_types::u64 sound_scenery_base =
        0x5353434500000000ULL;
};

struct LoopSoundEvent
{
    static constexpr auto event_type = SoundEvent::loop_sound;

    enum class usage_t
    {
        general,
        background_track,
    };

    blam::tagref_t const* sound{};
    usage_t               usage{usage_t::general};
    libc_types::u64       external{0}; /*!< SoundCache::external key, instead of sound */
};

/*! Moves a looping sound for `entity_id`, scales its gain and pitch */
/*! sound_class_set_gain: the classes' volume eases to `gain` */
struct ClassGainEvent
{
    static constexpr auto event_type = SoundEvent::class_gain;

    libc_types::u64 classes{0}; /*!< Bit per snd! class */
    libc_types::f32 gain{1.f};
    libc_types::f32 seconds{0.f};
};

struct UpdateSoundEvent
{
    static constexpr auto event_type = SoundEvent::update_sound;

    Vecf3           position{};
    libc_types::f32 gain{1.f};
    libc_types::f32 pitch{1.f};
    libc_types::f32 scale{-1.f}; /*!< For the snd! scale modifiers, <0 = none */
};

/*! A looping sound's tracks turn to their alternate loops, or back */
struct AlternateSoundEvent
{
    static constexpr auto event_type = SoundEvent::alternate;

    bool alternate{true};
};

/*! A sound another game's loader decoded and registered with SoundCache:
 * which game, and its tag there. key() is what the sound events and
 * SoundCache::external take */
using ExternalSound = GameTag<blam::tag_class_t::snd>;

struct PlaySoundEvent
{
    static constexpr auto event_type = SoundEvent::play_sound;

    blam::tagref_t const* sound{};
    blam::tag_t const*    sound_tag{};
    libc_types::u64       external{0}; /*!< SoundCache::external key, instead of sound */
    compo::time_point     time{};

    /* relative = position is an offset from the listener, {0,0,0} = at the ear
     * Positioning only affects mono sounds */
    /*! What a seat's own hands make, relative: right, up, back */
    static inline Vecf3 const in_hand{0.f, -.15f, -.3f};
    Vecf3                 position{};
    bool                  relative{false};
    bool                  looping{false};
};

struct BackgroundSoundTransitionEvent
{
    static constexpr auto event_type = SoundEvent::background_sound_transition;

    /* nullptr = fade out only, no new track */
    blam::tagref_t const* sound{nullptr};
    blam::tag_t const*    sound_tag{nullptr}; // special-case for title track for now
    libc_types::u64       external{0}; /*!< SoundCache::external key, instead of sound */
};

struct SoundPreferences : compo::SubsystemBase
{
    using type = SoundPreferences;

    f32 master_volume{1.f};
    /* Play the permutations the tags skip: lines recorded and left out */
    bool cut_lines{false};
    /* dB over the mix: lows raised, highs cut */
    f32  bass{0.f};
    f32  treble{0.f};
    bool tone_controls{false}; /*!< Whether the device can do either */
    /* dB per kind of sound, by its tag class */
    enum mix_t : libc_types::u8
    {
        first_person, /*!< The player's own weapons, played at the listener */
        weapons,
        impacts, /*!< Projectiles hitting and exploding, things knocking about */
        vehicles,
        footsteps,
        dialogue,
        devices,
        ambience,
        music,
        other,
        mix_count,
    };
    static constexpr std::array<char const*, mix_count> mix_names = {
        "firstPerson", "weapons", "impacts", "vehicles", "footsteps", "dialogue", "devices", "ambience", "music", "other"};
    std::array<f32, mix_count> mix{};
    static constexpr f32 max_bass{12.f}, min_treble{-12.f};
    /* Applied by resetting the device */
    semantic::concepts::sound::output_mode_t output{semantic::concepts::sound::output_mode_t::headphones};
};

void alloc_sound_system(compo::EntityContainer& e, bool enabled);
