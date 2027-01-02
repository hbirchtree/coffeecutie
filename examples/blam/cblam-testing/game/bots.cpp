#include "game/bots.h"

#include "ai/nav_mesh.h"
#include "ai/obstacles.h"
#include "caching/caching.h"
#include "components.h"
#include "game/game_mode.h"
#include "game/hills.h"
#include "loading/blam_files.h"
#include "network/networking.h"
#include "physics.h"
#include "selected_version.h"
#include "ui/ui_game_setup.h"

#include <blam/volta/blam_weapon_firing.h>

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/debug/formatting.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>

using BotManifest = compo::SubsystemManifest<
    type_list_t<
        PlayerInput,
        const PlayerInfo,
        const PlayerCamera,
        const Model,
        const BipedStatus,
        const BipedEquipment,
        const ObjectPhysics,
        const NetworkInfo>,
    type_list_t<
        PhysicsBus,
        GameEventBus,
        const BlamFiles<halo_version>,
        const BSPCache<halo_version>,
        const GameState,
        const GameSetup,
        const NetworkState>,
    type_safety::empty_list_t>;

struct Bots : compo::RestrictedSubsystem<Bots, BotManifest>
{
    using type  = Bots;
    using Proxy = compo::proxy_of<BotManifest>;

    using intent_t = PlayerInput::intent_t;

    Bots()
    {
        priority = 790; /* before PlayerController takes the inputs */
    }

    bool main_thread_only() const override
    {
        return true;
    }

    /* How well a bot plays, by GameSetup::bot_skill */
    struct skill_t
    {
        f32 reaction;  /*!< s an enemy is in sight before it is taken on */
        f32 spread;    /*!< rad of aim error, rerolled now and then */
        f32 burst_on;  /*!< s the trigger is held */
        f32 burst_off; /*!< s between bursts */
        f32 sight;     /*!< wu it notices enemies within */
        f32 melee_gap; /*!< s a gunner leaves between blows, at least */
    };
    static constexpr std::array<skill_t, 4> skills{{
        {.reaction = .9f, .spread = .18f, .burst_on = .4f, .burst_off = .9f, .sight = 30.f, .melee_gap = 6.f},
        {.reaction = .6f, .spread = .12f, .burst_on = .6f, .burst_off = .6f, .sight = 45.f, .melee_gap = 4.f},
        {.reaction = .4f, .spread = .06f, .burst_on = .8f, .burst_off = .4f, .sight = 60.f, .melee_gap = 2.5f},
        {.reaction = .25f, .spread = .02f, .burst_on = 1.f, .burst_off = .25f, .sight = 80.f, .melee_gap = 1.5f},
    }};

    struct brain_t
    {
        u64                  target{0};
        f32                  seen_for{0.f};  /*!< s the target has been in sight */
        f32                  look_again{0.f}; /*!< s to the next look round */
        std::optional<Vecf3> last_seen;
        f32                  memory{0.f};    /*!< s the last sighting is chased */
        Vecf3                goal{};
        bool                 has_goal{false};
        std::vector<Vecf3>   path;
        Vecf3                was_at{};       /*!< Last tick, to tell a teleporter's hop */
        f32                  aloft{0.f};     /*!< s off the floors: on a ladder, falling */
        f32                  replan_in{0.f};
        Vecf3                stalled_at{};
        f32                  stalled_in{0.f};
        f32                  careful{0.f};    /*!< s it keeps to the route, cutting nothing */
        Vecf3                stuck_at{};
        f32                  stuck_in{0.f};
        bool                 steer_other{false}; /*!< Round obstacles the other way, after stalling */
        f32                  unstick_in{0.f};    /*!< s it steps aside, held by something unseen */
        f32                  strafe{1.f};
        f32                  strafe_in{0.f};
        f32                  burst{0.f};      /*!< >0 held for that long, <0 waiting */
        Vecf2                aim_error{};
        f32                  reroll_in{0.f};
        f32                  grenade_in{4.f};
        f32                  melee_in{0.f};    /*!< s before a gunner swings again */
        f32                  close_for{0.f};   /*!< s its target has been at arm's length */
        f32                  swap_wait{0.f};   /*!< s before it swaps again */
        f32                  search_in{0.f};   /*!< s to the next look for a gun */
        std::optional<Vecf3> pickup;           /*!< A gun on the ground, while both of its own are dry */
        struct errand_t
        {
            u64   item{0};
            Vecf3 at{};
            bool  take{false}; /*!< A gun taken by holding use, not walked over */
            f32   there{0.f};  /*!< s it has stood at it */
        };
        std::optional<errand_t> errand;          /*!< Something worth fetching */
        f32                     errand_in{0.f};  /*!< s to the next look for one */
        f32                     errand_left{0.f}; /*!< s before it is given up */
        std::map<u64, f32>      given_up;        /*!< Items not to try again, by the clock */
        f32                     detour{0.f};     /*!< s it keeps to brain.goal, having been stuck */
        Vecf3                   post{};          /*!< Where it stands guard, or in a hill */
        f32                     post_in{0.f};    /*!< s to another spot there */
        u64                     ride{0};         /*!< A vehicle it means to get into */
        f32                     ride_left{0.f};  /*!< s before it gives that up */
        f32                     ride_wait{0.f};  /*!< s before it looks for one again */
        f32                     alone_for{0.f};  /*!< s sat beside an empty driver's seat */
        f32                     reverse_for{0.f};
        f32                     round_for{0.f};  /*!< s it has driven about its goal without reaching it */
        f32                     moved_in{0.f};   /*!< s to the next look whether it moves */
        Vecf3                   drove_from{};
        int                     bumps{0};        /*!< Times stuck in a row */
        std::map<u32, f32>      visited;         /*!< When it was last at each of m_spots */
        std::mt19937            rng;
    };

    void start_restricted(Proxy& p, time_point const& t)
    {
        f32 const dt = m_last ? std::clamp(std::chrono::duration<f32>(t - *m_last).count(), 0.f, .1f) : 0.f;
        m_last       = t;
        m_clock += dt;
        if(p.template subsystem<NetworkState>().replica)
            return;
        bool any = false;
        for(auto ent : p.template select<PlayerInfo>())
            any = any || ent.template get<PlayerInfo>().bot;
        if(!any)
        {
            m_brains.clear();
            return;
        }
        refresh_nav(p);
        if((m_obstacles_in -= dt) <= 0.f)
        {
            m_obstacles_in = 1.f;
            m_obstacles.gather(p, m_nav, [&p](u64 id) { return p.template get<PlayerInfo>(id) != nullptr; });
        }
        auto const& skill = skills[std::min<size_t>(p.template subsystem<GameSetup>().bot_skill, skills.size() - 1)];
        for(auto ent : p.template select<PlayerInfo, PlayerInput, PlayerCamera, Model>())
        {
            auto [info, input, cam, model] = ent.components();
            if(!info.bot)
                continue;
            auto [it, fresh] = m_brains.try_emplace(ent.id());
            if(fresh)
                it->second.rng.seed(static_cast<u32>(info.player_idx));
            auto const* status = p.template get<BipedStatus>(ent.id());
            input.driven       = intent_t{};
            if(!info.mode.physics || !info.spawned || !status || status->dead ||
               p.template subsystem<GameState>().shows_results())
            {
                it->second.target = 0;
                it->second.path.clear();
                it->second.has_goal = false;
                continue;
            }
            think(p, ent.id(), info, input, cam, model, it->second, skill, dt);
        }
        std::erase_if(m_brains, [&p](auto const& b) { return !p.template get<PlayerInfo>(b.first); });
    }

    void think(
        Proxy&             p,
        u64                id,
        PlayerInfo const&  info,
        PlayerInput&       input,
        PlayerCamera const& cam,
        Model const&       model,
        brain_t&           brain,
        skill_t const&     skill,
        f32                dt)
    {
        auto&       intent  = *input.driven;
        Vecf3 const eye     = cam.camera.position;
        Vecf3 const forward = cam.camera_.cached.forward;
        auto        uniform = [&brain](f32 lo, f32 hi) { return std::uniform_real_distribution<f32>(lo, hi)(brain.rng); };
        for(u32 i = 0; i < m_spots.size(); i++)
            if(glm::distance(m_spots[i], model.position) < spot_size)
                brain.visited[i] = m_clock;

        /* Who it can see, now and then: the nearest enemy in view */
        if((brain.look_again -= dt) <= 0.f)
        {
            brain.look_again = .15f;
            u64 const before = brain.target;
            brain.target     = sighted(p, id, info, eye, forward, skill);
            if(brain.target != before)
                brain.seen_for = 0.f;
            /* A kill is not a lead to follow up */
            if(auto const* status = before && brain.target != before ? p.template get<BipedStatus>(before) : nullptr;
               status && status->dead)
            {
                brain.last_seen.reset();
                brain.memory = 0.f;
            }
        }
        if(info.riding.vehicle)
        {
            ride_along(p, id, info, input, cam, brain, skill, dt);
            return;
        }
        Vecf3 aim_at{};
        bool  engaged = false;
        shot_t const shot = shot_of(p, id);
        bool  too_close   = false;
        if(brain.target)
            if(auto const* cam_t = p.template get<PlayerCamera>(brain.target))
            {
                brain.seen_for += dt;
                aim_at          = cam_t->camera.position - Vecf3{0.f, 0.f, chest_drop};
                brain.last_seen = aim_at;
                brain.memory    = memory_time;
                engaged         = brain.seen_for >= skill.reaction;
                /* A rocket at the feet, whose splash a dodge doesn't escape */
                if(auto const* body = p.template get<Model>(brain.target); body && shot.blast > 0.f && shot.gravity <= 0.f)
                    aim_at = body->position + Vecf3{0.f, 0.f, .1f};
                too_close = shot.blast > 0.f && glm::distance(eye, aim_at) < shot.blast * 1.5f;
                aim_at    = arced(eye, aim_at, shot);
            }
        if(!brain.target)
            brain.memory -= dt;

        /* Both guns dry: a loaded one in hand, else the nearest on the ground,
         * else its fists */
        bool const unarmed = rearm(p, id, model, intent, brain, dt);
        auto const* equip  = p.template get<BipedEquipment>(id);
        /* Nothing to shoot with: close in for the blow. An objective in hand
         * (Infection's or Oddball's ball) strikes only; a flag runs home */
        bool const carries = equip && equip->objective.weapon &&
                             p.template subsystem<GameState>().game_type != GameSetup::game_type_t::ctf;
        bool const brawler = carries || (equip && melee_only(equip->weapons[0],
                                                             p.template subsystem<BlamFiles<halo_version>>().container));
        if(unarmed && brain.pickup)
            engaged = false;
        auto const duty = duty_of(p, info, model.position, brain, dt);
        /* A flag in hand is run home, not fought over */
        bool weaves = false, caught = false;
        if(duty && duty->flee)
        {
            weaves = brain.target != 0;
            /* But one that has caught up is struck */
            brain.melee_in -= dt;
            caught = carries && brain.target && glm::distance(eye, aim_at) < caught_reach;
            if(caught && brain.melee_in <= 0.f && glm::distance(eye, aim_at) < melee_range &&
               glm::dot(glm::normalize(aim_at - eye), forward) > std::cos(melee_cone))
            {
                intent.melee   = true;
                brain.melee_in = uniform(1.f, 2.f);
            }
            engaged      = false;
            brain.target = 0;
        }
        if(unarmed || carries || brawler || (duty && duty->pressing))
            brain.errand.reset();
        else
            run_errand(p, id, info, model, equip, intent, brain, engaged || brain.target, dt);

        /* Where it heads: after the last sighting, else somewhere on the map */
        Vecf3 goal = brain.goal;
        if((brain.detour -= dt) > 0.f)
            goal = brain.goal;
        else if(duty && duty->pressing)
            goal = duty->at;
        else if(unarmed && brain.pickup)
            goal = *brain.pickup;
        else if(unarmed && brain.target)
            goal = aim_at;
        else if(brain.errand)
            goal = brain.errand->at;
        else if(duty)
            goal = duty->at;
        else if(brain.last_seen && brain.memory > 0.f && !engaged)
            goal = *brain.last_seen;
        else if(!brain.has_goal || glm::distance(Vecf2(model.position), Vecf2(brain.goal)) < arrive)
        {
            pick_roam(brain, model.position);
            goal = brain.goal;
        }
        if(brain.last_seen && brain.memory <= 0.f)
            brain.last_seen.reset();

        brain.ride_wait -= dt;
        bool const laden = equip && equip->objective.weapon;
        if(brain.target || laden || unarmed || (brain.ride_left -= dt) <= 0.f)
            brain.ride = 0;
        if(!brain.ride && !brain.target && !laden && !unarmed && !brain.errand && brain.ride_wait <= 0.f)
        {
            brain.ride_wait = ride_pause;
            if(glm::distance(goal, model.position) > (duty ? ride_worth : ride_idle))
                /* Alone in a Warthog it has no gun: only to get somewhere */
                brain.ride = ride_near(p, info, model.position, duty || p.template subsystem<GameState>().teams);
            brain.ride_left = ride_time;
        }
        if(auto const* vehicle = brain.ride ? p.template get<Model>(brain.ride) : nullptr)
        {
            goal = vehicle->position;
            if(glm::distance(Vecf2(goal), Vecf2(model.position)) < board_reach)
            {
                board(p, id, info, brain.ride);
                brain.ride      = 0;
                brain.ride_wait = ride_pause;
                brain.bumps     = 0;
                brain.alone_for = 0.f;
                brain.path.clear();
            }
        }

        Vecf3 const way = waypoint(p, id, brain, model.position, goal, dt);

        /* Where it looks: the target, with its aim error, else along the way */
        Vecf3 look_dir = way - eye;
        look_dir.z     = 0.f;
        if(caught)
            look_dir = aim_at - eye;
        if(engaged || brain.target)
        {
            if((brain.reroll_in -= dt) <= 0.f)
            {
                brain.reroll_in = uniform(.3f, .7f);
                brain.aim_error = {uniform(-1.f, 1.f) * skill.spread, uniform(-1.f, 1.f) * skill.spread * .5f};
            }
            look_dir = aim_at - eye;
        }
        f32 aim_off = turn_toward(input, forward, look_dir, engaged ? brain.aim_error : Vecf2{}, turn_rate, dt);

        /* Move: toward the waypoint, strafing while it fights */
        Vecf3 const flat_fwd   = glm::length(Vecf2(forward)) > 1e-3f ? glm::normalize(Vecf3(forward.x, forward.y, 0.f)) : Vecf3{1, 0, 0};
        Vecf3 const flat_right = {flat_fwd.y, -flat_fwd.x, 0.f};
        Vecf3       to_way     = way - model.position;
        to_way.z               = 0.f;
        /* Not at a ladder, which is taken straight on */
        if(way.z - model.position.z <= NavMesh::jump_height && m_nav.locate(model.position))
        {
            to_way = m_obstacles.round(model.position, to_way, brain.path.back(), brain.steer_other);
            if(brain.unstick_in > 0.f)
                to_way = glm::cross(Vecf3{0, 0, brain.steer_other ? -1.f : 1.f}, to_way);
        }
        brain.unstick_in -= dt;
        Vecf3 const along      = glm::length(to_way) > .05f ? glm::normalize(to_way) : Vecf3{};
        Vecf2       move{glm::dot(along, flat_fwd), glm::dot(along, flat_right)};
        if((engaged || weaves) && (brain.strafe_in -= dt) <= 0.f)
        {
            brain.strafe_in = uniform(.5f, 1.4f);
            brain.strafe    = brain.strafe > 0.f ? -1.f : 1.f;
        }
        if(weaves)
            move.y += brain.strafe * .5f;
        if(engaged)
        {
            f32 const range = glm::distance(eye, aim_at);
            f32 const close = brawler || range > keep_far ? 1.f : range < keep_near || too_close ? -.6f : 0.f;
            Vecf2 const dodge{close, brawler ? brain.strafe * .25f : brain.strafe};
            /* At a good range it fights on the move, toward where it was going */
            if(duty && duty->pressing)
                move += dodge * .35f;
            else
                move = brawler || close != 0.f ? dodge : dodge * .6f + move;
            /* A blow at arm's length; a gunner only now and then, shooting
             * between, or scrums never break up */
            brain.melee_in -= dt;
            brain.close_for = range < melee_range ? brain.close_for + dt : 0.f;
            if(range < melee_range && (brawler || (brain.melee_in <= 0.f && brain.close_for >= skill.reaction && aim_off < melee_cone)))
            {
                intent.melee   = true;
                brain.melee_in = uniform(1.f, 2.f) * skill.melee_gap;
            }
            /* A grenade at middle range, not often */
            if((brain.grenade_in -= dt) <= 0.f && range > 6.f && range < 20.f)
            {
                brain.grenade_in = uniform(6.f, 14.f);
                intent.grenade   = true;
            }
        }
        if(unarmed && brain.target && !brain.pickup && glm::distance(eye, aim_at) < melee_range)
            intent.melee = true;
        /* Not over a drop: along its way instead, or no further */
        auto const drops = [&](f32 reach) {
            Vecf3 const step = flat_fwd * move.x + flat_right * move.y;
            return glm::length(step) > .05f && !m_nav.over_floor(model.position + glm::normalize(step) * reach);
        };
        f32 const  rise   = way.z - model.position.z;
        bool const climbs = !engaged && rise > NavMesh::jump_height; /* no floor inside a ladder's wall */
        bool const footed = !climbs && m_nav.locate(model.position).has_value();
        /* The way goes on over a gap, and not much lower: a running jump */
        bool const gap = !engaged && glm::length(to_way) < NavMesh::max_gap + 2.f * reached && rise > -NavMesh::jump_height &&
                         !m_nav.over_floor(model.position + along * ledge_reach, NavMesh::jump_height);
        if(footed && gap && glm::length(to_way) > reached)
            intent.jump = !m_nav.over_floor(model.position + along * leap_ahead, NavMesh::jump_height);
        else if(footed && drops(engaged ? ledge_reach : std::min(ledge_reach, glm::length(to_way))))
        {
            brain.strafe = -brain.strafe;
            move         = {glm::dot(along, flat_fwd), glm::dot(along, flat_right)};
            /* Else back onto the floor it is on, to come round the corner */
            if(drops(std::min(ledge_reach, glm::length(to_way))))
            {
                Vecf3 const in = m_nav.nodes[*m_nav.locate(model.position)].center - model.position;
                move += Vecf2{glm::dot(in, flat_fwd), glm::dot(in, flat_right)};
            }
        }
        if(f32 len = glm::length(move); len > 1.f)
            move /= len;
        intent.move = move;

        /* Wanting to go but getting nowhere: over whatever is at its feet */
        if((brain.stalled_in -= dt) <= 0.f)
        {
            if(glm::length(move) > .5f && glm::distance(model.position, brain.stalled_at) < stall_distance)
            {
                intent.jump   = true;
                brain.careful = careful_time;
            }
            brain.stalled_at = model.position;
            brain.stalled_in = stall_time;
        }

        /* The trigger in bursts, once the aim is close */
        if(engaged)
        {
            if(brain.burst <= 0.f && (brain.burst += dt) >= 0.f)
                brain.burst = skill.burst_on;
            else if(brain.burst > 0.f && (brain.burst -= dt) <= 0.f)
                brain.burst = -skill.burst_off;
            intent.fire = brain.burst > 0.f && aim_off < fire_cone && !too_close && !unarmed && !brawler;
        } else
            brain.burst = 0.f;
    }

    /* The nearest living enemy it can see from its eye, in front of it or
     * close enough to hear */
    u64 sighted(Proxy& p, u64 self, PlayerInfo const& info, Vecf3 const& eye, Vecf3 const& forward, skill_t const& skill)
    {
        auto const& state = p.template subsystem<GameState>();
        auto const* mine  = state.player(info.player_idx);
        u64         best  = 0;
        f32         best_d = skill.sight;
        for(auto ent : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [other, cam] = ent.components();
            if(ent.id() == self || other.permissions.spectator || !other.mode.physics || seat_unused(other, cam))
                continue;
            auto const* status = p.template get<BipedStatus>(ent.id());
            if(!status || status->dead)
                continue;
            if(auto const* theirs = state.player(other.player_idx);
               state.teams && mine && theirs && mine->team == theirs->team)
                continue;
            Vecf3 const at   = cam.camera.position - Vecf3{0.f, 0.f, chest_drop};
            f32 const   dist = glm::distance(eye, at);
            if(dist >= best_d || (other.camouflaged && dist > camo_sight))
                continue;
            if(dist > hear_range && glm::dot(glm::normalize(at - eye), forward) < view_cos)
                continue;
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{.from = eye, .to = at, .ignore = self};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            if(ray.hit && ray.entity_id != ent.id())
                continue;
            best   = ent.id();
            best_d = dist;
        }
        return best;
    }

    /* Yaw and pitch toward `dir`, no faster than the turn rate; returns the
     * angle still off */
    static f32 turn_toward(PlayerInput& input, Vecf3 const& forward, Vecf3 const& dir, Vecf2 error, f32 rate, f32 dt)
    {
        if(glm::length(dir) < 1e-3f)
            return glm::pi<f32>();
        Vecf3 const want      = glm::normalize(dir);
        f32 const   yaw_now   = std::atan2(forward.y, forward.x);
        f32 const   yaw_want  = std::atan2(want.y, want.x) + error.x;
        f32 const   pitch_now = std::asin(std::clamp(forward.z, -1.f, 1.f));
        f32 const   pitch_want = std::asin(std::clamp(want.z, -1.f, 1.f)) + error.y;
        f32         dyaw      = std::remainder(yaw_want - yaw_now, glm::two_pi<f32>());
        f32         dpitch    = pitch_want - pitch_now;
        f32 const   step      = rate * dt;
        input.look_delta.x += std::clamp(dyaw, -step, step);
        input.look_delta.y += std::clamp(dpitch, -step, step);
        return std::sqrt(dyaw * dyaw + dpitch * dpitch);
    }

    using seat_t = blam::scn::unit::seat_t;

    static std::optional<semantic::Span<seat_t const>> seats_of(Proxy& p, u64 vehicle)
    {
        auto const* model = p.template get<Model>(vehicle);
        if(!model || !model->origin_object)
            return std::nullopt;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto        unit  = model->origin_object->template data<blam::scn::unit>(magic);
        if(!unit.has_value())
            return std::nullopt;
        auto seats = unit.value()[0].seats.data(magic);
        return seats.has_value() ? std::optional<semantic::Span<seat_t const>>(seats.value()) : std::nullopt;
    }

    static bool upright(Model const& vehicle)
    {
        return (vehicle.rotation * Vecf3{0.f, 0.f, 1.f}).z > .5f;
    }

    /* The seat it may have: the driver's, or beside a friend at the wheel,
     * the gun first; -1 for none */
    static i16 seat_for(Proxy& p, PlayerInfo const& info, u64 vehicle)
    {
        using flags_t    = seat_t::seat_flags_t;
        auto const seats = seats_of(p, vehicle);
        if(!seats)
            return -1;
        auto const&          state = p.template subsystem<GameState>();
        auto const*          mine  = state.player(info.player_idx);
        std::set<i16>        taken;
        PlayerInfo const*    driver = nullptr;
        for(auto rider : p.template select<PlayerInfo>())
            if(auto const& other = rider.template get<PlayerInfo>(); other.riding.vehicle == vehicle)
            {
                taken.insert(other.riding.seat);
                if(other.riding.driver)
                    driver = &other;
            }
        if(driver)
        {
            auto const* theirs = state.player(driver->player_idx);
            if(!state.teams || !mine || !theirs || theirs->team != mine->team)
                return -1;
        } else if(!taken.empty())
            return -1;
        i16 found = -1;
        for(i16 i = 0; i < static_cast<i16>(seats->size()); i++)
        {
            auto const& seat = (*seats)[i];
            if(taken.contains(i) || seat.hud_text_message_index == 0)
                continue;
            if(!driver)
            {
                if((seat.flags & flags_t::driver) != flags_t::none)
                    return i;
                continue;
            }
            if((seat.flags & flags_t::gunner) != flags_t::none)
                return i;
            if(found < 0)
                found = i;
        }
        return found;
    }

    u64 ride_near(Proxy& p, PlayerInfo const& info, Vecf3 const& at, bool unarmed_too)
    {
        u64 best   = 0;
        f32 best_d = ride_reach;
        for(auto object : p.template select<Model, ObjectPhysics>())
        {
            auto [model, body] = object.components();
            if(!body.drive || !body.player_enterable || model.body <= 0.f || !upright(model) ||
               (!(unarmed_too && body.drive->type == VehicleDrive::human_jeep) && body.drive->type != VehicleDrive::alien_scout &&
                body.drive->type != VehicleDrive::human_tank))
                continue;
            f32 const d = glm::distance(model.position, at);
            if(d >= best_d || seat_for(p, info, object.id()) < 0 || m_nav.route(at, model.position, false).empty())
                continue;
            best   = object.id();
            best_d = d;
        }
        return best;
    }

    static void board(Proxy& p, u64 id, PlayerInfo const& info, u64 vehicle)
    {
        i16 const seat = seat_for(p, info, vehicle);
        if(seat < 0)
            return;
        GameEvent             ev{.type = GameEvent::UnitEnterVehicle};
        UnitEnterVehicleEvent enter{
            .unit = id, .vehicle = vehicle, .seat = (*seats_of(p, vehicle))[seat].label, .seat_index = seat};
        p.template subsystem<GameEventBus>().inject(ev, &enter);
    }

    void get_out(Proxy& p, u64 id, brain_t& brain)
    {
        if(brain.ride_wait > ride_pause)
            return;
        brain.ride_wait = ride_again;
        brain.path.clear();
        GameEvent            ev{.type = GameEvent::UnitExitVehicle};
        UnitExitVehicleEvent exit{.unit = id};
        p.template subsystem<GameEventBus>().inject(ev, &exit);
    }

    /* In a vehicle: at the wheel, on its gun or beside them */
    void ride_along(
        Proxy&              p,
        u64                 id,
        PlayerInfo const&   info,
        PlayerInput&        input,
        PlayerCamera const& cam,
        brain_t&            brain,
        skill_t const&      skill,
        f32                 dt)
    {
        auto&       intent  = *input.driven;
        auto const* vehicle = p.template get<Model>(info.riding.vehicle);
        auto const* body    = p.template get<ObjectPhysics>(info.riding.vehicle);
        brain.ride_wait -= dt;
        brain.errand.reset();
        if(info.riding.exiting || !vehicle || !body || !body->drive)
            return;
        if(!upright(*vehicle))
            return get_out(p, id, brain);
        Vecf3 const eye     = cam.camera.position;
        Vecf3 const forward = cam.camera_.cached.forward;
        Vecf3 const at      = vehicle->position;

        std::optional<Vecf3> aim_at;
        if(auto const* other = brain.target ? p.template get<PlayerCamera>(brain.target) : nullptr)
        {
            brain.seen_for += dt;
            aim_at = other->camera.position - Vecf3{0.f, 0.f, chest_drop};
        }
        auto const duty = duty_of(p, info, at, brain, dt);
        bool const race = p.template subsystem<GameState>().game_type == GameSetup::game_type_t::race;
        bool const near = duty && !race && glm::distance(duty->at, at) < alight_reach;

        if(!info.riding.driver)
        {
            bool driven = false;
            for(auto rider : p.template select<PlayerInfo>())
                if(auto const& other = rider.template get<PlayerInfo>();
                   other.riding.vehicle == info.riding.vehicle && other.riding.driver)
                    driven = true;
            brain.alone_for = driven ? 0.f : brain.alone_for + dt;
            if(brain.alone_for > alone_time || near)
                return get_out(p, id, brain);
            Vecf3 const look = aim_at ? *aim_at - eye : vehicle->rotation * Vecf3{1.f, 0.f, 0.f};
            f32 const   off  = turn_toward(input, forward, look, {}, turn_rate, dt);
            intent.fire      = aim_at && brain.seen_for >= skill.reaction && off < fire_cone;
            return;
        }

        if(near)
            return get_out(p, id, brain);
        if(!duty && (!brain.has_goal || glm::distance(Vecf2(at), Vecf2(brain.goal)) < alight_reach))
            pick_roam(brain, at);
        bool const guns = body->drive->type != VehicleDrive::human_jeep;
        /* Nothing better to do, a Warthog runs at who it sees */
        Vecf3 const goal = duty ? duty->at : aim_at && !guns ? *aim_at - Vecf3{0.f, 0.f, chest_drop} : brain.goal;

        if(brain.path.empty() || glm::distance(brain.path.back(), goal) > replan_distance || (brain.replan_in -= dt) <= 0.f)
        {
            brain.replan_in = replan_time;
            brain.path      = m_nav.route(at, goal, false);
            if(brain.path.empty())
                brain.path.push_back(goal);
        }
        for(int cuts = 0; cuts < max_cuts && brain.path.size() > 1; cuts++)
        {
            Vecf2 const to    = Vecf2(brain.path.front()) - Vecf2(at);
            Vecf2 const nose  = Vecf2(vehicle->rotation * Vecf3{1.f, 0.f, 0.f});
            /* Alongside or behind, inside its turning circle: passed */
            bool const  passed = glm::length(to) < turn_circle && glm::dot(to, nose) < glm::length(to) * .5f;
            if(!passed && glm::length(to) >= drove_past &&
               !(m_nav.floored(at, brain.path[1]) && walkable(p, info.riding.vehicle, at, brain.path[1])))
                break;
            brain.path.erase(brain.path.begin());
        }

        /* Round and round what it wants to reach: the last steps on foot */
        brain.round_for = glm::distance(at, goal) < circling_reach && duty ? brain.round_for + dt : 0.f;
        if(brain.round_for > circling_time)
        {
            brain.round_for = 0.f;
            return get_out(p, id, brain);
        }

        /* Getting nowhere: back off, and out after a few tries */
        if((brain.moved_in -= dt) <= 0.f)
        {
            if(glm::distance(at, brain.drove_from) < drive_stall && brain.reverse_for <= 0.f)
            {
                if(++brain.bumps > max_bumps)
                    return get_out(p, id, brain);
                brain.reverse_for = 1.2f;
            } else if(brain.reverse_for <= 0.f)
                brain.bumps = 0;
            brain.drove_from = at;
            brain.moved_in   = 1.5f;
        }

        /* A Ghost and a tank point their guns where the driver looks */
        bool const fights = guns && aim_at && brain.seen_for >= skill.reaction;
        Vecf3      look   = fights ? *aim_at - eye : brain.path.front() - at;
        if(!fights)
            look.z = 0.f;
        f32 const off = turn_toward(input, forward, look, {}, turn_rate, dt);
        f32 const ahead = glm::distance(Vecf2(at), Vecf2(brain.path.front()));
        /* Behind it and close, it backs round; else slower the sharper the turn */
        Vecf3 const nose = vehicle->rotation * Vecf3{1.f, 0.f, 0.f};
        f32 const   bend = std::acos(std::clamp(glm::dot(glm::normalize(Vecf3(Vecf2(look), 1e-4f)), nose), -1.f, 1.f));
        intent.throttle  = fights ? (glm::distance(*aim_at, at) < keep_near * 2.f ? .2f : 1.f)
                           : bend > 1.1f && ahead < turn_circle * 1.5f ? -.7f
                           : bend > .5f && ahead < turn_circle * 2.f   ? .3f
                           : bend > 1.f                                ? .5f
                                                                       : 1.f;
        if((brain.reverse_for -= dt) > 0.f)
            intent.throttle = -1.f;
        intent.fire = fights && off < fire_cone * 1.5f;
    }

    /* What the game type asks of it now */
    struct duty_t
    {
        Vecf3 at{};
        bool  pressing{false}; /*!< Before items and chases */
        bool  flee{false};     /*!< Without stopping to fight */
    };

    std::optional<duty_t> duty_of(Proxy& p, PlayerInfo const& info, Vecf3 const& at, brain_t& brain, f32 dt)
    {
        using game_type_t = GameSetup::game_type_t;
        auto const& state = p.template subsystem<GameState>();
        auto const* mine  = state.player(info.player_idx);
        i32 const   self  = static_cast<i32>(info.player_idx);
        brain.post_in -= dt;
        auto const ally = [&](i32 idx) {
            auto const* other = state.player(static_cast<u32>(idx));
            return state.teams && mine && other && other->team == mine->team;
        };
        /* Where a flag or ball is: in someone's hands, lying about, or home */
        auto const whereabouts = [&](GameState::flag_t const& flag) -> std::optional<Vecf3> {
            if(flag.removed)
                return std::nullopt;
            if(flag.carrier >= 0)
                return body_of(p, flag.carrier);
            if(auto const* lying = flag.object ? p.template get<Model>(flag.object) : nullptr)
                return lying->position;
            return flag.placed ? std::optional(flag.base) : std::nullopt;
        };

        if(state.game_type == game_type_t::ctf && mine && mine->team >= 0 && mine->team < 2)
        {
            auto const& ours   = state.flags[mine->team];
            auto const& theirs = state.flags[1 - mine->team];
            if(theirs.carrier == self)
                return duty_t{.at = ours.base, .pressing = true, .flee = true};
            /* Ours is out: whoever has it, or where it was dropped */
            if(ours.taken)
                if(auto const spot = whereabouts(ours); spot && info.player_idx % 2 == 0)
                    return duty_t{.at = *spot, .pressing = true};
            if(info.player_idx / 2 % 3 == 0 && !ours.removed)
                return duty_t{.at = guard(brain, ours.base, at)};
            /* Theirs: to it, or beside the friend bringing it home */
            if(auto const spot = whereabouts(theirs))
                return duty_t{.at = *spot, .pressing = glm::distance(*spot, at) < rush_reach};
            return std::nullopt;
        }
        if(state.game_type == game_type_t::koth && state.hill >= 0 && static_cast<size_t>(state.hill) < m_hills.size())
        {
            auto const& hill = m_hills[state.hill];
            if(brain.post_in <= 0.f || glm::distance(Vecf2(brain.post), Vecf2(hill.centre)) > hill_reach)
            {
                /* Another spot in it, off the middle */
                brain.post_in = 3.f;
                brain.post    = hill.centre;
                if(!hill.hull.empty())
                {
                    std::uniform_int_distribution<size_t> corner(0, hill.hull.size() - 1);
                    std::uniform_real_distribution<f32>   part(.1f, .7f);
                    brain.post = glm::mix(hill.centre, hill.hull[corner(brain.rng)], part(brain.rng));
                }
            }
            return duty_t{.at = brain.post, .pressing = true};
        }
        if(state.game_type == game_type_t::oddball)
        {
            auto const& ball = state.flags[GameState::ball];
            i32 const   it   = state.juggernaut >= 0 ? state.juggernaut : ball.carrier;
            /* Time held is what counts: away with it, shooting back only
             * where there is no ball in hand. Juggernauts are after kills */
            if(it == self)
                return state.timed ? std::optional(duty_t{.at = refuge(p, info, brain, at), .pressing = true, .flee = ball.carrier == self})
                                   : std::nullopt;
            if(it >= 0)
            {
                auto const spot = body_of(p, it);
                return spot ? std::optional(duty_t{.at = *spot, .pressing = !ally(it)}) : std::nullopt;
            }
            if(auto const spot = whereabouts(ball))
                return duty_t{.at = *spot, .pressing = true};
            return std::nullopt;
        }
        /* Kill in order: their marked target */
        if(state.game_type == game_type_t::slayer)
            for(auto const& mark : state.nav_points)
                if(mark.player == self && mark.unit >= 0)
                    if(auto const spot = body_of(p, mark.unit))
                        return duty_t{.at = *spot, .pressing = true};
        /* The nearest checkpoint they may go for */
        if(state.game_type == game_type_t::race)
        {
            std::optional<duty_t> goal;
            for(auto const& mark : state.nav_points)
                if(mark.player == self && mark.unit < 0 && !mark.object &&
                   (!goal || glm::distance(mark.position, at) < glm::distance(goal->at, at)))
                    goal = duty_t{.at = mark.position, .pressing = true};
            return goal;
        }
        return std::nullopt;
    }

    /* Where to take the ball: far from the enemies about, near friends, and
     * not past an enemy. Kept for as long as it is quiet */
    Vecf3 refuge(Proxy& p, PlayerInfo const& info, brain_t& brain, Vecf3 const& at)
    {
        if(brain.post_in > 0.f || m_spots.empty())
            return brain.post_in > 0.f ? brain.post : at;
        brain.post_in = 1.5f;
        auto const&        state = p.template subsystem<GameState>();
        auto const*        mine  = state.player(info.player_idx);
        std::vector<Vecf3> enemies, friends;
        for(auto ent : p.template select<PlayerInfo, PlayerCamera, Model, BipedStatus>())
        {
            auto const& other = ent.template get<PlayerInfo>();
            auto const& body  = ent.template get<Model>().position;
            if(other.player_idx == info.player_idx || other.permissions.spectator || !other.mode.physics ||
               seat_unused(other, ent.template get<PlayerCamera>()) || ent.template get<BipedStatus>().dead)
                continue;
            auto const* theirs = state.player(other.player_idx);
            if(state.teams && mine && theirs && theirs->team == mine->team)
                friends.push_back(body);
            else if(glm::distance(body, at) < danger_reach)
                enemies.push_back(body);
        }
        auto const score = [&](Vecf3 const& spot) {
            f32 safe = danger_reach, company = 0.f;
            for(auto const& enemy : enemies)
            {
                safe = std::min(safe, glm::distance(enemy, spot));
                /* Nearest the way there it comes to them */
                Vecf3 const way = spot - at;
                f32 const   t   = std::clamp(glm::dot(enemy - at, way) / std::max(glm::dot(way, way), 1e-3f), 0.f, 1.f);
                if(t > 0.f && glm::distance(at + way * t, enemy) < pass_reach)
                    safe -= danger_reach;
            }
            for(auto const& ally : friends)
                company = std::max(company, 1.f - glm::distance(ally, spot) / danger_reach);
            return safe + company * company_worth - glm::distance(spot, at) * .2f;
        };
        std::vector<std::pair<f32, Vecf3>> found;
        for(auto const& spot : m_spots)
            found.emplace_back(score(spot), spot);
        auto const by_score = [](auto const& a) { return a.first; };
        size_t const few    = std::min(cover_tries, found.size());
        std::ranges::partial_sort(found, found.begin() + few, std::greater{}, by_score);
        found.resize(few);
        /* Where it is hangs on, if it can be hidden there too */
        if(std::ranges::find(m_spots, brain.post) != m_spots.end() && glm::distance(brain.post, at) < danger_reach)
            found.emplace_back(score(brain.post) + settle, brain.post);
        for(auto& [worth, spot] : found)
            for(auto const& enemy : enemies)
            {
                Physics::Event   ev{Physics::Event::Raycast};
                Physics::Raycast ray{
                    .from           = enemy + Vecf3{0.f, 0.f, eye_rise},
                    .to             = spot + Vecf3{0.f, 0.f, eye_rise},
                    .structure_only = true};
                p.template subsystem<PhysicsBus>().process(ev, &ray);
                if(!ray.hit)
                    worth -= seen_cost;
            }
        std::ranges::sort(found, std::greater{}, by_score);
        for(size_t i = 0; i < std::min(route_tries, found.size()); i++)
            if(!way_to(at, found[i].second).empty())
                return brain.post = found[i].second;
        return brain.post = found.front().second;
    }

    static std::optional<Vecf3> body_of(Proxy& p, i32 player_idx)
    {
        for(auto ent : p.template select<PlayerInfo, Model>())
            if(static_cast<i32>(ent.template get<PlayerInfo>().player_idx) == player_idx)
                return ent.template get<Model>().position;
        return std::nullopt;
    }

    /* A spot near what it guards, another now and then */
    Vecf3 guard(brain_t& brain, Vecf3 const& home, Vecf3 const& at)
    {
        if(brain.post_in > 0.f && glm::distance(brain.post, home) < guard_reach)
            return brain.post;
        brain.post_in = 8.f;
        brain.post    = home;
        std::vector<Vecf3> near;
        for(auto const& spot : m_spots)
            if(glm::distance(spot, home) < guard_reach && glm::distance(spot, at) > spot_size)
                near.push_back(spot);
        if(!near.empty())
            brain.post = near[std::uniform_int_distribution<size_t>(0, near.size() - 1)(brain.rng)];
        return brain.post;
    }

    /* A place it can walk to and has not been to lately */
    void pick_roam(brain_t& brain, Vecf3 const& from)
    {
        brain.has_goal = true;
        brain.goal     = from;
        brain.path.clear();
        if(m_spots.empty())
            return;
        std::uniform_int_distribution<u32>    pick(0, static_cast<u32>(m_spots.size()) - 1);
        std::uniform_real_distribution<f32>   luck(0.f, 20.f);
        std::array<std::pair<f32, u32>, 12>   drawn{};
        for(auto& [score, spot] : drawn)
        {
            spot            = pick(brain.rng);
            auto const seen = brain.visited.find(spot);
            f32 const  away = glm::distance(m_spots[spot], from);
            score = luck(brain.rng) + (seen == brain.visited.end() ? stale_time : std::min(m_clock - seen->second, stale_time)) -
                    std::max(away - roam_reach, 0.f) - (away < roam_near ? stale_time : 0.f);
        }
        std::sort(drawn.begin(), drawn.end(), std::greater{});
        for(size_t i = 0; i < route_tries; i++)
            if(auto path = way_to(from, m_spots[drawn[i].second]); !path.empty())
            {
                brain.goal = m_spots[drawn[i].second];
                brain.path = std::move(path);
                return;
            }
        /* Off the mesh: head somewhere, to get back on it */
        brain.goal = m_spots[drawn[0].second];
    }

    /* How much it would like what lies there, 0 for not at all */
    f32 worth(
        Proxy&                         p,
        u64                            id,
        PlayerInfo const&              info,
        BipedEquipment const&          equip,
        blam::tag_t const&             tag,
        BlamFiles<halo_version> const& files,
        bool&                          take)
    {
        using powerup_t = blam::scn::equipment::powerup_type_t;
        auto const* status = p.template get<BipedStatus>(id);
        take               = false;
        if(tag.matches(blam::tag_class_t::eqip))
        {
            for(auto const& kind : equip.equipment)
                if(kind.tag == &tag)
                    return kind.left < kind.most ? 1.f : 0.f;
            auto eqip = tag.template data<blam::scn::equipment>(files.container.magic);
            if(!eqip.has_value())
                return 0.f;
            switch(eqip.value()[0].powerup_type)
            {
            case powerup_t::health:
                return status && status->body < 1.f ? 1.f + 4.f * (1.f - status->body) : 0.f;
            case powerup_t::over_shield:
                return status && status->shield <= 1.f ? 4.f : 0.f;
            case powerup_t::active_camouflage:
                return info.powerups.camouflage <= 0.f ? 3.f : 0.f;
            default:
                return 0.f;
            }
        }
        if(!tag.matches(blam::tag_class_t::weap))
            return 0.f;
        auto weapon = tag.template data<blam::scn::weapon>(files.container.magic);
        if(!weapon.has_value())
            return 0.f;
        BipedEquipment::weapon_t const lying{.weapon = &weapon.value()[0], .tag = &tag};
        if(melee_only(lying, files.container))
            return 0.f;
        for(auto const& w : equip.weapons)
            if(w.tag == &tag)
                /* Its rounds, when it runs low */
                return w.weapon && w.rounds_total <= w.rounds_loaded ? 2.f : 0.f;
        if(!equip.weapons[1].weapon)
            return 2.5f;
        /* Both hands full: only an explosive is worth giving a gun up for */
        take = true;
        return shot_from(*lying.weapon, files).blast > 0.f && shot_from(*equip.weapons[0].weapon, files).blast <= 0.f &&
                       shot_from(*equip.weapons[1].weapon, files).blast <= 0.f
                   ? 3.f
                   : 0.f;
    }

    /* Looks for something worth fetching and sees it through, or gives it up */
    void run_errand(
        Proxy&                p,
        u64                   id,
        PlayerInfo const&     info,
        Model const&          model,
        BipedEquipment const* equip,
        intent_t&             intent,
        brain_t&              brain,
        bool                  fighting,
        f32                   dt)
    {
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(!equip || equip->load_generation != files.load_generation)
        {
            brain.errand.reset();
            return;
        }
        if(brain.errand && (brain.errand_left -= dt) <= 0.f)
        {
            brain.given_up[brain.errand->item] = m_clock + sulk_time;
            brain.errand.reset();
        }
        if((brain.errand_in -= dt) <= 0.f)
        {
            brain.errand_in = search_pause;
            bool take       = false;
            /* Gone, or no longer wanted */
            if(brain.errand)
            {
                auto const* item = p.template get<Model>(brain.errand->item);
                if(!item || !item->origin_object || worth(p, id, info, *equip, *item->origin_object, files, take) <= 0.f)
                    brain.errand.reset();
                else
                    brain.errand->at = item->position;
            }
            if(!brain.errand && !fighting)
                find_errand(p, id, info, model, *equip, files, brain);
        }
        if(!brain.errand || glm::distance(Vecf2(model.position), Vecf2(brain.errand->at)) > arrive)
            return;
        intent.use = brain.errand->take;
        /* Out of reach after all: on a ledge, or under one */
        if((brain.errand->there += dt) > there_time)
            brain.errand_left = 0.f;
    }

    void find_errand(
        Proxy&                         p,
        u64                            id,
        PlayerInfo const&              info,
        Model const&                   model,
        BipedEquipment const&          equip,
        BlamFiles<halo_version> const& files,
        brain_t&                       brain)
    {
        std::erase_if(brain.given_up, [this](auto const& g) { return g.second < m_clock; });
        std::vector<std::pair<f32, typename brain_t::errand_t>> found;
        for(auto item : p.template select<Model, NetworkInfo>())
        {
            auto [thing, net] = item.components();
            if(!thing.origin_object || net.instance_id == 0 || SpawnObjectEvent::is_impostor(net.instance_id) ||
               brain.given_up.contains(item.id()) || p.template get<PlayerInfo>(item.id()))
                continue;
            f32 const away = glm::distance(thing.position, model.position);
            if(away > errand_reach)
                continue;
            bool      take  = false;
            f32 const value = worth(p, id, info, equip, *thing.origin_object, files, take);
            if(value > 0.f)
                found.push_back({value / (away + 6.f), {.item = item.id(), .at = thing.position, .take = take}});
        }
        std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
        for(size_t i = 0; i < std::min(found.size(), route_tries); i++)
        {
            auto const& thing = found[i].second;
            if(auto path = way_to(model.position, thing.at); !path.empty())
            {
                brain.errand      = thing;
                brain.errand_left = errand_time;
                brain.path        = std::move(path);
                return;
            }
            brain.given_up[thing.item] = m_clock + sulk_time;
        }
    }

    /* A route on foot, ladders, ledges and teleporters included, also from
     * and to just off the floors; empty for none */
    std::vector<Vecf3> way_to(Vecf3 const& from, Vecf3 const& to) const
    {
        if(auto path = m_nav.route(from, to, false, true); !path.empty())
            return path;
        auto const start = m_nav.footing(from), end = m_nav.footing(to);
        if(!start || !end)
            return {};
        auto path = m_nav.route(*start, *end, false, true);
        if(!path.empty() && !m_nav.locate(from))
            path.insert(path.begin(), *start);
        return path;
    }

    /* The next point on the route to the goal, planned again when stuck */
    Vecf3 waypoint(Proxy& p, u64 id, brain_t& brain, Vecf3 const& at, Vecf3 const& goal, f32 dt)
    {
        if(glm::distance(at, std::exchange(brain.was_at, at)) > replan_distance)
            brain.path.clear();
        brain.aloft = m_nav.locate(at) ? 0.f : brain.aloft + dt;
        bool const new_goal = brain.path.empty() || glm::distance(brain.path.back(), goal) > replan_distance;
        brain.replan_in -= dt;
        /* On a ladder or in the air it goes on as it was */
        if(brain.path.empty() || ((new_goal || brain.replan_in <= 0.f) && (brain.aloft <= 0.f || brain.aloft > aloft_time)))
        {
            brain.replan_in = replan_time;
            brain.path      = way_to(at, goal);
            /* No way there: straight across open floor, else somewhere it can go */
            if(brain.path.empty() && !m_nav.floored(at, goal))
            {
                pick_roam(brain, at);
                brain.detour = detour_time;
            }
            if(brain.path.empty())
                brain.path.push_back(brain.detour > 0.f ? brain.goal : goal);
        }
        if((brain.stuck_in -= dt) <= 0.f)
        {
            if(glm::distance(at, brain.stuck_at) < stuck_distance)
            {
                /* Somewhere else, then, and round the other side */
                brain.steer_other = !brain.steer_other;
                brain.unstick_in  = unstick_time;
                if(brain.errand)
                    brain.given_up[brain.errand->item] = m_clock + sulk_time;
                brain.errand.reset();
                pick_roam(brain, at);
                brain.detour = detour_time;
                brain.path   = way_to(at, brain.goal);
                if(brain.path.empty())
                    brain.path.push_back(brain.goal);
            }
            brain.stuck_at = at;
            brain.stuck_in = stuck_time;
        }
        brain.careful -= dt;
        /* Points reached are dropped, and those it can walk straight past */
        for(int cuts = 0; cuts < max_cuts && brain.path.size() > 1; cuts++)
        {
            f32 const up = brain.path.front().z - at.z;
            /* A ladder is climbed from straight before it */
            bool const climbs = brain.path[1].z - brain.path.front().z > NavMesh::jump_height;
            if((glm::distance(Vecf2(at), Vecf2(brain.path.front())) >= (climbs ? reached * .4f : reached) || up > reached_under || up < -reached_over) &&
               !(brain.careful <= 0.f && m_nav.floored(at, brain.path[1]) && walkable(p, id, at, brain.path[1])))
                break;
            brain.path.erase(brain.path.begin());
        }
        return brain.path.front();
    }

    /* Nothing of the world in the way at the knee or the waist */
    static bool walkable(Proxy& p, u64 id, Vecf3 const& from, Vecf3 const& to)
    {
        for(f32 const height : {.2f, .45f})
        {
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from = from + Vecf3{0.f, 0.f, height}, .to = to + Vecf3{0.f, 0.f, height}, .ignore = id};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            if(ray.hit && !p.template get<PlayerInfo>(ray.entity_id))
                return false;
        }
        return true;
    }

    void refresh_nav(Proxy& p)
    {
        auto const&    cache = p.template subsystem<BSPCache<halo_version>>();
        BSPItem const* item  = nullptr;
        for(auto const& [_, candidate] : cache.m_cache)
            if(candidate.valid() && candidate.section_idx == cache.active_section && !candidate.coll_surfaces.empty())
                item = &candidate;
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(item == m_nav_item && files.flags_revision == m_flags_revision)
            return;
        m_flags_revision = files.flags_revision;
        std::vector<NavMesh::hop_t> hops;
        for(auto const& from : files.netgame_flags)
            for(auto const& to : files.netgame_flags)
                if(from.type == blam::scn::multiplayer_flag::teleport_from &&
                   to.type == blam::scn::multiplayer_flag::teleport_to && from.team_index == to.team_index)
                    hops.push_back({from.pos, to.pos});
        if(item == m_nav_item && hops == m_hops)
            return;
        m_nav_item = item;
        m_hops     = hops;
        m_hills    = hills::of(files);
        m_nav.clear();
        m_spots.clear();
        m_obstacles.clear();
        m_obstacles_in = 0.f;
        if(item)
        {
            m_nav.build(*item);
            m_nav.add_leaps(*item, hops);
        }
        std::vector<Vecf3> starts;
        if(auto const* scenario = files.container.scenario().value_or(nullptr))
            if(auto spots = scenario->player_start.locations.data(files.container.magic); spots.has_value())
                for(auto const& spot : spots.value())
                    starts.push_back(spot.pos);
        auto const joined = m_nav.joined(starts);
        /* One place to go per stretch of floor, however finely it is cut */
        for(size_t i = 0; auto const& node : m_nav.nodes)
            if(joined[i++] && std::ranges::none_of(m_spots, [&](Vecf3 const& s) { return glm::distance(s, node.center) < spot_size; }))
                m_spots.push_back(node.center);
        for(auto& [_, brain] : m_brains)
        {
            brain.path.clear();
            brain.has_goal = false;
            brain.errand.reset();
            brain.visited.clear();
        }
    }

    /* The held gun's shot: its speed, the gravity on it and its blast */
    struct shot_t
    {
        f32 speed{0.f};   /* wu/s */
        f32 gravity{0.f}; /* wu/s^2 */
        f32 blast{0.f};   /* wu */
    };

    /* Fires nothing: a ball, a flag, the infected's */
    static bool melee_only(BipedEquipment::weapon_t const& w, blam::map_container<halo_version> const& map)
    {
        if(!w.weapon)
            return false;
        auto triggers = w.weapon->triggers.data(map.magic);
        if(!triggers.has_value())
            return false;
        return std::ranges::none_of(triggers.value(), [](auto const& t) { return t.projectile.valid(); });
    }

    /* Out of rounds, or its battery spent */
    static bool dry(BipedEquipment::weapon_t const& w, blam::map_container<halo_version> const& map)
    {
        if(!w.weapon || melee_only(w, map))
            return false;
        auto triggers = w.weapon->triggers.data(map.magic);
        if(!triggers.has_value() || triggers.value().empty())
            return false;
        if(blam::scn::magazine_of(*w.weapon, triggers.value()[0], map))
            return w.rounds_loaded == 0 && w.rounds_total == 0;
        return w.age >= 1.f;
    }

    /* Swaps to a loaded gun it carries; with none, finds one lying about
     * and picks it up. True while it has nothing to shoot */
    bool rearm(Proxy& p, u64 id, Model const& model, intent_t& intent, brain_t& brain, f32 dt)
    {
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const* equip = p.template get<BipedEquipment>(id);
        brain.swap_wait -= dt;
        if(!equip || equip->load_generation != files.load_generation)
            return false;
        auto const& [held, slung] = equip->weapons;
        if(!held.weapon || !dry(held, files.container))
        {
            brain.pickup.reset();
            return false;
        }
        if(slung.weapon && !dry(slung, files.container))
        {
            if(brain.swap_wait <= 0.f)
            {
                intent.swap     = true;
                brain.swap_wait = swap_pause;
            }
            brain.pickup.reset();
            return false;
        }
        if((brain.search_in -= dt) <= 0.f)
        {
            brain.search_in = search_pause;
            brain.pickup.reset();
            f32 best = search_reach;
            for(auto item : p.template select<Model, NetworkInfo>())
            {
                auto [gun, net] = item.components();
                if(!gun.origin_object || !gun.origin_object->matches(blam::tag_class_t::weap) || net.instance_id == 0 ||
                   SpawnObjectEvent::is_impostor(net.instance_id) || p.template get<PlayerInfo>(item.id()))
                    continue;
                if(f32 const d = glm::distance(gun.position, model.position); d < best)
                {
                    best         = d;
                    brain.pickup = gun.position;
                }
            }
        }
        /* At it, use held takes it; walking over its kind takes rounds */
        intent.use = brain.pickup && glm::distance(Vecf2(model.position), Vecf2(*brain.pickup)) < arrive;
        return true;
    }

    shot_t shot_of(Proxy& p, u64 id)
    {
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const* equip = p.template get<BipedEquipment>(id);
        auto const* gun   = equip ? equip->held(files.load_generation) : nullptr;
        if(!gun || !gun->tag)
            return {};
        auto const& magic  = files.container.magic;
        auto        weapon = gun->tag->template data<blam::scn::weapon>(magic);
        if(!weapon.has_value())
            return {};
        return shot_from(weapon.value()[0], files);
    }

    static shot_t shot_from(blam::scn::weapon const& weapon, BlamFiles<halo_version> const& files)
    {
        auto const& magic    = files.container.magic;
        auto        triggers = weapon.triggers.data(magic);
        if(!triggers.has_value() || triggers.value().empty() || !triggers.value()[0].projectile.valid())
            return {};
        blam::tag_index_view<halo_version> index(files.container);
        auto tag = index.find(triggers.value()[0].projectile.tag_id);
        if(tag == index.end() || !(*tag).matches(blam::tag_class_t::proj))
            return {};
        auto proj = (*tag).template data<blam::scn::projectile>(magic);
        if(!proj.has_value())
            return {};
        auto const& tag_  = proj.value()[0];
        f32 const   speed = tag_.initial_velocity * 30.f;
        /* As the actors see it: its danger radius, else a slow explosive's
         * as a grenade's */
        bool const slow = tag_.detonation_effect.valid() && speed > 0.f && speed <= slow_shot_speed;
        return {
            .speed   = speed,
            .gravity = 9.81f / 3.048f * std::max(tag_.air_gravity_scale, 0.f),
            .blast   = tag_.danger_radius > 0.f ? tag_.danger_radius : slow ? grenade_danger : 0.f,
        };
    }

    /* Where to look for a dropping shot to land on `at`: above it by the
     * flat arc's elevation, or as far up as reaches */
    static Vecf3 arced(Vecf3 const& eye, Vecf3 const& at, shot_t const& shot)
    {
        Vecf3 const r = at - eye;
        f32 const   d = glm::length(Vecf2(r));
        f32 const   v = shot.speed, g = shot.gravity;
        if(g <= 0.f || v <= 0.f || d < 1e-3f)
            return at;
        f32 const disc  = v * v * v * v - g * (g * d * d + 2.f * r.z * v * v);
        f32 const angle = disc < 0.f ? glm::quarter_pi<f32>() : std::atan((v * v - std::sqrt(disc)) / (g * d));
        return eye + Vecf3(Vecf2(r), d * std::tan(angle));
    }

    static constexpr f32   slow_shot_speed = 20.f; /* wu/s and under, an explosive shot */
    static constexpr f32   grenade_danger  = 2.5f; /* wu, as the actors keep from */
    static constexpr f32   chest_drop      = .25f; /* wu below the eye */
    static constexpr f32   memory_time     = 4.f;  /* s a lost target is chased */
    static constexpr f32   swap_pause      = 1.f;  /* s between swaps to a loaded gun */
    static constexpr f32   search_pause    = .5f;  /* s between looks for a gun lying about */
    static constexpr f32   search_reach    = 60.f; /* wu it goes for one */
    static constexpr f32   arrive          = 1.f;
    static constexpr f32   spot_size       = 4.f;  /* wu between the places it roams to */
    static constexpr f32   stale_time      = 90.f; /* s before a place is as good as new */
    static constexpr f32   roam_near       = 8.f;  /* wu too close to bother */
    static constexpr f32   roam_reach      = 40.f; /* wu it roams in one go, or longer grudgingly */
    static constexpr size_t route_tries    = 4;    /* routes looked for before settling */
    static constexpr f32   errand_reach    = 35.f; /* wu it goes for an item */
    static constexpr f32   errand_time     = 25.f; /* s before it gives one up */
    static constexpr f32   ride_worth      = 35.f; /* wu to go before a vehicle is worth it */
    static constexpr f32   ride_idle       = 12.f; /* wu, with no objective */
    static constexpr f32   ride_reach      = 20.f; /* wu it walks to one */
    static constexpr f32   ride_time       = 12.f; /* s it tries to get to one */
    static constexpr f32   ride_pause      = 1.f;  /* s between looks for one */
    static constexpr f32   ride_again      = 8.f;  /* s on foot after getting out */
    static constexpr f32   board_reach     = 2.f;  /* wu */
    static constexpr f32   alight_reach    = 7.f;  /* wu from the goal, it gets out */
    static constexpr f32   alone_time      = 3.f;
    static constexpr f32   drove_past      = 2.f;  /* wu a point on the way counts as passed */
    static constexpr f32   circling_reach  = 9.f;  /* wu */
    static constexpr f32   circling_time   = 4.f;
    static constexpr f32   turn_circle     = 5.f;  /* wu */
    static constexpr f32   drive_stall     = .8f;  /* wu in 1.5 s it calls stuck */
    static constexpr int   max_bumps       = 3;
    static constexpr f32   turn_rate       = 1.5708f; /* rad/s the view comes round, at any skill: 90 degrees */
    static constexpr f32   guard_reach     = 12.f; /* wu a guard keeps to */
    static constexpr f32   danger_reach    = 20.f; /* wu enemies matter within to who has the ball */
    static constexpr f32   caught_reach    = 1.8f; /* wu a pursuer is turned on within */
    static constexpr f32   pass_reach      = 3.f;  /* wu it would not pass one within */
    static constexpr f32   company_worth   = 6.f;  /* wu further from an enemy a friend beside it is worth */
    static constexpr f32   seen_cost       = 6.f;  /* wu nearer an enemy it would be than in sight of one */
    static constexpr f32   eye_rise        = .5f;
    static constexpr size_t cover_tries    = 16;   /* places looked at for cover */
    static constexpr f32   settle          = 3.f;  /* wu better a place must be to move on */
    static constexpr f32   rush_reach      = 15.f; /* wu from a flag, nothing else matters */
    static constexpr f32   hill_reach      = 8.f;  /* wu a spot is still in the same hill */
    static constexpr f32   detour_time     = 3.f;  /* s it walks elsewhere after sticking */
    static constexpr f32   there_time      = 2.f;  /* s at one that does not come */
    static constexpr f32   sulk_time       = 30.f; /* s it leaves one alone after */
    static constexpr f32   replan_distance = 2.f;
    static constexpr f32   stall_distance  = .3f;  /* wu in stall_time it calls getting nowhere */
    static constexpr f32   stall_time      = .5f;
    static constexpr f32   careful_time    = 3.f;
    static constexpr f32   replan_time     = 3.f;  /* s before the route is looked up again */
    static constexpr f32   reached         = .5f;  /* wu a point on the way counts as passed */
    static constexpr f32   reached_under   = .31f; /* wu it may still be over the feet */
    static constexpr f32   reached_over    = .6f;
    static constexpr f32   aloft_time      = 4.f;  /* s on a ladder before the way is looked up again */
    static constexpr f32   leap_ahead      = .25f; /* wu short of an edge it jumps at */
    static constexpr f32   ledge_reach     = .8f;  /* wu a dodge looks ahead for floor */
    static constexpr int   max_cuts        = 4;    /* points passed or cut a tick */
    static constexpr f32   stuck_distance  = .5f;
    static constexpr f32   stuck_time      = 2.f;
    static constexpr f32   unstick_time    = .6f; /* s */
    static constexpr f32   keep_near   = 4.f;  /* wu: backs off inside, closes in past keep_far */
    static constexpr f32   keep_far    = 14.f;
    static constexpr f32   melee_range = 1.2f;
    static constexpr f32   melee_cone  = .5f; /* rad off its aim a gunner swings within */
    static constexpr f32   fire_cone   = .12f; /* rad */
    static constexpr f32   view_cos    = .3f;  /* about 70 degrees each side */
    static constexpr f32   hear_range  = 6.f;
    static constexpr f32   camo_sight  = 4.f;

    std::map<u64, brain_t>   m_brains;
    NavMesh                  m_nav;
    std::vector<Vecf3>       m_spots; /*!< Places to roam to, spread over the floors */
    std::vector<hills::hill_t> m_hills;
    f32                      m_clock{0.f};
    BSPItem const*           m_nav_item{nullptr};
    std::vector<NavMesh::hop_t> m_hops; /*!< The teleporters in m_nav */
    u32                      m_flags_revision{0};
    Obstacles                m_obstacles;
    f32                      m_obstacles_in{0.f}; /* s to the next look at what stands about */
    std::optional<time_point> m_last;
};

void alloc_bots(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<Bots>();
}

void ensure_bots(compo::EntityContainer& e, bool multiplayer)
{
    u16 const wanted = multiplayer ? e.subsystem_cast<GameSetup>().bots : u16(0);
    u16       have   = 0;
    e.remove_entity_if([&](compo::Entity const& ent) {
        auto const* info = e.get<PlayerInfo>(ent.id);
        return info && info->bot && ++have > wanted;
    });
    for(u16 i = std::min(have, wanted); i < wanted; i++)
    {
        auto ref = e.create_entity(shared_recipes::player_recipe);
        for(size_t frame = 0; frame < Visibility::type::frame_count_v; frame++)
            e.get_at<Visibility>(ref.id(), frame)->skip_render_for.reset();
        auto& info      = ref.get<PlayerInfo>();
        info.bot        = true;
        info.player_idx = PlayerInfo::bot_idx_base + i;
        info.seat_idx   = 0xFFFE;
        info.name       = fmt::format("Bot {}", i + 1);
        /* Out of play until the game mode finds it a free start point */
        info.spawned = false;
    }
}
