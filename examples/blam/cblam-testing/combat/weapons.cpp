#include "combat/weapons.h"
#include "game/random.h"

#include "loading/blam_files.h"
#include "components.h"
#include "game/ctf.h"
#include "data.h"
#include "animation/model_markers.h"
#include "world/object_functions.h"
#include "network/networking.h"
#include "physics.h"
#include "combat/projectiles.h"
#include "combat/landing.h"
#include "ai/allegiance.h"
#include "game/game_mode.h"
#include "selected_version.h"
#include "audio/sounds.h"
#include "ticks.h"
#include "world/game_items.h"
#include "world/game_maps.h"

#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_unit.h>
#include <blam/volta/blam_weapon_firing.h>

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>
#include <random>
#include <set>

using WeaponManifest = compo::SubsystemManifest<
    type_list_t<
        PlayerInput,
        const PlayerInfo,
        const PlayerCamera,
        const NetworkInfo,
        const Attachment,
        const AnimationPlayback,
        const BipedStatus,
        BipedEquipment,
        Model,
        const ObjectPhysics,
        const Actor>,
    world::with_game_maps_t<
        world::GameItems,
        const GameRandom,
        GameEventBus,
        PhysicsBus,
        const NetworkState,
        const LoadingStatus,
        const GameState,
        const AllegianceState>,
    type_list_t<comp_app::EventBus<SoundEvent>>>;

struct WeaponSystem : compo::RestrictedSubsystem<WeaponSystem, WeaponManifest>
{
    using type  = WeaponSystem;
    using Proxy = compo::proxy_of<WeaponManifest>;

    using weapon_t  = blam::scn::weapon;
    using trigger_t = weapon_t::trigger_t;
    using input_t   = weapon_t::weapon_function_in_t;
    using weapon_id = GameTag<blam::tag_class_t::weap>;

    /* A body's presses this frame */
    struct intent_t
    {
        bool swap{false};
        bool reload{false};
        bool toss{false};
        bool cycle{false};
        bool strike{false};
        bool infected{false}; /* Infection's infected only strike */
    };

    struct state_t
    {
        f32  cooldown{0.f};
        f32  cooldown2{0.f};    /* a mounted gun's second trigger */
        f32  illumination{0.f}; /* the flash, 1 as it fires */
        bool firing{false};     /* held last frame */
        bool firing2{false};
        bool fired{false};      /* shot this frame */
        f32  reloading{0.f};    /* seconds left */
        f32  reload_time{0.f};  /* seconds the reload takes */
        bool reload_more{false}; /* another round's reload follows this one */
        f32  striking{0.f};     /* melee, seconds left */
        f32  strike_queued{0.f}; /* a melee press waiting for the last to end */
        f32  charge{-1.f};      /* held while charging, s; <0 when not */
        f32  spin{0.f};         /* rate of fire wound up, 0 to 1 */
        f32  error{0.f};        /* held fire's spread, 0 to 1 of its error angles */
        bool spins{false};      /* the trigger winds up at all */
        i16  burst{0};          /* shots left of the last pull */
        weapon_id weapon{};     /* what it is for */
    };

    WeaponSystem()
    {
        this->priority = 850;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        p.template subsystem<GameRandom>().sync(m_rng, m_random_seen, "weapons");
        auto const ticks = m_ticks->take();

        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(files.load_generation != m_generation)
        {
            m_generation = files.load_generation;
            m_states.clear();
            m_blurred_guns.clear();
            m_throws.clear();
            m_fire_queue->poll();
            m_shots.clear();
            m_grenades.clear();
            m_landings.clear();
        }
        if(!world::world_loaded(p))
            return;
        {
            f32 elapsed = 0.f;
            for(auto const& tick : ticks)
                elapsed += tick.seconds;
            advance_landings(p, elapsed);
        }
        bool const halo1 =
            p.template subsystem<LoadingStatus>().loaded_map == LoadingStatus::loaded;
        mark_reticles(p, files);
        if(halo1)
        {
            zoom_sounds(p, files);
            if(!p.template subsystem<NetworkState>().replica)
            {
                f32 dt = 0.f;
                for(auto const& tick : ticks)
                    dt += tick.seconds;
                tidy_litter(p, dt, files.container.magic);
            }
        }

        std::set<u64> live;
        for(auto ent : p.template select<
                       PlayerInput,
                       PlayerInfo,
                       PlayerCamera,
                       NetworkInfo>())
        {
            auto [input, info, cam, net] = ent.components();
            /* Presses are taken whether or not they can be acted on; a
             * client's swap is the server's to make. Infection's infected
             * only strike, and reload is acted on a tick: a press between
             * ticks waits for one */
            bool const infected = p.template subsystem<GameState>().infected(info.player_idx);
            intent_t   intent{
                  .swap = std::exchange(input.intent.swap, false) &&
                        !p.template subsystem<NetworkState>().replica && !infected,
                  .reload   = !ticks.empty() && std::exchange(input.intent.reload, false) && !infected,
                  .toss     = std::exchange(input.intent.grenade, false) && !infected,
                  .cycle    = std::exchange(input.intent.grenade_switch, false),
                  .strike   = std::exchange(input.intent.melee, false),
                  .infected = infected,
            };
            /* A gunner fires the vehicle's weapon, a body its own, and so
             * does a passenger whose seat allows it; the free camera has
             * nothing to shoot with */
            u64 const   riding  = info.riding.vehicle;
            auto const  mounted = riding ? mounted_weapon(p, info, files) : weapon_id{};
            bool const  armed   = riding && !mounted.valid() && info.riding.armed;
            auto*       equip   = p.template get<BipedEquipment>(ent.id());
            auto const* carried = equip ? equip->drawn(files.load_generation) : nullptr;
            weapon_id const weapon =
                mounted.valid()                 ? mounted
                : (!riding || armed) && carried ? carried->id
                                                : weapon_id{};
            /* A body its peer moves switches here, and does nothing else */
            if(info.is_remote() && !info.mode.simulated && intent.swap && !riding && equip &&
               equip->weapons[1].id.valid())
            {
                std::swap(equip->weapons[0], equip->weapons[1]);
                equip->reloading = false;
                continue;
            }
            /* A remote body the server simulates fires here too */
            if((info.is_remote() && !info.mode.simulated) || !weapon.valid() ||
               (riding ? info.riding.exiting
                       : !info.mode.physics || !biped_in_play(info, cam, net)))
                continue;
            world::with_map(p, weapon.game, [&](auto const& map) {
                operate(p, ent.id(), input, info, cam, equip, mounted.valid(), map, weapon, ticks, intent, live);
            });
        }
        std::erase_if(m_states, [&live](auto const& e) {
            return !live.contains(e.first);
        });
        if(halo1)
        {
            drive_held(p, files.load_generation, files.container.magic);
            hush(p);
        }
        m_fire_queue->poll();
        for(auto const& shot : std::exchange(m_shots, {}))
            fire(p, shot, files);
        if(!halo1)
        {
            m_use_queue->poll();
            if(!p.template subsystem<NetworkState>().replica)
            {
                f32 elapsed = 0.f;
                for(auto const& tick : ticks)
                    elapsed += tick.seconds;
                take_items(p, elapsed);
            }
            return;
        }

        m_use_queue->poll();
        if(!p.template subsystem<NetworkState>().replica)
            pick_up(p, files);
    }

    /* One body's weapon over this frame's ticks: rate of fire, magazine,
     * heat and charge, read from any game's weapon through its firing
     * overloads. Spin-up, misfires, overcharge, the dry click and a carried
     * flag are Halo 1's so far */
    template<typename Map>
    void operate(
        Proxy&                        p,
        u64                           id,
        PlayerInput&                  input,
        PlayerInfo const&             info,
        PlayerCamera const&           cam,
        BipedEquipment*               equip,
        bool                          mounted,
        Map const&                    map,
        weapon_id                     weapon_tag,
        std::vector<TickEvent> const& ticks,
        intent_t&                     intent,
        std::set<u64>&                live)
    {
        constexpr bool halo1  = world::game_of<Map>::game == MapGameEvent::halo1;
        auto const     weapon = world::lookup<typename world::game_of<Map>::weapon>(map, weapon_tag);
        if(!weapon)
            return;
        auto const         modes  = firing_modes(*weapon, map);
        blam::tag_t const* h1_tag = nullptr;
        if constexpr(halo1)
            h1_tag = weapon.tag;
        live.insert(id);
        auto& state = m_states[id];
        /* Another weapon starts afresh */
        if(state.weapon != weapon_tag)
            state = {.weapon = weapon_tag};
        u64 const riding  = info.riding.vehicle;
        u64 const vehicle = mounted ? riding : 0;

        /* Grenades are thrown on foot, unless what is held forbids it */
        bool const throwing =
            !riding && equip &&
            grenade(p, id, info, cam, *equip, map, ticks, intent.toss && !prevents_grenades(*weapon), intent.cycle);
        /* A strike on foot stops the gun until it is done; a press during
         * one waits for it */
        for(auto const& tick : ticks)
        {
            state.striking      = std::max(state.striking - tick.seconds, 0.f);
            state.strike_queued = std::max(state.strike_queued - tick.seconds, 0.f);
        }
        if(intent.strike)
            state.strike_queued = press_buffer;
        if(state.strike_queued > 0.f && !riding && !throwing && state.striking <= 0.f)
        {
            state.strike_queued = 0.f;
            state.striking      = melee_time;
            state.reloading = 0.f;
            pull(p, id, info, cam, weapon_tag, h1_tag, mounted, true);
        }
        /* Nothing to fire (a flag): melee alone; a pull, or switching
         * back to a weapon, lets go of it */
        if(modes.empty())
        {
            if constexpr(halo1)
                if((intent.swap || (input.intent.fire && !throwing && state.striking <= 0.f)) &&
                   !intent.infected && equip->objective.tag == h1_tag)
                {
                    m_hold_fire.insert(id);
                    EquipWeaponEvent drop{
                        .entity_id = id, .weapon = h1_tag->tag_id, .mode = EquipWeaponEvent::drop};
                    GameEvent ev{.type = GameEvent::EquipWeapon};
                    p.template subsystem<GameEventBus>().inject(ev, &drop);
                }
            return;
        }
        auto const& trigger = modes[0];
        /* The pull that let go of a flag fires nothing until released */
        if(!input.intent.fire)
            m_hold_fire.erase(id);
        bool const pulled = input.intent.fire && !throwing && state.striking <= 0.f &&
                            !m_hold_fire.contains(id) && !intent.infected;

        /* Bodies switch, reload and run dry; vehicle guns don't */
        auto* ammo = vehicle ? nullptr : &equip->weapons[0];
        if(ammo && intent.swap && equip->weapons[1].id.valid())
        {
            std::swap(equip->weapons[0], equip->weapons[1]);
            equip->reloading = false;
            return;
        }
        auto const* magazine = ammo ? magazine_of(*weapon, trigger, map) : nullptr;
        i16 const   per_shot = std::max<i16>(rounds_per_shot(trigger), 1);

        /* A rate of zero fires once a pull. A trigger with a spin-up
         * winds from its first rate to its last over the acceleration
         * time; let go, it winds down without firing (the barrel spins on) */
        bool spins = false;
        if constexpr(halo1)
            spins = trigger.acceleration_time > 0.f &&
                    trigger.maximum_rate_of_fire.y > trigger.maximum_rate_of_fire.x;
        state.spins          = spins;
        bool const automatic = repeats(trigger);
        /* A trigger that charges fires as it is let go: its partner's
         * shot once charged */
        f32 const  charge_time = charging_time(trigger);
        bool const charges     = charge_time > 0.f && modes.size() > 1;
        /* A mounted gun's second trigger fires alongside its first:
         * the tank's gun, the banshee's fuel rod */
        bool const held2 = mounted && modes.size() > 1 && !charges && input.intent.fire2 &&
                           state.striking <= 0.f;
        /* The trigger is looked at once a tick */
        for(auto const& tick : ticks)
        {
            f32 const dt    = tick.seconds;
            f32 const hurry = dt * info.speed_scale();
            state.fired     = false;
            state.cooldown  = std::max(state.cooldown - hurry, 0.f);
            /* A round at a time stops for the trigger once one is in */
            if(state.reloading > 0.f && magazine && by_rounds(*magazine) && pulled &&
               ammo->rounds_loaded >= per_shot)
            {
                state.reloading   = 0.f;
                state.reload_more = false;
            }
            if(state.reloading > 0.f && (state.reloading -= hurry) <= 0.f && magazine)
            {
                refill(*ammo, *magazine);
                state.reload_more =
                    ammo->rounds_loaded < rounds_loaded_maximum(*magazine) && ammo->rounds_total > 0;
            }
            bool const loaded = !magazine || ammo->rounds_loaded >= per_shot;
            if(magazine && state.reloading <= 0.f && ammo->rounds_total > 0 &&
               ammo->rounds_loaded < rounds_loaded_maximum(*magazine) &&
               (intent.reload || !loaded || state.reload_more))
            {
                /* Held through the first-person reload, as Halo does
                 * for a magazine with no reload time of its own */
                f32 clip = ammo->reload_length;
                if constexpr(halo1)
                    clip = fp_reload_seconds(p, *weapon, ammo->rounds_loaded == 0);
                state.reloading   = std::max({reload_time(*magazine), clip, dt});
                state.reload_time = state.reloading;
                state.reload_more = false;
                intent.reload   = false;
                if(!vehicle)
                    ++equip->reloads;
            }
            if(ammo)
                cool(*ammo, *weapon, dt);
            bool const ready =
                loaded && state.reloading <= 0.f && (!ammo || !spent(*ammo, *weapon));
            bool const able = ready && state.cooldown <= 0.f;
            f32        rate = rate_of_fire(trigger);
            if constexpr(halo1)
                if(spins)
                {
                    if(pulled && ready)
                        state.spin = std::min(state.spin + dt / trigger.acceleration_time, 1.f);
                    else if(trigger.deceleration_time > 0.f)
                        state.spin = std::max(state.spin - dt / trigger.deceleration_time, 0.f);
                    else
                        state.spin = 0.f;
                    rate = glm::mix(
                        trigger.maximum_rate_of_fire.x, trigger.maximum_rate_of_fire.y, state.spin);
                }
            bool const held  = pulled;
            i32        fires = -1;
            /* A fresh pull on nothing to fire: the dry click */
            if constexpr(halo1)
            {
                bool const dry = magazine ? !loaded && ammo->rounds_total < per_shot
                                          : ammo && spent(*ammo, *weapon);
                if(held && !state.firing && dry && state.reloading <= 0.f)
                    dry_pull(p, id, trigger);
            }
            if(charges)
            {
                if(held && !state.firing && able)
                    state.charge = 0.f;
                else if(held && state.charge >= 0.f)
                {
                    state.charge += dt;
                    /* Held charged for too long: what the trigger then
                     * does, let off or blown */
                    if constexpr(halo1)
                    {
                        using action_t = trigger_t::overcharged_action_t;
                        if(trigger.overcharged_action != action_t::none &&
                           state.charge >= trigger.charging_time + trigger.charged_time)
                        {
                            if(trigger.overcharged_action == action_t::discharge)
                                fires = 1;
                            else if(ammo)
                                detonate(p, id, *ammo, *weapon);
                            state.charge = -1.f;
                        }
                    }
                } else if(!held && state.charge >= 0.f)
                {
                    fires        = state.charge >= charge_time ? 1 : 0;
                    state.charge = -1.f;
                }
            } else if(held && (automatic || !state.firing))
            {
                fires = 0;
                if(!automatic && able)
                    state.burst = shots_per_pull(trigger) - 1;
            } else if(state.burst > 0)
            {
                fires = 0;
                if(able)
                    state.burst--;
            }
            if(fires >= 0 && able)
            {
                auto const& mode = modes[fires];
                if(rate > 0.f)
                    state.cooldown += 1.f / rate;
                if constexpr(halo1)
                    if(!ammo)
                        state.cooldown = std::max(state.cooldown, chamber_time(*weapon, mode, map));
                state.fired = true;
                /* A battery run low misfires some of its pulls */
                bool misfires = false;
                if constexpr(halo1)
                {
                    misfires = ammo && weapon->age_misfire_start > 0.f &&
                               ammo->age >= weapon->age_misfire_start &&
                               chance() < weapon->age_misfire_chance;
                    if(misfires)
                        misfire(p, id, mode);
                }
                if(!misfires)
                {
                    state.illumination = 1.f;
                    if(magazine)
                        ammo->rounds_loaded -= per_shot;
                    if(ammo)
                        heat_up(p, id, *ammo, *weapon, mode);
                    pull(p, id, info, cam, weapon_tag, h1_tag, mounted, false,
                         static_cast<u16>(fires), state.error);
                }
            }
            state.firing = held;
            /* Held, the spread widens over the error acceleration time;
             * let go, it narrows over the deceleration time */
            if(f32 const widen = error_acceleration_time(trigger); held && ready)
                state.error = widen > 0.f ? std::min(state.error + dt / widen, 1.f) : 1.f;
            else if(f32 const narrow = error_deceleration_time(trigger); narrow > 0.f)
                state.error = std::max(state.error - dt / narrow, 0.f);
            else
                state.error = 0.f;
            state.cooldown2 = std::max(state.cooldown2 - dt, 0.f);
            if(held2)
            {
                f32 const  rate2      = rate_of_fire(modes[1]);
                bool const automatic2 = repeats(modes[1]);
                if((automatic2 || !state.firing2) && state.cooldown2 <= 0.f)
                {
                    if(rate2 > 0.f)
                        state.cooldown2 += 1.f / rate2;
                    if constexpr(halo1)
                        state.cooldown2 = std::max(state.cooldown2, chamber_time(*weapon, modes[1], map));
                    state.fired        = true;
                    state.illumination = 1.f;
                    pull(p, id, info, cam, weapon_tag, h1_tag, true, false, 1);
                }
            }
            state.firing2 = held2;
            if(ammo)
            {
                ammo->charged  = charges && state.charge >= charge_time;
                ammo->charging = charges && state.charge >= 0.f;
            }
            if(f32 const recovery = illumination_recovery_time(trigger); recovery > 0.f)
                state.illumination = std::max(state.illumination - dt / recovery, 0.f);
            else if(!state.fired)
                state.illumination = 0.f;
        }

        if(!vehicle)
        {
            equip->reloading       = state.reloading > 0.f;
            equip->reload_progress = equip->reloading && state.reload_time > 0.f
                                         ? 1.f - state.reloading / state.reload_time
                                         : 0.f;
            if constexpr(halo1)
                drive_functions(
                    p, id, *weapon, state, pulled || state.spin > 0.f, map, ammo,
                    charges ? charge_time : 0.f);
        } else if constexpr(halo1)
            drive_vehicle(
                p, vehicle, *weapon, state, pulled || state.spin > 0.f, map.magic,
                static_cast<u32>(ticks.size()));
    }

    /* What taking an item sounds like, to the seat that took it */
    void sound_taken(Proxy& p, world::GameItems::id_t const& id, Vecf3 const& at, bool own)
    {
        world::with_map(p, id.game, [&](auto const& map) {
            using game = world::game_of<std::decay_t<decltype(map)>>;
            if constexpr(game::game != MapGameEvent::halo1)
            {
                auto const play = [&](auto const& item) {
                    if(item && pickup_sound(*item).valid())
                        landing::play_sounds(p, map, std::array{&pickup_sound(*item)}, at, own);
                };
                play(world::lookup<typename game::weapon>(map, id));
                play(world::lookup<typename game::equipment>(map, id));
            }
        });
    }

    /* Rounds a full weapon of another game comes with, and the most it can
     * have in reserve */
    struct supply_t
    {
        std::array<u16, 2> rounds{};
        u16                most{0};
    };

    supply_t supply_of(Proxy& p, world::GameItems::id_t const& id)
    {
        supply_t out;
        world::with_map(p, id.game, [&](auto const& map) {
            using weapon_type = typename world::game_of<std::decay_t<decltype(map)>>::weapon;
            if constexpr(world::game_of<std::decay_t<decltype(map)>>::game != MapGameEvent::halo1)
                if(auto const weapon = world::lookup<weapon_type>(map, id))
                {
                    auto const modes = firing_modes(*weapon, map);
                    if(auto const* magazine = modes.empty() ? nullptr : magazine_of(*weapon, modes[0], map))
                    {
                        auto const count = [](i16 rounds) { return static_cast<u16>(std::max<i16>(rounds, 0)); };
                        out.rounds = {count(rounds_loaded_maximum(*magazine)), count(rounds_total_initial(*magazine))};
                        out.most   = count(rounds_reserved_maximum(*magazine));
                    }
                }
        });
        return out;
    }

    /* What another game's equipment is, besides a grenade */
    blam::powerup_t powerup_in(Proxy& p, world::GameItems::id_t const& id)
    {
        blam::powerup_t out;
        world::with_map(p, id.game, [&](auto const& map) {
            using game = world::game_of<std::decay_t<decltype(map)>>;
            if constexpr(game::game != MapGameEvent::halo1)
                if(auto const equipment = world::lookup<typename game::equipment>(map, id))
                    out = powerup_of(*equipment, map);
        });
        return out;
    }

    /* The rounds an ammo pack adds to a weapon carried, up to its reserve */
    u16 pack_rounds(Proxy& p, BipedEquipment::weapon_t const& carried, world::GameItems::id_t const& pack)
    {
        i32 out = 0;
        world::with_map(p, carried.id.game, [&](auto const& map) {
            using game = world::game_of<std::decay_t<decltype(map)>>;
            if constexpr(game::game != MapGameEvent::halo1)
                if(auto const weapon = world::lookup<typename game::weapon>(map, carried.id); weapon && game::game == pack.game)
                {
                    auto const modes = firing_modes(*weapon, map);
                    if(auto const* magazine = modes.empty() ? nullptr : magazine_of(*weapon, modes[0], map))
                        out = std::min<i32>(
                            rounds_of_pack(*magazine, map, pack.tag), rounds_reserved_maximum(*magazine) - carried.rounds_total);
                }
        });
        return static_cast<u16>(std::max(out, 0));
    }

    /* Walking over it: a grenade of a kind carried, a powerup, or rounds for a
     * weapon carried, while there is use for it. True once nothing of it is left */
    bool walk_over(Proxy& p, u64 player, PlayerInfo const& info, world::GameItems::item_t& item, BipedEquipment& equip)
    {
        if(auto const powerup = powerup_in(p, item.id); wanted_powerup(p, player, info, powerup.type))
        {
            GameEvent    ev{.type = GameEvent::PowerUp};
            PowerUpEvent taken{.unit = player, .powerup = powerup};
            p.template subsystem<GameEventBus>().inject(ev, &taken);
            return true;
        }
        for(auto& weapon : equip.weapons)
            if(u16 const rounds = weapon.id.valid() ? pack_rounds(p, weapon, item.id) : 0; rounds > 0)
            {
                weapon.rounds_total = static_cast<u16>(weapon.rounds_total + rounds);
                return true;
            }
        for(auto& kind : equip.equipment)
            if(kind.id.key() == item.id.key() && kind.left < kind.most)
            {
                kind.left++;
                return true;
            }
        for(auto& weapon : equip.weapons)
            if(weapon.id.valid() && weapon.id.key() == item.id.key())
            {
                auto const supply = supply_of(p, item.id);
                auto       rounds = item.rounds.value_or(supply.rounds);
                u16 const  room   = static_cast<u16>(std::max(supply.most - weapon.rounds_total, 0));
                if(room == 0 || rounds[0] + rounds[1] == 0)
                    return false;
                /* Its reserve first, as Halo 1's */
                u16 const from_reserve = std::min(room, rounds[1]);
                u16 const from_loaded  = std::min(static_cast<u16>(room - from_reserve), rounds[0]);
                weapon.rounds_total    = static_cast<u16>(weapon.rounds_total + from_reserve + from_loaded);
                rounds                 = {static_cast<u16>(rounds[0] - from_loaded), static_cast<u16>(rounds[1] - from_reserve)};
                item.rounds            = rounds;
                return rounds == std::array<u16, 2>{};
            }
        return false;
    }

    /* Another game's grenades and rounds are taken by walking over them; a
     * weapon within reach by holding use, into the hand in place of what was
     * held there */
    void take_items(Proxy& p, f32 elapsed)
    {
        auto& lying = p.template subsystem<world::GameItems>();
        auto& items = lying.items;
        if(p.template subsystem<GameState>().kind == GameState::kind_t::multiplayer)
            lying.respawn(elapsed);
        for(auto ent : p.template select<PlayerInfo, PlayerCamera, BipedEquipment>())
        {
            auto [info, cam, equip] = ent.components();
            /* Held on, as Halo 1's swap: one weapon a hold */
            u32 const held_ticks  = m_using[ent.id()];
            bool&     spent_press = m_swapped[ent.id()];
            if(held_ticks == 0)
                spent_press = false;
            auto const* status = p.template get<BipedStatus>(ent.id());
            if(!info.mode.physics || (status && status->dead))
                continue;
            Vecf3 const body = cam.camera.position - Vecf3(0.f, 0.f, info.biped.eye_height - info.biped.height * .5f);
            for(auto it = items.begin(); it != items.end(); ++it)
            {
                auto const* model = p.template get<Model>(it->entity);
                if(!model || glm::distance(model->position, body) >= item_reach)
                    continue;
                auto const before = it->rounds;
                bool const gone   = walk_over(p, ent.id(), info, *it, equip);
                if(!gone && it->rounds == before)
                    continue;
                cDebug("Player {} walks over {:#x}, {}", info.player_idx, it->id.tag, gone ? "all of it" : "some left");
                sound_taken(p, it->id, body, info.is_local_seat());
                if(gone)
                {
                    u64 const entity = lying.take(it);
                    p.remove_entity_if([entity](compo::Entity const& en) { return en.id == entity; });
                }
                break;
            }
            if(held_ticks < PlayerInput::swap_hold_ticks || spent_press)
                continue;
            auto        best = items.end();
            f32         near = item_reach;
            for(auto it = items.begin(); it != items.end(); ++it)
                if(auto const* model = p.template get<Model>(it->entity))
                    if(f32 const d = glm::distance(model->position, body);
                       d < near && is_weapon(p, it->id) && it->id.key() != equip.weapons[0].id.key())
                    {
                        near = d;
                        best = it;
                    }
            if(best == items.end())
                continue;
            auto const               rounds = best->rounds.value_or(supply_of(p, best->id).rounds);
            BipedEquipment::weapon_t taken{.id = {best->id.game, best->id.tag}};
            taken.rounds_loaded = rounds[0];
            taken.rounds_total  = rounds[1];
            cDebug("Player {} takes weapon {:#x}", info.player_idx, best->id.tag);
            sound_taken(p, best->id, body, info.is_local_seat());
            /* An empty slot keeps what was in hand; with both full it is dropped */
            if(!equip.weapons[1].id.valid())
                equip.weapons[1] = equip.weapons[0];
            else if(equip.weapons[0].id.valid() && equip.weapons[0].id.game != MapGameEvent::halo1)
                lying.drops.push_back({
                    .id     = {equip.weapons[0].id.game, equip.weapons[0].id.tag},
                    .at     = body,
                    .rounds = std::array{equip.weapons[0].rounds_loaded, equip.weapons[0].rounds_total},
                });
            equip.weapons[0] = taken;
            spent_press      = true;
            u64 const gone   = lying.take(best);
            p.remove_entity_if([gone](compo::Entity const& en) { return en.id == gone; });
        }
    }

    static bool is_weapon(Proxy& p, world::GameItems::id_t const& id)
    {
        bool out = false;
        world::with_map(p, id.game, [&](auto const& map) {
            out = static_cast<bool>(world::lookup<typename world::game_of<std::decay_t<decltype(map)>>::weapon>(map, id));
        });
        return out;
    }

    /* The authority hands out what bodies walk over, local and remote alike:
     * ammo for what they carry, a weapon into a free slot, or a swap when
     * they hold use. A weapon given up for ammo lies on with what is left */
    void pick_up(Proxy& p, BlamFiles<halo_version> const& files)
    {
        std::set<u64> taken;
        for(auto ent : p.template select<PlayerInfo, PlayerCamera, NetworkInfo, BipedEquipment>())
        {
            auto [info, cam, net, equip] = ent.components();
            /* Held on, it takes the next weapon it walks over, one a press */
            u32 const held_ticks  = m_using[ent.id()];
            bool&     spent_press = m_swapped[ent.id()];
            if(held_ticks == 0)
                spent_press = false;
            bool const held = held_ticks >= PlayerInput::swap_hold_ticks && !spent_press;
            /* Back from the dead, it is still where it fell for a moment:
             * what it dropped there is not its own again */
            auto& grace = m_revived[ent.id()];
            if(auto const* status = p.template get<BipedStatus>(ent.id()); status && status->dead)
                grace = revive_grace;
            else if(grace > 0)
                grace--;
            if(grace > 0)
                continue;
            /* Infection's infected take nothing up */
            if(p.template subsystem<GameState>().infected(info.player_idx))
                continue;
            if(info.riding.vehicle || !info.mode.physics || !biped_in_play(info, cam, net) ||
               equip.load_generation != files.load_generation)
                continue;
            /* Looked up once a body is equipped from this map */
            if(m_flag_generation != files.load_generation)
            {
                m_flag            = flag_weapon(files);
                m_ball            = flag_weapon(files, true);
                m_flag_generation = files.load_generation;
            }
            for(auto item : p.template select<Model, NetworkInfo>())
            {
                auto [model, item_net] = item.components();
                auto const* tag        = model.origin_object;
                /* The flag and the ball go by the game type's rules, not by
                 * walking over them */
                if(item_net.instance_id == 0 ||
                   SpawnObjectEvent::is_impostor(item_net.instance_id) || !tag || tag == m_flag || tag == m_ball ||
                   taken.contains(item.id()) || p.template get<PlayerInfo>(item.id()))
                    continue;
                /* A grenade of a kind carried, while there is room for it */
                bool const grenade = std::any_of(
                    equip.equipment.begin(), equip.equipment.end(), [tag](auto const& kind) {
                        return kind.tag == tag && kind.left < kind.most;
                    });
                bool const powerup = !grenade && wanted_powerup(p, ent.id(), info, *tag, files);
                /* Ammo for a carried weapon with room for it */
                bool const ammo =
                    !grenade && !powerup && tag->matches(blam::tag_class_t::eqip) &&
                    std::any_of(equip.weapons.begin(), equip.weapons.end(), [&](auto const& w) {
                        return ammo_pack_rounds(w, tag->tag_id, files.container.magic) > 0;
                    });
                if(!grenade && !powerup && !ammo && !tag->matches(blam::tag_class_t::weap))
                    continue;
                /* A dropped weapon about to go off is not to be had */
                if(model.litter && armed_drop(tag, files.container.magic))
                    continue;
                if(!within_pickup_reach(info, cam, model.position))
                    continue;
                auto const* same = equip.weapons[0].tag == tag   ? &equip.weapons[0]
                                   : equip.weapons[1].tag == tag ? &equip.weapons[1]
                                                                 : nullptr;
                /* The same battery weapon with more charge is a swap */
                bool const fresher = same && fresher_battery(*same, model.item_age, files.container.magic);
                if(fresher)
                    same = nullptr;
                bool const carried = grenade || powerup || ammo || same;
                /* A swap takes a held press, and only for the weapon on offer:
                 * a seat nearer the centre of the view wins the press */
                bool const swap = !carried && (equip.weapons[1].weapon || fresher);
                if(swap && (!held || info.offered.weapon != item.id()))
                    continue;
                if(swap)
                    spent_press = true;
                auto rounds = model.item_rounds.value_or(std::array<u16, 2>{});
                if(tag->matches(blam::tag_class_t::weap) && !model.item_rounds)
                    if(auto weapon = tag->template data<weapon_t>(files.container.magic);
                       weapon.has_value())
                        rounds = initial_rounds(weapon.value(), files.container.magic);
                bool emptied = true;
                if(same)
                {
                    /* Into the reserve as much as fits, its reserve given first */
                    i32 const room = reserve_room(*same, files.container.magic);
                    if(room <= 0 || rounds[0] + rounds[1] == 0)
                        continue;
                    u16 const from_reserve = static_cast<u16>(std::min<i32>(room, rounds[1]));
                    u16 const from_loaded =
                        static_cast<u16>(std::min<i32>(room - from_reserve, rounds[0]));
                    model.item_rounds = std::array<u16, 2>{
                        static_cast<u16>(rounds[0] - from_loaded),
                        static_cast<u16>(rounds[1] - from_reserve)};
                    emptied = *model.item_rounds == std::array<u16, 2>{};
                    rounds  = {from_loaded, from_reserve};
                }
                taken.insert(item.id());
                auto& game = p.template subsystem<GameEventBus>();
                if(emptied)
                {
                    DespawnObjectEvent gone{.net_id = item_net.instance_id};
                    GameEvent          despawn{.type = GameEvent::DespawnObject};
                    game.inject(despawn, &gone);
                }
                EquipWeaponEvent equip_ev{
                    .entity_id = ent.id(),
                    .weapon    = tag->tag_id,
                    .mode      = EquipWeaponEvent::pick_up,
                    .age       = model.item_age,
                    .rounds    = rounds,
                };
                GameEvent ev{.type = GameEvent::EquipWeapon};
                game.inject(ev, &equip_ev);
                break;
            }
        }
    }

    /* A powerup is taken unless it would do nothing or its kind is still
     * active: health at full health, an over shield while overcharged */
    static bool wanted_powerup(
        Proxy&                         p,
        u64                            player,
        PlayerInfo const&              info,
        blam::tag_t const&             tag,
        BlamFiles<halo_version> const& files)
    {
        if(!tag.matches(blam::tag_class_t::eqip))
            return false;
        auto eqip = tag.template data<blam::scn::equipment>(files.container.magic);
        return eqip.has_value() && wanted_powerup(p, player, info, eqip.value()[0].powerup_type);
    }

    static bool wanted_powerup(Proxy& p, u64 player, PlayerInfo const& info, blam::powerup_type_t type)
    {
        using powerup_t    = blam::powerup_type_t;
        auto const* status = p.template get<BipedStatus>(player);
        switch(type)
        {
        case powerup_t::health:
            return status && status->body < 1.f;
        case powerup_t::over_shield:
            return status && status->maximum_shield() > 0.f && status->shield <= 1.f;
        case powerup_t::double_speed:
            return info.powerups.speed <= 0.f;
        case powerup_t::active_camouflage:
            return info.powerups.camouflage <= 0.f;
        case powerup_t::full_spectrum_vision:
            return info.powerups.vision <= 0.f;
        default:
            return false;
        }
    }

    static BlamFiles<halo_version> const& files_of(Proxy& p)
    {
        return p.template subsystem<BlamFiles<halo_version>>();
    }

    /* The weapon of the vehicle seat a gunner sits in */
    weapon_id mounted_weapon(
        Proxy& p, PlayerInfo const& info, BlamFiles<halo_version> const& files)
    {
        using flags_t      = blam::scn::unit::seat_t::seat_flags_t;
        auto const* model  = p.template get<Model>(info.riding.vehicle);
        auto const& magic  = files.container.magic;
        if(auto const* seat = seat_in(model, info.riding.seat))
            return seat->gun;
        if(!model || !model->origin_object)
            return {};
        auto unit = model->origin_object->template data<blam::scn::unit>(magic);
        if(!unit.has_value())
            return {};
        auto seats   = unit.value()[0].seats.data(magic);
        auto weapons = unit.value()[0].weapons.data(magic);
        if(!seats.has_value() || !weapons.has_value() ||
           weapons.value().empty() || info.riding.seat < 0 ||
           static_cast<size_t>(info.riding.seat) >= seats.value().size() ||
           (seats.value()[info.riding.seat].flags & flags_t::gunner) ==
               flags_t::none)
            return {};
        return weapon_id::of(MapGameEvent::halo1, weapons.value()[0].weapon.tag_id);
    }

    /* A seat its loader read, as another game's do */
    static world::vehicle_seat_t const* seat_in(Model const* vehicle, i32 seat)
    {
        return vehicle && vehicle->seats && seat >= 0 && static_cast<size_t>(seat) < vehicle->seats->size()
                   ? &(*vehicle->seats)[static_cast<size_t>(seat)]
                   : nullptr;
    }

    /* Raises the shot, from the eye or a vehicle's gun; every peer fires it
     * from the event */
    void pull(
        Proxy&              p,
        u64                 player,
        PlayerInfo const&   info,
        PlayerCamera const& cam,
        weapon_id           weapon,
        blam::tag_t const*  h1_tag,
        bool                on_mount,
        bool                melee   = false,
        u16                 trigger = 0,
        f32                 error   = 0.f)
    {
        Matf3 const     to_world = glm::transpose(Matf3(cam.rotation));
        Vecf3 const     forward  = to_world * Vecf3{0.f, 0.f, -1.f};
        auto*           equip    = p.template get<BipedEquipment>(player);
        WeaponFireEvent shot{
            .weapon     = h1_tag ? h1_tag->as_ref() : blam::tagref_t{},
            .id         = weapon,
            .shooter    = player,
            .player_idx = info.player_idx,
            .seed       = static_cast<u32>(m_rng()),
            .trigger    = trigger,
            .melee      = melee,
            .zoomed     = equip && equip->zoom > 0,
            .error      = error,
            .position   = melee ? cam.camera.position
                                : cam.camera.position + forward * muzzle_distance,
            .direction  = forward,
        };
        GameEvent ev{.type = GameEvent::WeaponFire};
        if(equip && !melee && !on_mount)
            equip->shots++;
        /* What the reticle rests on: a unit there is what guided shots seek */
        Vecf3 target = cam.camera.position + forward * aim_reach;
        if(!melee)
        {
            Physics::Event   ray_ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from   = cam.camera.position,
                .to     = target,
                .ignore = info.riding.vehicle ? info.riding.vehicle : player};
            p.template subsystem<PhysicsBus>().process(ray_ev, &ray);
            if(ray.hit && ray.entity_id != player)
            {
                target = ray.point;
                if(ray.entity_id && is_unit(p, ray.entity_id))
                    shot.target = ray.entity_id;
            }
            if(!shot.target && h1_tag)
            {
                shot.target = autoaimed(
                    p, player, info, cam.camera.position, forward, *h1_tag, magnification(p, equip, *h1_tag));
                /* Bullet magnetism: a shot just off an enemy bends onto it */
                if(auto const onto = magnetized(p, info, shot.target, cam.camera.position, forward))
                {
                    target         = *onto;
                    shot.direction = glm::normalize(*onto - shot.position);
                }
            }
        }
        if(on_mount)
        {
            /* Every barrel fires at once, each at what the reticle rests
             * on, however the gun itself is posed */
            auto const* model = p.template get<Model>(info.riding.vehicle);
            auto const* seat  = seat_in(model, info.riding.seat);
            u32 const   barrels =
                seat ? std::max<u32>(static_cast<u32>(seat->barrels[shot.trigger % seat->barrels.size()].size()), 1u)
                : model && model->tag
                    ? std::max(marker_instances(*model->tag, gun_marker_of(*model->tag, shot.trigger, files_of(p).container.magic), files_of(p).container.magic), 1u)
                    : 1u;
            for(u32 i = 0; i < barrels; i++)
            {
                WeaponFireEvent barrel = shot;
                Vecf3           bore{};
                mount(p, barrel, info.riding.vehicle, i, seat, &bore);
                Vecf3 const to = target - barrel.position;
                /* A barrel set off the gun's own line keeps that offset */
                if(glm::dot(to, forward) > 0.f)
                {
                    Quatf const spread = glm::normalize(Quatf(
                        1.f + glm::dot(bore, barrel.direction), glm::cross(bore, barrel.direction)));
                    barrel.direction = spread * glm::normalize(to);
                }
                p.template subsystem<GameEventBus>().inject(ev, &barrel);
            }
            return;
        }
        p.template subsystem<GameEventBus>().inject(ev, &shot);
    }

    /* From the gun's marker as the vehicle stands, along its barrel; a gun
     * the gunner turns points where they look */
    /* `bore` gets the gun's own forward, before the marker's offset */
    void mount(
        Proxy&                       p,
        WeaponFireEvent&             shot,
        u64                          vehicle,
        u32                          instance,
        world::vehicle_seat_t const* seat,
        Vecf3*                       bore = nullptr)
    {
        auto const* model = p.template get<Model>(vehicle);
        if(!model)
            return;
        std::optional<bound_marker_t> marker;
        if(seat)
        {
            auto const& barrels = seat->barrels[shot.trigger % seat->barrels.size()];
            if(instance < barrels.size())
                marker = barrels[instance];
        } else if(model->tag)
            marker = bind_marker_node(
                *model->tag,
                gun_marker_of(*model->tag, shot.trigger, p.template subsystem<BlamFiles<halo_version>>().container.magic),
                p.template subsystem<BlamFiles<halo_version>>().container.magic,
                instance);
        if(!marker)
            return;
        Matf4       at   = model->placed();
        auto const* anim = p.template get<AnimationPlayback>(vehicle);
        auto const  node = static_cast<size_t>(marker->node);
        if(anim && marker->node >= 0 && node < anim->pose.size())
            at = at * anim->pose[node];
        if(bore)
            *bore = glm::normalize(Vecf3(at[0]));
        at                 = at * marker->transform;
        Vecf3 const barrel = Vecf3(at[0]);
        shot.vehicle       = vehicle;
        shot.position      = Vecf3(at[3]);
        if(glm::dot(barrel, barrel) > 1e-6f)
            shot.direction = glm::normalize(barrel);
        else if(bore)
            shot.direction = *bore;
    }

    /* Projectiles from the shot's origin, the firing effect at the muzzle */
    void fire(
        Proxy&                         p,
        WeaponFireEvent const&         shot,
        BlamFiles<halo_version> const& files)
    {
        auto&       game  = p.template subsystem<GameEventBus>();
        auto const& magic = files.container.magic;
        /* Another game's shot lands through its own tags */
        if(shot.id.valid() && shot.id.game != MapGameEvent::halo1)
        {
            if(!shot.windup && !shot.melee)
                world::with_map(p, shot.id.game, [&](auto const& map) {
                    if(shot.thrown)
                        launch(p, shot, map);
                    else
                        land(p, shot, map);
                });
            return;
        }
        if(shot.thrown)
            return thrown(p, shot, files);
        if(shot.windup)
            return;
        if(shot.melee)
            return struck(p, shot, files);

        blam::tag_index_view<halo_version> index(files.container);
        auto tag = index.find(shot.weapon.tag_id);
        if(tag == index.end() || !(*tag).matches(blam::tag_class_t::weap))
            return;
        auto weapon = (*tag).template data<weapon_t>(magic);
        if(!weapon.has_value())
            return;
        auto triggers = weapon.value()[0].triggers.data(magic);
        if(!triggers.has_value() || shot.trigger >= triggers.value().size())
            return;
        trigger_t const& trigger = triggers.value()[shot.trigger];

        std::minstd_rand rng(shot.seed);
        Vecf3 const      forward = shot.direction;
        if(auto projectile = index.find(trigger.projectile.tag_id);
           trigger.projectile.valid() && projectile != index.end())
        {
            auto const* proj =
                (*projectile).template data<blam::scn::projectile>(magic).value();
            /* Only the authority decides what bullets hit */
            bool const resolve = Projectile::hitscan(*proj) &&
                                 !p.template subsystem<NetworkState>().replica;
            i32 const count = std::max<i32>(trigger.projectiles_per_shot, 1);
            /* A scope steadies a trigger whose error is for unzoomed shots */
            bool const steady =
                shot.zoomed &&
                (trigger.flags & trigger_t::flags_t::use_error_when_unzoomed) != trigger_t::flags_t::none;
            f32 const error = steady ? 0.f
                                     : glm::mix(std::max(trigger.error_angle.x, trigger.minimum_error),
                                                std::max(trigger.error_angle.y, trigger.minimum_error),
                                                glm::clamp(shot.error, 0.f, 1.f));
            for(i32 i = 0; i < count; i++)
            {
                f32 const spread =
                    count > 1 ? std::max(error, trigger.distribution_angle * .5f) : error;
                Vecf3 const dir = cone(rng, forward, spread);
                if(resolve)
                    trace(p, shot, (*projectile).as_ref(), *proj, dir);
                SpawnObjectEvent spawn{
                    .object   = trigger.projectile,
                    .position = shot.position,
                    .rotation = glm::angleAxis(std::atan2(dir.y, dir.x), Vecf3{0, 0, 1}) *
                                glm::angleAxis(
                                    -std::asin(std::clamp(dir.z, -1.f, 1.f)),
                                    Vecf3{0, 1, 0}),
                    .local_only = true,
                    .owner      = shot.vehicle ? shot.vehicle : shot.shooter,
                    .shooter    = shot.shooter,
                    .power      = shot.power,
                    .target     = shot.target,
                    .gate       = shot.gate,
                };
                GameEvent ev{.type = GameEvent::SpawnObject};
                game.inject(ev, &spawn);
            }
        }

        /* Its own seat sees the first-person weapon fire, every other the one
         * in its hand; one of them makes the sound and light */
        u64 const first = shot.gate      ? 0
                          : shot.vehicle ? shot.vehicle
                                         : first_person(p, shot.shooter, true);
        u64 const third = shot.vehicle || shot.gate ? 0 : in_hand(p, shot.shooter, files);
        if(auto effects = trigger.firing_effects.data(magic);
           effects.has_value() && !effects.value().empty())
        {
            size_t pick = 0;
            if((trigger.flags & trigger_t::flags_t::random_firing_effects) !=
               trigger_t::flags_t::none)
                pick = std::uniform_int_distribution<size_t>(
                    0, effects.value().size() - 1)(rng);
            auto const& effect = effects.value()[pick].firing_effect;
            auto const play = [&](u64 parent, bool visuals_only) {
                SpawnEffectEvent spawn{
                    .effect        = effect,
                    .position      = shot.position,
                    .direction     = forward,
                    .parent        = parent,
                    .marker_parent = parent == first ? third : 0,
                    .visuals_only  = visuals_only,
                    .shooter       = shot.shooter,
                };
                GameEvent ev{.type = GameEvent::SpawnEffect};
                game.inject(ev, &spawn);
            };
            if(effect.valid())
            {
                if(first || !third)
                    play(first, false);
                if(third)
                    play(third, first != 0);
            }
        }

        /* The first-person hands and weapon kick together */
        for(auto ent : p.template select<Attachment, AnimationPlayback>())
        {
            if(shot.vehicle || shot.gate)
                break;
            if(ent.template get<Attachment>().parent != shot.shooter)
                continue;
            auto const& anim = ent.template get<AnimationPlayback>();
            i32 const   clip = fire_clip(anim, magic);
            if(clip < 0 || (fp_clip(anim, magic, fp_slot::fire_1) < 0 && playing(anim, clip)))
                continue;
            PlayModelAnimationEvent play{
                .entity    = ent.id(),
                .animation = clip,
                .fade      = 0.f,
            };
            GameEvent ev{.type = GameEvent::PlayModelAnimation};
            game.inject(ev, &play);
        }
    }

    /* Its seat sees the hands swing and every peer hears the blow land; the
     * authority finds what is in reach, a little either side of the aim,
     * and lands the weapon's melee jpt! */
    void struck(Proxy& p, WeaponFireEvent const& shot, BlamFiles<halo_version> const& files)
    {
        auto const& magic = files.container.magic;
        auto&       game  = p.template subsystem<GameEventBus>();
        for(auto ent : p.template select<Attachment, AnimationPlayback>())
        {
            if(ent.template get<Attachment>().parent != shot.shooter)
                continue;
            i32 const clip =
                fp_clip(ent.template get<AnimationPlayback>(), magic, fp_slot::melee);
            if(clip < 0)
                continue;
            PlayModelAnimationEvent play{.entity = ent.id(), .animation = clip, .fade = 0.f};
            GameEvent ev{.type = GameEvent::PlayModelAnimation};
            game.inject(ev, &play);
        }
        bool const replica = p.template subsystem<NetworkState>().replica;
        blam::tag_index_view<halo_version> index(files.container);
        auto tag = index.find(shot.weapon.tag_id);
        if(tag == index.end())
            return;
        /* A weapon's melee, or a unit's own (claws, the Flood's lunge) */
        blam::tagref_t melee{};
        if((*tag).matches(blam::tag_class_t::jpt))
            melee = shot.weapon;
        else if(auto weapon = (*tag).template data<weapon_t>(magic);
                (*tag).matches(blam::tag_class_t::weap) && weapon.has_value())
            melee = weapon.value()[0].player_melee_damage;
        if(!melee.valid())
            return;
        auto jpt = index.template data<blam::scn::damage_effect>(melee);
        /* A body in reach before a wall, else the wall */
        std::optional<std::pair<Physics::Raycast, Vecf3>> struck_at;
        /* Level and a little low, for the short: grunts and jackals */
        Vecf3 const side = glm::cross(shot.direction, Vecf3{0.f, 0.f, 1.f});
        Vecf3 const right =
            glm::dot(side, side) > 1e-6f ? glm::normalize(side) : Vecf3{0.f, 1.f, 0.f};
        /* A unit's blow reaches the target it swung at: a hunter stands
         * further off than a player's arm */
        f32 reach = melee_reach;
        if(shot.player_idx == ObjectHitEvent::no_player && shot.target)
            if(auto const* aim = p.template get<Model>(shot.target))
                reach = std::clamp(glm::distance(shot.position, aim->position) + .25f, melee_reach, unit_melee_reach);
        for(f32 const dip : {0.f, -melee_dip})
            for(f32 const turn : {0.f, melee_spread, -melee_spread})
        {
            Vecf3 const dir = glm::angleAxis(turn, Vecf3{0.f, 0.f, 1.f}) *
                              (glm::angleAxis(dip, right) * shot.direction);
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from   = shot.position,
                .to     = shot.position + dir * reach,
                .ignore = shot.shooter,
                .rewind = replica ? std::nullopt : shot.view_tick,
                .rewind_unit = shot.target,
                .unit_rewind = replica ? std::nullopt : shot.target_tick,
            };
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            if(ray.hit && (!struck_at || (ray.entity_id != 0 && struck_at->first.entity_id == 0)))
                struck_at = std::pair{ray, dir};
        }
        if(!struck_at)
            return;
        auto const& [ray, dir] = *struck_at;
        landed(p, jpt.has_value() ? jpt.value() : nullptr, ray, files);
        if(replica || ray.entity_id == 0)
            return;
        auto const* target = p.template get<PlayerInfo>(ray.entity_id);
        ObjectHitEvent hit{
            .damage         = melee,
            .target         = ray.entity_id,
            .shooter        = shot.shooter,
            .target_player  = target ? target->player_idx : ObjectHitEvent::no_player,
            .shooter_player = shot.player_idx,
            .point          = ray.point,
            .normal         = ray.normal,
            .direction      = dir,
            .part           = ray.part,
            .head           = ray.head,
            .hitscan        = true,
            .behind         = from_behind(p, ray.entity_id, dir),
        };
        GameEvent hit_ev{.type = GameEvent::ObjectHit};
        game.inject(hit_ev, &hit);
    }

    /* Each step in or out of a scope is heard from its body, local or not */
    /* What units dropped goes once it has lain a while, unless a player is
     * right by it */
    void tidy_litter(Proxy& p, f32 dt, blam::map_ptr const& magic)
    {
        std::set<u64> held;
        std::vector<Vecf3> players;
        for(auto ent : p.template select<BipedEquipment>())
            for(auto const& w : ent.template get<BipedEquipment>().weapons)
                if(w.held)
                    held.insert(w.held);
        for(auto ent : p.template select<PlayerInfo, Model>())
            if(ent.template get<PlayerInfo>().spawned)
                players.push_back(ent.template get<Model>().position);
        std::set<u64> lying;
        for(auto ent : p.template select<Model, NetworkInfo>())
        {
            auto const& [model, net] = ent.components();
            if(!model.litter || net.instance_id == 0 || held.contains(ent.id()))
                continue;
            lying.insert(ent.id());
            if(fuse(p, ent.id(), model, net, dt, magic))
                continue;
            if((m_litter[ent.id()] += dt) < litter_time)
                continue;
            if(std::any_of(players.begin(), players.end(), [&](Vecf3 const& at) {
                   return glm::distance(at, model.position) < litter_clear_distance;
               }))
                continue;
            GameEvent          ev{.type = GameEvent::DespawnObject};
            DespawnObjectEvent gone{.net_id = net.instance_id};
            p.template subsystem<GameEventBus>().inject(ev, &gone);
            lying.erase(ent.id());
        }
        std::erase_if(m_litter, [&](auto const& kv) { return !lying.contains(kv.first); });
        std::erase_if(m_fuses, [&](auto const& kv) { return !lying.contains(kv.first); });
    }

    /* A weapon that detonates when dropped (a grunt's fuel rod): it fizzes
     * for its detonation delay, then goes off and is gone. True while it
     * is one, so it isn't tidied away as litter */
    bool fuse(Proxy& p, u64 id, Model const& model, NetworkInfo const& net, f32 dt, blam::map_ptr const& magic)
    {
        auto const* weapon = model.litter ? armed_drop(model.origin_object, magic) : nullptr;
        if(!weapon)
            return false;
        auto& game = p.template subsystem<GameEventBus>();
        auto [it, lit] = m_fuses.try_emplace(id, 0.f);
        if(lit)
        {
            it->second = glm::mix(weapon->detonation_delay.x, weapon->detonation_delay.y, chance());
            if(weapon->detonating_effect.valid())
            {
                SpawnEffectEvent spawn{
                    .effect   = weapon->detonating_effect,
                    .position = model.position,
                    .parent   = id,
                };
                GameEvent ev{.type = GameEvent::SpawnEffect};
                game.inject(ev, &spawn);
            }
        }
        if((it->second -= dt) > 0.f)
            return true;
        if(weapon->detonated_effect.valid())
        {
            SpawnEffectEvent spawn{
                .effect   = weapon->detonated_effect,
                .position = model.position,
            };
            GameEvent ev{.type = GameEvent::SpawnEffect};
            game.inject(ev, &spawn);
        }
        GameEvent          ev{.type = GameEvent::DespawnObject};
        DespawnObjectEvent gone{.net_id = net.instance_id};
        game.inject(ev, &gone);
        m_fuses.erase(it);
        return true;
    }

    /* The weapon tag's data when it detonates once dropped */
    static blam::scn::weapon const* armed_drop(blam::tag_t const* tag, blam::map_ptr const& magic)
    {
        using weapon_flags_t = blam::scn::weapon::weapon_flags_t;
        if(!tag || !tag->matches(blam::tag_class_t::weap))
            return nullptr;
        auto weapon = tag->template data<blam::scn::weapon>(magic);
        if(!weapon.has_value() ||
           (weapon.value()[0].weapon_flags & weapon_flags_t::detonates_when_dropped) == weapon_flags_t::none)
            return nullptr;
        return &weapon.value()[0];
    }

    /* What each reticle rests on, by the shot's own reach and autoaim,
     * for the HUD to tint it */
    void mark_reticles(Proxy& p, BlamFiles<halo_version> const& files)
    {
        for(auto ent : p.template select<PlayerInfo, PlayerCamera, BipedEquipment>())
        {
            auto [info, cam, equip] = ent.components();
            equip.aimed             = 0;
            equip.aimed_unit        = 0;
            /* A gunner's is the vehicle's gun; a passenger aims its own */
            auto const*        held    = equip.held(files.load_generation);
            blam::tag_t const* weapon  = held ? held->tag : nullptr;
            if(auto const mounted = info.riding.vehicle ? mounted_weapon(p, info, files) : weapon_id{};
               mounted.game == MapGameEvent::halo1 && mounted.valid())
            {
                blam::tag_index_view<halo_version> index(files.container);
                if(auto const tag = index.find(blam::tag_index<>::of(mounted.tag)); tag != index.end())
                    weapon = &(*tag);
            }
            if((!weapon && !equip.drawn(files.load_generation)) || !info.mode.physics ||
               (cam.cinematic && !cam.cinematic->theater))
                continue;
            Matf3 const      to_world = glm::transpose(Matf3(cam.rotation));
            Vecf3 const      forward  = to_world * Vecf3{0.f, 0.f, -1.f};
            Physics::Event   ray_ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from   = cam.camera.position,
                .to     = cam.camera.position + forward * aim_reach,
                .ignore = info.riding.vehicle ? info.riding.vehicle : ent.id()};
            p.template subsystem<PhysicsBus>().process(ray_ev, &ray);
            u64 target = ray.hit && ray.entity_id && ray.entity_id != ent.id() && is_unit(p, ray.entity_id)
                             ? ray.entity_id
                             : 0;
            if(!target && weapon)
                target = autoaimed(p, ent.id(), info, cam.camera.position, forward, *weapon, magnification(p, &equip, *weapon));
            equip.aimed      = side_of(p, info, target);
            /* The dead take no side, and get no name under the reticle */
            equip.aimed_unit = equip.aimed ? target : 0;
        }
    }

    /* 1 for a unit that fights the player, -1 for one on its side */
    static libc_types::i8 side_of(Proxy& p, PlayerInfo const& me, u64 unit)
    {
        using team_t = AllegianceState::team_t;
        if(!unit)
            return 0;
        if(auto const* status = p.template get<BipedStatus>(unit); status && status->lies_dead())
            return 0;
        if(auto const* other = p.template get<PlayerInfo>(unit))
        {
            auto const& state = p.template subsystem<GameState>();
            if(state.kind != GameState::kind_t::multiplayer)
                return -1;
            auto const *a = state.player(me.player_idx), *b = state.player(other->player_idx);
            return state.teams && a && b && a->team >= 0 && a->team == b->team ? -1 : 1;
        }
        if(auto const* actor = p.template get<Actor>(unit); actor && actor->active())
            return p.template subsystem<AllegianceState>().hostile(static_cast<team_t>(actor->team), team_t::player)
                       ? 1
                       : -1;
        if(auto const* status = p.template get<BipedStatus>(unit); status && status->team)
            return p.template subsystem<AllegianceState>().hostile(static_cast<team_t>(*status->team), team_t::player)
                       ? 1
                       : -1;
        return 0;
    }

    /* A local player hears its own weapon in hand, wherever it is going */
    static bool at_ear(Proxy& p, u64 unit)
    {
        auto const* info = p.template get<PlayerInfo>(unit);
        return info && info->is_local_seat();
    }

    void zoom_sounds(Proxy& p, BlamFiles<halo_version> const& files)
    {
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        for(auto ent : p.template select<PlayerCamera, BipedEquipment>())
        {
            auto [cam, equip] = ent.components();
            auto const* held  = equip.held(files.load_generation);
            auto const  was   = std::exchange(
                m_zooms_heard[ent.id()], {held ? held->tag : nullptr, equip.zoom});
            if(!sounds || !held || was.first != held->tag || was.second == equip.zoom)
                continue;
            auto const& sound =
                equip.zoom > was.second ? held->weapon->zoom_in_sound : held->weapon->zoom_out_sound;
            if(!sound.valid())
                continue;
            SoundEvent     ev{.type = SoundEvent::play_sound};
            bool const     own = at_ear(p, ent.id());
            PlaySoundEvent play{
                .sound    = &static_cast<blam::tagref_t const&>(sound),
                .position = own ? PlaySoundEvent::in_hand : cam.camera.position,
                .relative = own,
            };
            sounds->inject(ev, &play);
        }
    }

    /* A blow is heard twice: the weapon's thump, and the globals' melee
     * sound for the material struck */
    void landed(
        Proxy& p, blam::scn::damage_effect const* jpt,
        Physics::Raycast const& ray, BlamFiles<halo_version> const& files)
    {
        auto const& magic = files.container.magic;
        if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
           sounds && jpt && jpt->sound.valid())
        {
            SoundEvent     sound_ev{.type = SoundEvent::play_sound};
            PlaySoundEvent play{
                .sound    = &static_cast<blam::tagref_t const&>(jpt->sound),
                .position = ray.point,
            };
            sounds->inject(sound_ev, &play);
        }
        blam::tag_index_view<halo_version> index(files.container);
        auto globals_tag = index.tag_of("globals\\globals");
        if(!globals_tag.has_value())
            return;
        auto globals = (*globals_tag)->template data<blam::globals::globals>(magic);
        if(!globals.has_value())
            return;
        auto materials = globals.value()->materials.data(magic);
        auto const material = static_cast<size_t>(struck_material(p, ray, files));
        auto*      sounds   = p.template service<comp_app::EventBus<SoundEvent>>();
        if(!sounds || !materials.has_value() || material >= materials.value().size() ||
           !materials.value()[material].melee_hit_sound.valid())
            return;
        SoundEvent     sound_ev{.type = SoundEvent::play_sound};
        PlaySoundEvent play{
            .sound    = &static_cast<blam::tagref_t const&>(materials.value()[material].melee_hit_sound),
            .position = ray.point,
        };
        sounds->inject(sound_ev, &play);
    }

    /* Struck along where it faces, i.e. in the back */
    bool from_behind(Proxy& p, u64 target, Vecf3 const& direction)
    {
        Vecf3 facing{};
        if(auto const* cam = p.template get<PlayerCamera>(target))
            facing = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
        else if(auto const* model = p.template get<Model>(target))
            facing = model->rotation * Vecf3{1.f, 0.f, 0.f};
        Vecf2 const a{facing}, b{direction};
        if(glm::length(a) < 1e-3f || glm::length(b) < 1e-3f)
            return false;
        return glm::dot(glm::normalize(a), glm::normalize(b)) > behind_cos;
    }

    /* A bullet's flight as one ray, against bipeds as the shooter saw them */
    void trace(
        Proxy&                       p,
        WeaponFireEvent const&       shot,
        blam::tagref_t const&        projectile,
        blam::scn::projectile const& proj,
        Vecf3 const&                 direction)
    {
        Vecf3 const end  = shot.position + direction * Projectile::reach(proj);
        Vecf3       from = shot.position;
        u64         past = shot.vehicle ? shot.vehicle : shot.shooter;
        /* Through every body whose material the round overpenetrates */
        for(u32 pierced = 0; pierced < max_pierced; pierced++)
        {
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from        = from,
                .to          = end,
                .ignore      = past,
                .rewind      = shot.view_tick,
                .rewind_unit = shot.target,
                .unit_rewind = shot.target_tick,
                .through_corpses = true,
            };
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            for(auto const& corpse : ray.corpses)
            {
                Physics::Raycast at = ray;
                at.entity_id = corpse.entity_id;
                at.point     = corpse.point;
                at.normal    = corpse.normal;
                at.part      = corpse.part;
                at.head      = corpse.head;
                strike(p, shot, projectile, proj, direction, at);
            }
            if(!ray.hit || ray.entity_id == 0)
                return;
            strike(p, shot, projectile, proj, direction, ray);
            if(!overpenetrates(p, proj, ray))
                return;
            past = ray.entity_id;
            from = ray.point + direction * pierce_step;
        }
    }

    bool overpenetrates(Proxy& p, blam::scn::projectile const& proj, Physics::Raycast const& ray)
    {
        auto const& files     = p.template subsystem<BlamFiles<halo_version>>();
        auto        responses = proj.material_responses.data(files.container.magic);
        auto const  material  = static_cast<size_t>(struck_material(p, ray, files));
        return responses.has_value() && material < responses.value().size() &&
               responses.value()[material].default_response ==
                   blam::scn::projectile::response_t::overpenetrate;
    }

    void strike(
        Proxy&                       p,
        WeaponFireEvent const&       shot,
        blam::tagref_t const&        projectile,
        blam::scn::projectile const& proj,
        Vecf3 const&                 direction,
        Physics::Raycast const&      ray)
    {
        auto const*    target = p.template get<PlayerInfo>(ray.entity_id);
        ObjectHitEvent hit{
            .projectile     = projectile,
            .damage         = proj.impact_damage,
            .target         = ray.entity_id,
            .shooter        = shot.shooter,
            .power          = shot.power,
            .target_player  = target ? target->player_idx : ObjectHitEvent::no_player,
            .shooter_player = shot.player_idx,
            .point          = ray.point,
            .normal         = ray.normal,
            .direction      = direction,
            .part           = ray.part,
            .head           = ray.head,
            .hitscan        = true,
        };
        GameEvent hit_ev{.type = GameEvent::ObjectHit};
        p.template subsystem<GameEventBus>().inject(hit_ev, &hit);
    }

    /* Another game's hitscan shot: each projectile along the barrel's
     * spread to what it strikes, which it pushes by the damage effect */
    template<typename Map>
    void land(Proxy& p, WeaponFireEvent const& shot, Map const& map)
    {
        if constexpr(world::game_of<Map>::game != MapGameEvent::halo1)
        {
            auto const weapon = world::lookup<typename world::game_of<Map>::weapon>(map, shot.id);
            if(!weapon)
                return;
            auto const modes = firing_modes(*weapon, map);
            if(shot.trigger >= modes.size())
                return;
            auto const&      mode  = modes[shot.trigger];
            bool const own = at_ear(p, shot.shooter);
            auto const* proj = projectile_of(mode, map);
            landing::play_sounds(p, map, firing_sounds(mode, map), shot.position, own);
            if(!proj)
                return;
            i32 const        count = std::max<i32>(projectiles_per_shot(mode), 1);
            f32 const        error = error_angle(mode, shot.error);
            f32 const        push  = impact_acceleration(mode, map);
            f32 const        speed = projectile_speed(*proj, map);
            std::minstd_rand rng(shot.seed);
            bool             heard = false;
            for(i32 i = 0; i < count; i++)
            {
                f32 const spread = count > 1 ? std::max(error, distribution_angle(mode) * .5f) : error;
                Vecf3 const      dir = cone(rng, shot.direction, spread);
                Physics::Event   ev{Physics::Event::Raycast};
                Physics::Raycast ray{
                    .from   = shot.position,
                    .to     = shot.position + dir * aim_reach,
                    .ignore = shot.vehicle ? shot.vehicle : shot.shooter,
                };
                p.template subsystem<PhysicsBus>().process(ev, &ray);
                /* What rides on the projectile flies to where it lands */
                Vecf3 const end = ray.hit ? ray.point : ray.to;
                for(auto const* effect : projectile_effects(*proj, map))
                {
                    GameEvent             fly_ev{.type = GameEvent::ProjectileFlight};
                    ProjectileFlightEvent fly{
                        .effect = {world::game_of<Map>::game, effect->tag_id.value()},
                        .from   = shot.position,
                        .to        = end,
                        .speed     = speed,
                        .from_view = !shot.vehicle && at_ear(p, shot.shooter),
                    };
                    p.template subsystem<GameEventBus>().inject(fly_ev, &fly);
                }
                if(!ray.hit)
                    continue;
                cDebug("Shot {} from {} lands at {} on {}, material {}, spread {}", shot.id.tag, shot.position, ray.point, ray.entity_id,
                       static_cast<i16>(ray.material_type), spread);
                /* The level, whichever game's body holds it, sounds by its
                 * material, once a shot however many pellets land */
                bool const level = ray.entity_id == 0 || !p.template get<Model>(ray.entity_id);
                if(level && std::exchange(heard, true))
                    continue;
                f32 const after = speed > 0.f ? glm::distance(shot.position, ray.point) / speed : 0.f;
                m_landings.push_back({after, [this, &map, proj, ray, dir, shot, push, level](Proxy& p) {
                    strike(p, map, *proj, ray, dir, shot, push, level);
                }});
            }
        }
    }

    /* A shot arriving: the level sounds and shows its impact, an object is
     * hit and pushed */
    template<typename Map, typename Shot>
    void strike(
        Proxy&                  p,
        Map const&              map,
        Shot const&             proj,
        Physics::Raycast const& ray,
        Vecf3 const&            dir,
        WeaponFireEvent const&  shot,
        f32                     push,
        bool                    level)
    {
        /* Explosives hurt what is near, wherever they land */
        landing::explode(
            p, map, proj, ray.point, shot.shooter, static_cast<f32>(std::minstd_rand(shot.seed)() % 1024) / 1023.f);
        if(level)
        {
            landing::land_on(p, map, proj, static_cast<i16>(ray.material_type), ray.point, ray.normal, dir);
            return;
        }
        if(!p.template get<Model>(ray.entity_id))
            return;
        auto const*    target = p.template get<PlayerInfo>(ray.entity_id);
        auto const     damage = shot_damage(proj, map);
        /* Within the damage's range, the same for every peer that lands it */
        f32 const      roll   = static_cast<f32>(std::minstd_rand(shot.seed ^ static_cast<u32>(ray.entity_id))() % 1024) / 1023.f;
        ObjectHitEvent hit{
            .amount         = glm::mix(damage.damage.x, damage.damage.y, roll),
            .kind           = damage.kind,
            .target         = ray.entity_id,
            .shooter        = shot.shooter,
            .target_player  = target ? target->player_idx : ObjectHitEvent::no_player,
            .shooter_player = shot.player_idx,
            .point          = ray.point,
            .normal         = ray.normal,
            .direction      = dir,
            .part           = ray.part,
            .head           = ray.head,
            .hitscan        = true,
        };
        GameEvent hit_ev{.type = GameEvent::ObjectHit};
        p.template subsystem<GameEventBus>().inject(hit_ev, &hit);
        if(push == 0.f)
            return;
        Physics::Event blast_ev{Physics::Event::Blast};
        Physics::Blast blast{
            .position  = ray.point,
            .speed     = push,
            .target    = ray.entity_id,
            .direction = dir,
        };
        p.template subsystem<PhysicsBus>().inject(blast_ev, &blast);
    }

    /* Shots in flight land as their time comes */
    void advance_landings(Proxy& p, f32 dt)
    {
        std::vector<std::function<void(Proxy&)>> due;
        for(auto& landing : m_landings)
            if((landing.first -= dt) <= 0.f)
                due.push_back(std::move(landing.second));
        std::erase_if(m_landings, [](auto const& landing) { return landing.first <= 0.f; });
        for(auto& land_now : due)
            land_now(p);
    }

    using fp_slot = blam::antr::first_person_weapon;

    /* How long a weapon's first-person reload clip plays, at 30 frames a
     * second; 0 without one */
    f32 fp_reload_seconds(Proxy& p, blam::scn::weapon const& gun, bool empty)
    {
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const& magic = files.container.magic;
        blam::tag_index_view<halo_version> index(files.container);
        auto tag = index.find(gun.first_person_animations.tag_id);
        if(!gun.first_person_animations.valid() || tag == index.end())
            return 0.f;
        auto graph = (*tag).template data<blam::antr::header>(magic);
        if(!graph.has_value())
            return 0.f;
        auto fp = graph.value()[0].first_person_weapons.data(magic);
        auto anims = graph.value()[0].animations.data(magic);
        if(!fp.has_value() || fp.value().empty() || !anims.has_value())
            return 0.f;
        auto slots = fp.value()[0].animations.data(magic);
        size_t const slot = empty ? fp_slot::reload_empty : fp_slot::reload_full;
        if(!slots.has_value() || slots.value().size() <= slot)
            return 0.f;
        i32 const clip = slots.value()[slot].animation;
        if(clip < 0 || static_cast<size_t>(clip) >= anims.value().size())
            return 0.f;
        return std::max<f32>(anims.value()[static_cast<size_t>(clip)].frame_count, 0.f) / 30.f;
    }

    static i32 fp_clip(AnimationPlayback const& anim, blam::map_ptr const& magic, size_t slot)
    {
        if(!anim.graph)
            return -1;
        auto fp = anim.graph->first_person_weapons.data(magic);
        if(!fp.has_value() || fp.value().empty())
            return -1;
        auto slots = fp.value()[0].animations.data(magic);
        if(!slots.has_value() || slots.value().size() <= slot)
            return -1;
        return slots.value()[slot].animation;
    }

    /* Its fire-1 slot, or the clip the assault rifle leaves out of its slots */
    static i32 fire_clip(AnimationPlayback const& anim, blam::map_ptr const& magic)
    {
        if(i32 const clip = fp_clip(anim, magic, fp_slot::fire_1); clip >= 0 || !anim.graph)
            return clip;
        auto anims = anim.graph->animations.data(magic);
        if(!anims.has_value())
            return -1;
        for(i32 i = 0; i < static_cast<i32>(anims.value().size()); i++)
            if(anims.value()[i].name.str() == "first-person firing")
                return i;
        return -1;
    }

    /* A base clip still playing, left to run on through a burst */
    static bool playing(AnimationPlayback const& anim, i32 clip)
    {
        for(u32 i = AnimationPlayback::base_slot; i < AnimationPlayback::base_slot + AnimationPlayback::base_slots; i++)
            if(auto const& layer = anim.layers[i]; layer.graph == anim.graph &&
               layer.animation == static_cast<u32>(clip) && !layer.finished && layer.target > 0.f)
                return true;
        return false;
    }

    /* The player's first-person weapon model, or its hands */
    u64 first_person(Proxy& p, u64 player, bool weapon)
    {
        for(auto ent : p.template select<Attachment, Model>())
        {
            if(ent.template get<Attachment>().parent != player)
                continue;
            if(weapon == (ent.template get<Model>().origin_object != nullptr))
                return ent.id();
        }
        return 0;
    }

    /* A mounted gun loads no rounds, but one whose magazine chambers each
     * round (the tank's shell, the banshee's fuel rod) waits that long */
    static f32 chamber_time(
        weapon_t const& weapon, trigger_t const& trigger, blam::map_container<halo_version> const& map)
    {
        using flags_t        = weapon_t::magazine_t::flags_t;
        auto const* magazine = magazine_of(weapon, trigger, map);
        return magazine && (magazine->flags & flags_t::every_round_must_be_chambered) != flags_t::none
                   ? magazine->chamber_time
                   : 0.f;
    }

    /* Heat bleeds off; a vented weapon fires again once cool enough */
    template<typename Weapon>
    static void cool(BipedEquipment::weapon_t& gun, Weapon const& tag, f32 dt)
    {
        gun.heat = std::max(gun.heat - heat_loss_rate(tag) * dt, 0.f);
        if(gun.overheated && gun.heat <= heat_recovery_threshold(tag))
            gun.overheated = false;
    }

    /* Venting, or a battery run flat where that stops it */
    template<typename Weapon>
    static bool spent(BipedEquipment::weapon_t const& gun, Weapon const& tag)
    {
        return gun.overheated || (stops_at_maximum_age(tag) && gun.age >= 1.f);
    }

    f32 chance()
    {
        return std::uniform_real_distribution<f32>(0.f, 1.f)(m_rng);
    }

    /* An effect off the weapon in hand, following the first-person one */
    void hand_effect(Proxy& p, u64 player, blam::tagref_t const& effect)
    {
        if(!effect.valid())
            return;
        auto const* cam = p.template get<PlayerCamera>(player);
        SpawnEffectEvent spawn{
            .effect    = effect,
            .position  = cam ? cam->camera.position : Vecf3{},
            .direction = cam ? glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f}
                             : Vecf3{1.f, 0.f, 0.f},
            .parent    = first_person(p, player, true),
        };
        GameEvent ev{.type = GameEvent::SpawnEffect};
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
    }

    /* The weapon blows up in hand: its detonation effect, then it vents */
    void detonate(
        Proxy& p, u64 player, BipedEquipment::weapon_t& gun, weapon_t const& tag)
    {
        gun.heat       = std::max(gun.heat, tag.overheated_threshold);
        gun.overheated = true;
        hand_effect(p, player, tag.overheat_detonation);
    }

    /* A shot warms the weapon and drains its battery; too hot, it vents, or
     * past its detonation threshold it may blow instead */
    template<typename Weapon, typename Mode>
    void heat_up(
        Proxy& p, u64 player, BipedEquipment::weapon_t& gun, Weapon const& tag,
        Mode const& pulled)
    {
        gun.heat += heat_per_round(pulled);
        gun.age = std::min(gun.age + age_per_round(pulled), 1.f);
        if(overheated_threshold(tag) <= 0.f || gun.heat < overheated_threshold(tag) ||
           gun.overheated)
            return;
        if constexpr(!std::is_same_v<Weapon, weapon_t>)
        {
            gun.overheated = true;
            return;
        } else
            vent(p, player, gun, tag);
    }

    void vent(Proxy& p, u64 player, BipedEquipment::weapon_t& gun, weapon_t const& tag)
    {
        bool const detonates = tag.heat_detonation_threshold > 0.f &&
                               gun.heat >= tag.heat_detonation_threshold &&
                               chance() < tag.heat_detonation_fraction &&
                               tag.overheat_detonation.valid();
        if(detonates)
            detonate(p, player, gun, tag);
        else
        {
            gun.overheated = true;
            hand_effect(p, player, tag.overheated);
        }
    }

    /* The pull fizzles: the trigger's misfire effect, and its damage to
     * whoever holds it */
    void misfire(Proxy& p, u64 player, trigger_t const& pulled)
    {
        auto effects = pulled.firing_effects.data(
            p.template subsystem<BlamFiles<halo_version>>().container.magic);
        if(!effects.has_value() || effects.value().empty())
            return;
        auto const& effect = effects.value()[0];
        hand_effect(p, player, effect.misfire_effect);
        if(!effect.misfire_damage.valid())
            return;
        auto const* cam = p.template get<PlayerCamera>(player);
        AreaDamageEvent area{
            .damage   = effect.misfire_damage,
            .position = cam ? cam->camera.position : Vecf3{},
            .shooter  = player,
        };
        GameEvent ev{.type = GameEvent::AreaDamage};
        p.template subsystem<GameEventBus>().inject(ev, &area);
    }

    void dry_pull(Proxy& p, u64 player, trigger_t const& trigger)
    {
        auto effects = trigger.firing_effects.data(
            p.template subsystem<BlamFiles<halo_version>>().container.magic);
        if(effects.has_value() && !effects.value().empty())
            hand_effect(p, player, effects.value()[0].empty_effect);
    }

    /* Loaded a few rounds a reload (a shotgun's shells), not a magazine */
    template<typename Magazine>
    static bool by_rounds(Magazine const& magazine)
    {
        return rounds_reloaded(magazine) > 0 && rounds_reloaded(magazine) < rounds_loaded_maximum(magazine);
    }

    /* One reload's worth from what is carried */
    template<typename Magazine>
    static void refill(BipedEquipment::weapon_t& ammo, Magazine const& magazine)
    {
        i32 const room = std::max<i32>(rounds_loaded_maximum(magazine) - ammo.rounds_loaded, 0);
        i32 const per  = by_rounds(magazine) ? rounds_reloaded(magazine) : room;
        u16 const taken = static_cast<u16>(std::min({room, per, static_cast<i32>(ammo.rounds_total)}));
        ammo.rounds_loaded += taken;
        ammo.rounds_total -= taken;
    }

    /* ---- Grenades ---- */

    struct throw_t
    {
        f32 windup{-1.f}; /* seconds to the release, negative when not throwing */
        f32 recover{0.f}; /* seconds until the hand is free again */
        f32 queued{0.f};  /* a press waiting for the hand, seconds left */
        GameTag<blam::tag_class_t::proj> projectile{};
    };

    blam::grenade_kind_t const* grenade_of(BipedEquipment::equipment_t const& kind) const
    {
        auto const it = std::ranges::find(m_grenades, kind.id.tag, &blam::grenade_kind_t::equipment);
        return it != m_grenades.end() ? &*it : nullptr;
    }

    /* Switches type, starts a throw and lets go at the animation's key
     * frame; true while the hand is busy */
    template<typename Map>
    bool grenade(
        Proxy&                         p,
        u64                            player,
        PlayerInfo const&              info,
        PlayerCamera const&            cam,
        BipedEquipment&                equip,
        Map const&                     map,
        std::vector<TickEvent> const&  ticks,
        bool                           toss,
        bool                           cycle)
    {
        auto& state = m_throws[player];
        auto& kinds = equip.equipment;
        /* Once the map's globals can be read */
        if(m_grenades.empty())
            m_grenades = grenade_kinds(map);
        /* Out of the chosen type, the next one carried is chosen */
        bool const empty = equip.grenade >= kinds.size() || kinds[equip.grenade].left == 0;
        if((cycle || empty) && !kinds.empty() && state.windup < 0.f)
            /* The next type there are any of */
            for(size_t i = 1; i <= kinds.size(); i++)
                if(kinds[(equip.grenade + i) % kinds.size()].left > 0)
                {
                    equip.grenade = static_cast<u16>((equip.grenade + i) % kinds.size());
                    break;
                }
        /* A press held over a busy hand throws once it is free; a reload
         * is cut short for it */
        if(toss)
            state.queued = press_buffer;
        if(state.queued > 0.f && equip.reloading && equip.grenade < kinds.size() &&
           kinds[equip.grenade].left > 0)
        {
            m_states[player].reloading = 0.f;
            equip.reloading            = false;
        }
        if(state.queued > 0.f && state.windup < 0.f && state.recover <= 0.f && !equip.reloading &&
           equip.grenade < kinds.size() && kinds[equip.grenade].left > 0)
            if(auto const* type = grenade_of(kinds[equip.grenade]))
            {
                state.queued = 0.f;
                if(!p.template subsystem<GameState>().infinite_grenades)
                    kinds[equip.grenade].left--;
                state.projectile = {world::game_of<Map>::game, type->projectile};
                state.windup     = release_time(p, player);
                state.recover    = state.windup + throw_recovery;
                equip.throwing   = true;
            }
        for(auto const& tick : ticks)
        {
            state.queued  = std::max(state.queued - tick.seconds, 0.f);
            state.recover = std::max(state.recover - tick.seconds, 0.f);
            if(state.windup < 0.f || (state.windup -= tick.seconds) > 0.f)
                continue;
            state.windup = -1.f;
            if(state.projectile.valid())
                toss_grenade(p, player, info, cam, map, state.projectile);
        }
        equip.throwing = state.windup >= 0.f || state.recover > 0.f;
        return equip.throwing;
    }

    /* A grenade leaving the hand, at the thrower's grenade velocity */
    void thrown(Proxy& p, WeaponFireEvent const& shot, BlamFiles<halo_version> const& files)
    {
        auto&       game  = p.template subsystem<GameEventBus>();
        auto const* equip = p.template get<BipedEquipment>(shot.shooter);
        f32 const   speed = equip && equip->biped && equip->biped->grenade_velocity > 0.f
                                ? equip->biped->grenade_velocity
                                : default_throw_speed;
        Vecf3 const dir   = shot.direction;
        SpawnObjectEvent spawn{
            .object   = shot.weapon,
            .position = shot.position,
            .rotation = glm::angleAxis(std::atan2(dir.y, dir.x), Vecf3{0, 0, 1}) *
                        glm::angleAxis(-std::asin(std::clamp(dir.z, -1.f, 1.f)), Vecf3{0, 1, 0}),
            .local_only = true,
            .owner      = shot.shooter,
            .shooter    = shot.shooter,
            .velocity   = dir * speed,
        };
        GameEvent ev{.type = GameEvent::SpawnObject};
        game.inject(ev, &spawn);

        blam::tag_index_view<halo_version> index(files.container);
        for(auto const& grenade : grenade_kinds(files.container))
        {
            auto effect_tag = index.find(blam::tag_index<>::of(grenade.throwing_effect));
            if(grenade.projectile == shot.weapon.tag_id.value() && effect_tag != index.end())
            {
                u64 const first = first_person(p, shot.shooter, false);
                u64 const third = in_hand(p, shot.shooter, files);
                auto const play = [&](u64 parent, bool visuals_only) {
                    SpawnEffectEvent effect{
                        .effect       = (*effect_tag).as_ref(),
                        .position     = shot.position,
                        .direction    = dir,
                        .parent       = parent,
                        .visuals_only = visuals_only,
                    };
                    GameEvent fx{.type = GameEvent::SpawnEffect};
                    game.inject(fx, &effect);
                };
                if(first || !third)
                    play(first, false);
                if(third)
                    play(third, first != 0);
                break;
            }
        }
    }

    /* Another game's grenade leaving the hand; its loader makes it */
    template<typename Map>
    void launch(Proxy& p, WeaponFireEvent const& shot, Map const& map)
    {
        if constexpr(world::game_of<Map>::game != MapGameEvent::halo1)
        {
            auto const* info  = p.template get<PlayerInfo>(shot.shooter);
            f32 const   speed = info && info->biped.throw_speed > 0.f ? info->biped.throw_speed : default_throw_speed;
            p.template subsystem<world::GameItems>().launches.push_back({
                .projectile = {shot.id.game, shot.id.tag},
                .at         = shot.position,
                .velocity   = shot.direction * speed,
                .shooter    = shot.shooter,
            });
            for(auto const& grenade : grenades_of(map))
                if(grenade.projectile.tag_id.value() == shot.id.tag && grenade.throwing_effect.valid())
                    landing::play_effect(
                        p, map, grenade.throwing_effect, shot.position, shot.direction, shot.direction, at_ear(p, shot.shooter));
        }
    }

    /* When the first-person hands' throw lets go */
    f32 release_time(Proxy& p, u64 player)
    {
        using fp_slot     = blam::antr::first_person_weapon;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        for(auto ent : p.template select<Attachment, AnimationPlayback>())
        {
            auto const& anim = ent.template get<AnimationPlayback>();
            if(ent.template get<Attachment>().parent != player || !anim.graph)
                continue;
            auto fp    = anim.graph->first_person_weapons.data(magic);
            auto clips = anim.graph->animations.data(magic);
            if(!fp.has_value() || fp.value().empty() || !clips.has_value())
                continue;
            auto slots = fp.value()[0].animations.data(magic);
            if(!slots.has_value() || slots.value().size() <= fp_slot::throw_grenade)
                continue;
            i32 const clip = slots.value()[fp_slot::throw_grenade].animation;
            if(clip >= 0 && static_cast<size_t>(clip) < clips.value().size() &&
               clips.value()[clip].key_frame > 0)
                return clips.value()[clip].key_frame / animation_rate;
        }
        return default_release;
    }

    /* Out of the eye along the view, every peer flying its own */
    template<typename Map>
    void toss_grenade(
        Proxy&                p,
        u64                   player,
        PlayerInfo const&     info,
        PlayerCamera const&   cam,
        Map const&            map,
        GameTag<blam::tag_class_t::proj> const& projectile)
    {
        Vecf3 const forward =
            glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
        WeaponFireEvent shot{
            .shooter    = player,
            .player_idx = info.player_idx,
            .seed       = static_cast<u32>(m_rng()),
            .thrown     = true,
            .position   = cam.camera.position + forward * muzzle_distance,
            .direction  = forward,
        };
        if constexpr(world::game_of<Map>::game == MapGameEvent::halo1)
        {
            blam::tag_index_view<halo_version> index(map);
            auto tag = index.find(blam::tag_index<>::of(projectile.tag));
            if(tag == index.end())
                return;
            shot.weapon = (*tag).as_ref();
        } else
            shot.id = {projectile.game, projectile.tag};
        GameEvent ev{.type = GameEvent::WeaponFire};
        p.template subsystem<GameEventBus>().inject(ev, &shot);
    }

    /* The living unit nearest the reticle within the weapon's autoaim
     * cone and range, and in sight */
    u64 autoaimed(
        Proxy&             p,
        u64                player,
        PlayerInfo const&  info,
        Vecf3 const&       eye,
        Vecf3 const&       forward,
        blam::tag_t const& weapon,
        f32                zoom = 1.f)
    {
        using flags_t = weapon_t::weapon_flags_t;
        auto data     = weapon.template data<weapon_t>(files_of(p).container.magic);
        if(!data.has_value())
            return 0;
        /* The cone is on screen, so a scope narrows it as it magnifies */
        f32 const angle = data.value()[0].autoaim_angle / std::max(zoom, 1.f);
        f32 const range = data.value()[0].autoaim_range;
        if(angle <= 0.f || range <= 0.f ||
           ((data.value()[0].weapon_flags & flags_t::aim_assists_only_when_zoomed) != flags_t::none && zoom <= 1.f))
            return 0;
        u64 best      = 0;
        f32 best_miss = 0.f;
        for(auto unit : p.template select<Model, BipedStatus>())
        {
            u64 const id = unit.id();
            if(id == player || id == info.riding.vehicle ||
               unit.template get<BipedStatus>().lies_dead() || side_of(p, info, id) < 0)
                continue;
            auto const* other = p.template get<PlayerInfo>(id);
            auto const* cam   = p.template get<PlayerCamera>(id);
            if(other && cam && seat_unused(*other, *cam))
                continue;
            /* Off its body's axis, widened by its autoaim width */
            f32         width = 0.f;
            auto const  onto  = body_point(p, unit.template get<Model>(), eye, forward, &width);
            if(!onto)
                continue;
            Vecf3 const to = *onto - eye;
            f32 const   d  = glm::length(to);
            if(d < 1e-3f || d > range)
                continue;
            f32 const off  = std::acos(std::clamp(glm::dot(to / d, forward), -1.f, 1.f));
            f32 const miss = off - (angle + std::atan(width / d));
            if(miss > 0.f || (best && miss >= best_miss))
                continue;
            Physics::Event   ray_ev{Physics::Event::Raycast};
            Physics::Raycast ray{.from = eye, .to = *onto, .ignore = player};
            p.template subsystem<PhysicsBus>().process(ray_ev, &ray);
            if(ray.hit && ray.entity_id != id)
                continue;
            best      = id;
            best_miss = miss;
        }
        return best;
    }

    /* The scope's magnification, 1 unzoomed; as the camera's */
    static f32 magnification(Proxy& p, BipedEquipment const* equip, blam::tag_t const& weapon)
    {
        auto data = weapon.template data<weapon_t>(files_of(p).container.magic);
        if(!equip || equip->zoom == 0 || !data.has_value() || data.value()[0].zoom_levels <= 0)
            return 1.f;
        i32 const   levels = data.value()[0].zoom_levels;
        Vecf2 const range  = data.value()[0].zoom_magnification_range;
        return std::max(
            levels > 1 ? glm::mix(range.x, range.y, (equip->zoom - 1.f) / (levels - 1.f)) : range.x, 1.f);
    }

    /* Where a shot bends to on a unit not on the shooter's side */
    std::optional<Vecf3> magnetized(Proxy& p, PlayerInfo const& info, u64 target, Vecf3 const& eye, Vecf3 const& forward)
    {
        auto const* model = p.template get<Model>(target);
        if(!model || side_of(p, info, target) < 0)
            return std::nullopt;
        return body_point(p, *model, eye, forward);
    }

    /* The point of a unit's body axis nearest the reticle's line; `width`
     * gets its biped's autoaim width */
    std::optional<Vecf3> body_point(
        Proxy& p, Model const& unit, Vecf3 const& eye, Vecf3 const& forward, f32* width = nullptr)
    {
        Model const* model  = &unit;
        f32          height = 2.f * autoaim_height, middle = autoaim_height;
        if(model->origin_object && model->origin_object->matches(blam::tag_class_t::bipd))
            if(auto biped = model->origin_object->template data<blam::scn::biped>(files_of(p).container.magic);
               biped.has_value())
            {
                /* A sphere's is its centre */
                height = biped.value()[0].standing_collision_height;
                middle = biped.value()[0].middle();
                if(width)
                    *width = biped.value()[0].autoaim_width;
            }
        /* Feet to the top of the head, the axis crouched or not */
        Vecf3 const low  = model->position + Vecf3{0.f, 0.f, middle - height * .4f};
        Vecf3 const axis = Vecf3{0.f, 0.f, height * .8f};
        /* Nearest points of the line and the axis */
        Vecf3 const w = eye - low;
        f32 const   b = glm::dot(forward, axis), c = glm::dot(axis, axis);
        f32 const   d = glm::dot(forward, w), e = glm::dot(axis, w);
        f32 const   den = c - b * b;
        f32 const   t = std::clamp(den > 1e-6f ? (e - b * d) / den : 0.f, 0.f, 1.f);
        Vecf3 const onto = low + axis * t;
        if(glm::dot(onto - eye, forward) <= 0.f)
            return std::nullopt;
        return onto;
    }

    static bool is_unit(Proxy& p, u64 id)
    {
        if(p.template get<PlayerInfo>(id))
            return true;
        auto const* physics = p.template get<ObjectPhysics>(id);
        return physics && (physics->upright || physics->drive);
    }

    /* The shooter's weapon as others see it */
    u64 in_hand(Proxy& p, u64 shooter, BlamFiles<halo_version> const& files)
    {
        auto const* equip = p.template get<BipedEquipment>(shooter);
        auto const* held  = equip ? equip->held(files.load_generation) : nullptr;
        return held && p.template get<Model>(held->held) ? held->held : 0;
    }

    /* The weapon's export inputs, through its object functions, onto its
     * models: what turns its muzzle flash on, the needles it has left */
    void drive_functions(
        Proxy&               p,
        u64                  player,
        weapon_t const&      weapon,
        state_t const&       state,
        bool                 held,
        blam::map_container<halo_version> const& map,
        BipedEquipment::weapon_t const* gun,
        f32                  charge_time)
    {
        auto const& magic = map.magic;
        u64 const id = first_person(p, player, true);
        if(id == 0)
            return;
        auto* model = p.template get<Model>(id);

        f32 const charged =
            charge_time > 0.f && state.charge >= 0.f ? std::min(state.charge / charge_time, 1.f) : 0.f;
        /* What is loaded, as a share of the magazine */
        auto const  modes    = firing_modes(weapon, map);
        auto const* magazine = gun && !modes.empty() ? magazine_of(weapon, modes[0], map) : nullptr;
        f32 const loaded = magazine && magazine->rounds_loaded_maximum > 0
                               ? std::min(
                                     static_cast<f32>(gun->rounds_loaded) /
                                         magazine->rounds_loaded_maximum,
                                     1.f)
                               : 1.f;
        std::array<f32, 4> in{};
        for(size_t i = 0; i < in.size(); i++)
            in[i] = input_value(weapon.weapon_inputs[i], state, held, gun, charged, loaded, lends_light(p, player, magic));

        std::array<f32, 4> out = in;
        auto functions         = weapon.functions.data(magic);
        if(functions.has_value())
            for(size_t i = 0; i < out.size() && i < functions.value().size(); i++)
                out[i] = blam_functions::evaluate(functions.value()[i], in, out);
        model->object_function = out;
        if(auto* held = gun && gun->held ? p.template get<Model>(gun->held) : nullptr)
            held->object_function = out;
        if(auto* equip = gun ? p.template get<BipedEquipment>(player) : nullptr)
            equip->weapons[0].exports = out;
        hum(p, player, id, *model, out, magic);
    }

    /* A vehicle's object functions as its gun fires: its seats' power and
     * engine, and for an input it leaves unnamed its gun's export, so the
     * gun's rate of fire can drive the hull (the cursed ghost spins). An
     * additive function keeps what it summed, wrapping, a tick at a time */
    void drive_vehicle(
        Proxy&               p,
        u64                  vehicle,
        weapon_t const&      weapon,
        state_t const&       state,
        bool                 held,
        blam::map_ptr const& magic,
        u32                  ticks)
    {
        auto* model = p.template get<Model>(vehicle);
        if(!model || !model->origin_object)
            return;
        auto vehi = model->origin_object->template data<blam::scn::vehicle>(magic);
        if(!vehi.has_value())
            return;
        auto const& v = vehi.value()[0];

        std::array<f32, 4> gun{};
        for(size_t i = 0; i < gun.size(); i++)
            gun[i] = input_value(weapon.weapon_inputs[i], state, held, nullptr, 0.f, 1.f);
        if(auto triggers = weapon.triggers.data(magic); triggers.has_value() && !triggers.value().empty())
            blur_barrels(
                p, vehicle, input_value(input_t::primary_rate_of_fire, state, held, nullptr, 0.f, 1.f),
                triggers.value()[0].blurred_rate_of_fire);
        std::array<f32, 4> gun_out = gun;
        if(auto functions = weapon.functions.data(magic); functions.has_value())
            for(size_t i = 0; i < gun_out.size() && i < functions.value().size(); i++)
                gun_out[i] = blam_functions::evaluate(functions.value()[i], gun, gun_out);

        auto const* body   = p.template get<ObjectPhysics>(vehicle);
        f32 const   engine = body ? std::min(std::abs(body->vehicle.throttle), 1.f) : 0.f;
        /* Speed along the hull, as a share of the tag's top speeds (wu per tick) */
        f32 const along = body ? glm::dot(body->linear_velocity, model->rotation * Vecf3{1.f, 0.f, 0.f}) /
                                     static_cast<f32>(TickClock::rate)
                               : 0.f;
        auto share = [](f32 speed, f32 top) { return top > 0.f ? std::clamp(speed / top, 0.f, 1.f) : 0.f; };
        using unit_in_t = blam::scn::unit::unit_function_in_t;
        using vehi_in_t = blam::scn::vehicle::vehicle_function_in_t;
        std::array<f32, 4> in{};
        for(size_t i = 0; i < in.size(); i++)
        {
            std::optional<f32> value;
            switch(v.unit_inputs[i])
            {
            case unit_in_t::driver_seat_power:
            case unit_in_t::gunner_seat_power:
                value = 1.f;
                break;
            default:
                break;
            }
            if(!value)
                switch(v.vehicle_inputs[i])
                {
                case vehi_in_t::engine_hack:
                case vehi_in_t::thrust:
                case vehi_in_t::hover:
                    value = engine;
                    break;
                case vehi_in_t::speed_absolute:
                    value = share(std::abs(along), along >= 0.f ? v.maximum_forward_speed : std::abs(v.maximum_reverse_speed));
                    break;
                case vehi_in_t::speed_forward:
                    value = share(along, v.maximum_forward_speed);
                    break;
                case vehi_in_t::speed_backward:
                    value = share(-along, std::abs(v.maximum_reverse_speed));
                    break;
                default:
                    break;
                }
            in[i] = value ? *value : gun_out[i];
        }
        std::array<f32, 4> out = in;
        if(auto functions = v.functions.data(magic); functions.has_value())
            for(size_t i = 0; i < out.size() && i < functions.value().size(); i++)
            {
                f32 const value = blam_functions::evaluate(functions.value()[i], in, out);
                if(!blam_functions::additive(functions.value()[i]))
                {
                    out[i] = value;
                    continue;
                }
                f32 const was = std::max(model->object_function[i], 0.f);
                f32 const sum = was + value * static_cast<f32>(ticks);
                out[i]        = sum - std::floor(sum);
            }
        model->object_function = out;
    }

    /* Spun past the trigger's blurred rate (a share of its spin-up), the
     * barrels show their ~primary-blur permutation; a little under, back */
    void blur_barrels(Proxy& p, u64 vehicle, f32 rate, f32 blurred)
    {
        if(blurred <= 0.f)
            return;
        bool const was = m_blurred_guns.contains(vehicle);
        bool const now = rate > blurred * (was ? .9f : 1.f);
        if(now == was)
            return;
        if(now)
            m_blurred_guns.insert(vehicle);
        else
            m_blurred_guns.erase(vehicle);
        GameEvent           ev{.type = GameEvent::SetPermutation};
        SetPermutationEvent change{
            .object = vehicle, .permutation = now ? "~primary-blur" : "__base", .from = now ? "" : "~primary-blur"};
        p.template subsystem<GameEventBus>().inject(ev, &change);
    }

    /* What a unit other than a player holds exports as well: its charge,
     * heat and age through its functions, onto the model in its hand and
     * for the holder to import (a hunter's cannon flare) */
    void drive_held(Proxy& p, u32 generation, blam::map_ptr const& magic)
    {
        for(auto ent : p.template select<BipedEquipment>())
        {
            if(p.template get<PlayerInfo>(ent.id()))
                continue;
            auto* gun = ent.template get<BipedEquipment>().held(generation);
            if(!gun || !gun->weapon)
                continue;
            auto const& weapon = *gun->weapon;
            std::array<f32, 4> in{};
            for(size_t i = 0; i < in.size(); i++)
                in[i] = input_value(
                    weapon.weapon_inputs[i], state_t{}, false, gun, gun->charge, 1.f, lends_light(p, ent.id(), magic));
            std::array<f32, 4> out = in;
            auto functions         = weapon.functions.data(magic);
            if(functions.has_value())
                for(size_t i = 0; i < out.size() && i < functions.value().size(); i++)
                    out[i] = blam_functions::evaluate(functions.value()[i], in, out);
            gun->exports = out;
            if(auto* held = gun->held ? p.template get<Model>(gun->held) : nullptr)
                held->object_function = out;
        }
    }

    /* Looping sounds on the weapon in hand, each as loud as its function,
     * such as a charging hum */
    void hum(
        Proxy& p, u64 player, u64 fp_model, Model const& model, std::array<f32, 4> const& out,
        blam::map_ptr const& magic)
    {
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        auto const* cam = p.template get<PlayerCamera>(player);
        if(!sounds || !cam || !model.origin_object)
            return;
        auto object = model.origin_object->template data<blam::scn::object>(magic);
        if(!object.has_value())
            return;
        auto attachments = object.value()[0].attachments.data(magic);
        auto& loops       = m_hums[fp_model];
        for(size_t j = 0; attachments.has_value() && j < attachments.value().size() && j < 16; j++)
        {
            auto const& a     = attachments.value()[j];
            auto const& sound = static_cast<blam::tagref_t const&>(a.type);
            if(!sound.matches(blam::tag_class_t::lsnd))
                continue;
            u64 const loop  = hum_base | (fp_model << 4) | j;
            auto const scale = static_cast<size_t>(a.primary_scale);
            f32 const gain  = scale == 0 ? 1.f : scale <= out.size() ? out[scale - 1] : 0.f;
            if(!loops.contains(loop))
            {
                SoundEvent     ev{.type = SoundEvent::play_sound, .entity_id = loop};
                bool const     own = at_ear(p, player);
                PlaySoundEvent play{
                    .sound    = &sound,
                    .position = own ? PlaySoundEvent::in_hand : cam->camera.position,
                    .relative = own,
                    .looping  = true,
                };
                sounds->inject(ev, &play);
                loops.insert(loop);
            }
            SoundEvent       ev{.type = SoundEvent::update_sound, .entity_id = loop};
            UpdateSoundEvent update{.position = cam->camera.position, .gain = std::clamp(gain, 0.f, 1.f)};
            sounds->inject(ev, &update);
        }
    }

    /* A weapon put away or dropped takes its hum with it */
    void hush(Proxy& p)
    {
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        for(auto it = m_hums.begin(); it != m_hums.end();)
        {
            if(p.template get<Model>(it->first))
            {
                ++it;
                continue;
            }
            for(u64 loop : it->second)
                if(sounds)
                {
                    SoundEvent stop{.type = SoundEvent::stop_sound, .entity_id = loop};
                    sounds->inject(stop, nullptr);
                }
            it = m_hums.erase(it);
        }
    }

    /* A holder's flashlight lights its gun's own: the rifle's light and
     * its beam. A unit with a light of its own (the cyborg) lights only that */
    static bool lends_light(Proxy& p, u64 holder, blam::map_ptr const& magic)
    {
        using input_t      = blam::scn::unit::unit_function_in_t;
        auto const* status = p.template get<BipedStatus>(holder);
        if(!status || !status->light || status->dead)
            return false;
        auto const* model = p.template get<Model>(holder);
        auto const* tag   = model ? (model->origin_object ? model->origin_object : model->colors_of) : nullptr;
        if(!tag)
            return true;
        auto unit = tag->template data<blam::scn::unit>(magic);
        if(unit.has_value())
            for(auto in : unit.value()[0].unit_inputs)
                if(in == input_t::integrated_light_power)
                    return false;
        return true;
    }

    static f32 input_value(
        input_t input, state_t const& state, bool held, BipedEquipment::weapon_t const* gun,
        f32 charged, f32 loaded, bool light = false)
    {
        switch(input)
        {
        case input_t::integrated_light:
            return light ? 1.f : 0.f;
        case input_t::heat:
            return gun ? std::min(gun->heat, 1.f) : 0.f;
        case input_t::overheated:
            return gun && gun->overheated ? 1.f : 0.f;
        case input_t::age:
            return gun ? gun->age : 0.f;
        case input_t::primary_charged:
            return charged;
        case input_t::illumination:
        case input_t::primary_ejection_port:
            return state.illumination;
        case input_t::primary_firing:
        case input_t::primary_firing_on:
            return state.fired ? 1.f : 0.f;
        case input_t::primary_rate_of_fire:
            return state.spins ? state.spin : held ? 1.f : 0.f;
        case input_t::primary_ammunition:
        case input_t::secondary_ammunition:
            return loaded;
        case input_t::ready:
            return 1.f;
        default:
            return 0.f;
        }
    }

    static Vecf3 cone(std::minstd_rand& rng, Vecf3 const& dir, f32 angle)
    {
        if(angle <= 0.f)
            return dir;
        std::uniform_real_distribution<f32> unit(0.f, 1.f);
        f32 const   z   = glm::mix(std::cos(angle), 1.f, unit(rng));
        f32 const   phi = unit(rng) * glm::two_pi<f32>();
        f32 const   r   = std::sqrt(std::max(0.f, 1.f - z * z));
        Vecf3 const up  = std::abs(dir.z) < .99f ? Vecf3{0, 0, 1} : Vecf3{1, 0, 0};
        Vecf3 const x   = glm::normalize(glm::cross(up, dir));
        Vecf3 const y   = glm::cross(dir, x);
        return x * (r * std::cos(phi)) + y * (r * std::sin(phi)) + dir * z;
    }

    /* Antr frames per second, and throws without a key frame */
    static constexpr f32 animation_rate  = 30.f;
    static constexpr f32 default_release     = .3f;
    static constexpr f32 default_throw_speed = 6.f; /* wu/s */
    /* Hand busy after letting go */
    static constexpr f32 throw_recovery = .4f;

    /* Ahead of the eye, clear of the body that fires */
    static constexpr f32 muzzle_distance = WeaponFireEvent::muzzle_distance;
    static constexpr u32 max_pierced     = 8;
    static constexpr f32 pierce_step     = .01f; /* wu past a body before tracing on */
    static constexpr f32 melee_time      = .8f;  /* s, a strike to the next */
    static constexpr f32 press_buffer    = .3f;  /* s a press waits for a busy hand */
    static constexpr f32 melee_reach     = 1.2f; /* wu, from the eye */
    static constexpr f32 item_reach      = .8f;  /* wu, from the body's middle: a weapon to take */
    static constexpr f32 unit_melee_reach = 3.f; /* wu, an NPC's longest blow */
    static constexpr f32 melee_spread    = .15f; /* rad, the side rays */
    static constexpr f32 melee_dip       = .35f; /* rad, the low rays */
    static constexpr f32 aim_reach       = 100.f; /* wu, a reticle on nothing */
    static constexpr f32 litter_time     = 45.f;  /* s a dropped item lies before it goes */
    static constexpr f32 litter_clear_distance = 3.f; /* wu: never taken from under a player's feet */
    std::map<u64, f32>   m_litter; /*!< s each dropped item has lain */
    std::map<u64, f32>   m_fuses;  /*!< s until each armed drop goes off */
    static constexpr f32 autoaim_height  = .6f;   /* wu above a unit's origin */
    static constexpr f32 behind_cos      = .5f;  /* within 60 deg of its facing */
    /* Vehicle guns: where they fire from, and how far the crosshair looks */
    static constexpr std::string_view gun_marker = "primary trigger";

    /* The second trigger fires from its own marker where the model has one: the Banshee's fuel rod, from the middle */
    template<typename Tag, typename Magic>
    static std::string_view gun_marker_of(Tag const& tag, u32 trigger, Magic const& magic)
    {
        constexpr std::string_view second = "secondary trigger";
        return trigger == 1 && marker_instances(tag, second, magic) > 0 ? second : gun_marker;
    }

    u32                       m_generation{0};
    blam::tag_t const*        m_flag{nullptr}; /*!< Taken by the game type's rules, not walked over */
    blam::tag_t const*        m_ball{nullptr}; /*!< Oddball's, likewise */
    std::set<u64>             m_hold_fire;     /*!< Let go of a flag with the trigger still held */
    u32                       m_flag_generation{0};
    std::map<u64, state_t>    m_states;
    std::set<u64>             m_blurred_guns; /*!< Vehicles showing their barrels' blur */
    /*! The held weapon and its zoom level as last heard, by body */
    std::map<u64, std::pair<blam::tag_t const*, u8>> m_zooms_heard;
    std::map<u64, throw_t>    m_throws;
    std::vector<blam::grenade_kind_t>    m_grenades;
    std::minstd_rand          m_rng{std::random_device{}()};
    libc_types::u32 m_random_seen{0}; /*!< GameRandom generation it was seeded for */

    std::shared_ptr<GameEventBus::queue_type<WeaponFireEvent>> m_fire_queue;
    /* Use per player, from every seat's and client's tick input */
    std::shared_ptr<GameEventBus::queue_type<PlayerTickInputEvent>> m_use_queue;
    std::map<u64, bool> m_swapped; /* this hold of use already swapped */
    std::map<u64, u32>  m_using;   /* ticks use is held for */
    std::map<u64, u32>  m_revived; /*!< Frames until it may pick things up */
    static constexpr u32 revive_grace = 30;
    std::unique_ptr<TickQueue>                                 m_ticks;
    /*! Another game's shots in flight: seconds until each lands, and its landing */
    std::vector<std::pair<f32, std::function<void(Proxy&)>>> m_landings;
    std::vector<WeaponFireEvent>                               m_shots;
    std::map<u64, std::set<u64>>                               m_hums; /*!< By fp model */
    static constexpr u64 hum_base = 0x48554d0000000000ULL; /* 'HUM' */

    friend void alloc_weapons(compo::EntityContainer& e);
};

void alloc_weapons(compo::EntityContainer& e)
{
    auto& weapons   = e.register_subsystem_inplace<WeaponSystem>();
    weapons.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    weapons.m_fire_queue =
        e.subsystem_cast<GameEventBus>().addQueuedEventFunction<WeaponFireEvent>(
            0, [&weapons](GameEvent&, WeaponFireEvent* shot) {
                weapons.m_shots.push_back(*shot);
            });
    weapons.m_use_queue =
        e.subsystem_cast<GameEventBus>().addQueuedEventFunction<PlayerTickInputEvent>(
            0, [&weapons](GameEvent&, PlayerTickInputEvent* input) {
                bool const use = (input->intents & InputIntent::use) != InputIntent::none;
                auto&      held = weapons.m_using[input->player];
                held            = use ? held + 1 : 0;
            });
}
