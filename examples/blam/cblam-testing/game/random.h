#pragma once

#include "game/save_state.h"
#include "game_events.h"
#include "ticks.h"

#include <coffee/components/entity_container.h>
#include <peripherals/libc/types.h>

#include <random>
#include <string_view>

/* The randomness that decides play (AI, scripts, damage, spawns, weapons)
 * comes from streams reseeded from one session seed at each map load and
 * checkpoint restore, by stream name and tick: runs from the same point
 * draw alike. Cosmetic randomness (particles, sounds) keeps its own engines */
struct GameRandom : compo::SubsystemBase
{
    using type = GameRandom;

    libc_types::u64 seed{0};
    libc_types::u64 at_tick{0};    /*!< The tick the streams were last reseeded at */
    libc_types::u32 generation{1}; /*!< Bumped on each reseed */

    void reseed(libc_types::u64 tick)
    {
        at_tick = tick;
        generation++;
    }

    /*! A stream's seed for this generation */
    libc_types::u32 seed_for(std::string_view stream) const
    {
        libc_types::u64 name = 1469598103934665603ull; /* FNV-1a */
        for(char c : stream)
        {
            name ^= static_cast<unsigned char>(c);
            name *= 1099511628211ull;
        }
        return static_cast<libc_types::u32>(mix(seed ^ mix(name) ^ mix(at_tick + 0x9e3779b97f4a7c15ull)));
    }

    /*! Reseeds `engine` once per generation, `seen` being the one it has */
    template<typename Engine>
    void sync(Engine& engine, libc_types::u32& seen, std::string_view stream) const
    {
        if(seen == generation)
            return;
        seen = generation;
        engine.seed(seed_for(stream));
    }

  private:
    static libc_types::u64 mix(libc_types::u64 x) /* splitmix64's finaliser */
    {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
        return x ^ (x >> 31);
    }
};

/*! `seed` fixes the session's; none draws one. A disk checkpoint carries
 *  its seed and takes it back */
inline GameRandom& alloc_game_random(compo::EntityContainer& e, std::optional<libc_types::u64> seed)
{
    auto& random = e.register_subsystem_inplace<GameRandom>();
    random.seed  = seed ? *seed : (static_cast<libc_types::u64>(std::random_device{}()) << 32) | std::random_device{}();
    auto& bus    = e.subsystem_cast<GameEventBus>();
    bus.addEventFunction<MapLoadEvent>(0, [&random](GameEvent&, MapLoadEvent*) { random.reseed(0); });
    bus.addEventFunction<WorldRestoreEvent>(0, [&random, &e](GameEvent&, WorldRestoreEvent*) {
        random.reseed(e.subsystem_cast<TickClock>().tick());
    });
    e.subsystem_cast<SaveState>().persist(
        "random",
        [&random](compo::EntityContainer&) { return nlohmann::json{{"seed", random.seed}}; },
        [&random](compo::EntityContainer&, nlohmann::json const& j) {
            if(j.is_object())
                random.seed = j.value("seed", random.seed);
        });
    /* The tick the world was saved on, which the streams reseed from */
    e.subsystem_cast<SaveState>().persist(
        "clock",
        [](compo::EntityContainer& e) { return nlohmann::json{{"tick", e.subsystem_cast<TickClock>().tick()}}; },
        [](compo::EntityContainer& e, nlohmann::json const& j) {
            if(j.is_object() && j.contains("tick"))
                e.subsystem_cast<TickClock>().resume_at(j.value("tick", libc_types::u64{0}));
        });
    return random;
}
