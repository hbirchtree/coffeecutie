#pragma once

#include "components.h"
#include "game_events.h"
#include "audio/sounds.h"
#include "world/game_maps.h"

#include <blam/volta/blam_weapon_firing.h>
#if defined(BLAM_DIMETER)
#include <blam/dimeter/firing.h>
#endif
#if defined(BLAM_ELEGY)
#include <blam/elegy/firing.h>
#endif

/* What Halo 2 and 3 shots do where they land, whether traced or flown;
 * Halo 1's go through its effect tags */
namespace landing {

/*! Plays `sounds` (snd! references of `map`) at a point */
template<typename Proxy, typename Map, typename Sounds>
void play_sounds(Proxy& p, Map const&, Sounds const& sounds, Vecf3 const& at, bool in_hand = false)
{
    auto* bus = p.template service<comp_app::EventBus<SoundEvent>>();
    if(!bus)
        return;
    for(auto const* sound : sounds)
    {
        SoundEvent     ev{.type = SoundEvent::play_sound};
        PlaySoundEvent play{
            .external = ExternalSound{world::game_of<Map>::game, sound->tag_id.value()}.key(),
            .position = in_hand ? PlaySoundEvent::in_hand : at,
            .relative = in_hand,
        };
        bus->inject(ev, &play);
    }
}

/*! Shows an effect's particles and decals */
template<typename Proxy, typename Map>
void show_effect(Proxy& p, Map const&, libc_types::u32 effect, Vecf3 const& at, Vecf3 const& normal, Vecf3 const& incoming)
{
    GameEvent         ev{.type = GameEvent::ImpactEffect};
    ImpactEffectEvent fx{
        .effect   = {world::game_of<Map>::game, effect},
        .position = at,
        .normal   = normal,
        .incoming = incoming,
    };
    p.template subsystem<GameEventBus>().inject(ev, &fx);
}

/*! An effect whole: its sounds, and what it shows */
template<typename Proxy, typename Map, typename Effect>
void play_effect(
    Proxy& p, Map const& map, Effect const& effect, Vecf3 const& at, Vecf3 const& normal, Vecf3 const& incoming, bool in_hand = false)
{
    play_sounds(p, map, effect_sounds(map, effect), at, in_hand);
    show_effect(p, map, effect.tag_id.value(), at, normal, incoming);
}

/*! What `shot` sounds and looks like answering a global material so */
template<typename Proxy, typename Map, typename Shot>
void land_on(
    Proxy&                 p,
    Map const&             map,
    Shot const&            shot,
    libc_types::i16        material,
    Vecf3 const&           at,
    Vecf3 const&           normal,
    Vecf3 const&           incoming,
    blam::landing_effect_t slot = blam::landing_effect_t::detonate)
{
    play_sounds(p, map, impact_sounds(shot, map, material, slot), at);
    for(auto const* effect : impact_effects(shot, map, material, slot))
        show_effect(p, map, effect->tag_id.value(), at, normal, incoming);
}

/*! A shot's explosion, hurting what is near: `roll` picks from its range */
template<typename Proxy, typename Map, typename Shot>
void explode(Proxy& p, Map const& map, Shot const& shot, Vecf3 const& at, libc_types::u64 shooter, libc_types::f32 roll)
{
    auto const blast = detonation(shot, map);
    if(!blast)
        return;
    AreaDamageEvent area{
        .position = at,
        .shooter  = shooter,
        .amount   = glm::mix(blast->damage.x, blast->damage.y, roll),
        .radius   = blast->radius,
        .push     = blast->push,
        .kind     = blast->kind,
    };
    GameEvent ev{.type = GameEvent::AreaDamage};
    p.template subsystem<GameEventBus>().inject(ev, &area);
}

} // namespace landing
