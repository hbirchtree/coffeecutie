#pragma once

#include "../components.h"
#include "../game_events.h"
#include "../physics.h"
#include "player_spawn.h"

#include <coffee/components/entity_container.h>

#include <glm/gtc/quaternion.hpp>

#include <random>
#include <vector>

namespace world {

/*! Which side a Halo 2/3 team fights on: humans with the player's own
 * team, the Covenant with the prophets, the Flood, Sentinels and Heretics
 * each alone. Teams of other sides are foes */
inline u8 side_of(u16 team)
{
    switch(team)
    {
    case 1: /* player */
    case 2: /* human */
        return 0;
    case 3: /* covenant */
    case 7: /* prophet */
        return 1;
    default: /* flood, sentinel, heretic, guilty and the rest: their own */
        return static_cast<u8>(team);
    }
}

/*! A Halo 2/3 squad's actor, until the actor AI runs them: it turns to the
 * nearest foe it can see and fires its weapon at them in bursts. Foes are
 * the other sides' actors, and the players unless on the players' side */
struct squad_member_t
{
    u64                              entity{0};
    GameTag<blam::tag_class_t::weap> weapon{};
    u8                               side{0};
    f32                              fire_in{0.f};
    u8                               burst_left{0};
    u64                              target{0};   /*!< Its foe, 0 = none in sight */
    f32                              look_in{0.f}; /*!< Until it looks for one again */
};

struct squad_brain_t
{
    static constexpr f32 sight_range  = 25.f; /*!< wu */
    static constexpr f32 eye_height   = .6f;  /*!< wu above its feet */
    static constexpr f32 burst_rate   = 6.f;  /*!< Shots a second within a burst */
    static constexpr u8  burst_shots  = 3;
    static constexpr f32 burst_pause  = 1.5f; /*!< s between bursts */
    static constexpr f32 power        = .5f;  /*!< Of its weapon's damage, as Halo 1's AI weapons do less */
    static constexpr f32 aim_error    = .03f; /*!< rad its aim wanders */
    static constexpr f32 look_period  = .5f;  /*!< s between looking for a foe */

    std::vector<squad_member_t> members;
    u8                          player_side{0}; /*!< The players' unit's side */
    std::mt19937                random{0x5eed};

    void think(compo::EntityContainer& e, f32 dt)
    {
        /* Who can be fought, and where to aim at them */
        struct foe_t
        {
            u64   entity;
            Vecf3 aim;
            u8    side;
        };
        std::vector<foe_t> foes;
        for(auto ent : e.select<PlayerInfo, PlayerCamera>())
        {
            auto const& info = ent.get<PlayerInfo>();
            if(!is_local_seat(info) || !info.mode.physics || dead(e, ent.id()))
                continue;
            foes.push_back({ent.id(), ent.get<PlayerCamera>().camera.position - Vecf3(0.f, 0.f, .1f), player_side});
        }
        for(auto const& member : members)
            if(auto const* model = e.get<Model>(member.entity); model && member.weapon.valid() && !dead(e, member.entity))
                foes.push_back({member.entity, model->position + Vecf3(0.f, 0.f, eye_height), member.side});
        for(auto& member : members)
        {
            auto* model = e.get<Model>(member.entity);
            if(!model || !member.weapon.valid() || dead(e, member.entity))
                continue;
            member.fire_in -= dt;
            member.look_in -= dt;
            Vecf3 const eye = model->position + Vecf3(0.f, 0.f, eye_height);
            if(member.look_in <= 0.f)
            {
                member.look_in = look_period;
                member.target  = nearest_foe(e, member, eye, foes);
            }
            auto const foe = std::ranges::find(foes, member.target, &foe_t::entity);
            if(foe == foes.end())
            {
                member.burst_left = 0;
                continue;
            }
            Vecf3 const to = foe->aim - eye;
            f32 const   d  = glm::length(to);
            if(d > sight_range || d < 1e-3f)
                continue;
            /* Facing its foe, about the vertical */
            model->rotation = glm::angleAxis(std::atan2(to.y, to.x), Vecf3(0.f, 0.f, 1.f));
            model->update_matrix();
            if(member.fire_in > 0.f)
                continue;
            if(member.burst_left == 0)
                member.burst_left = burst_shots;
            fire(e, member, eye, to / d);
            member.fire_in = --member.burst_left > 0 ? 1.f / burst_rate : burst_pause;
        }
    }

  private:
    static bool dead(compo::EntityContainer& e, u64 id)
    {
        auto const* status = e.get<BipedStatus>(id);
        return status && status->dead;
    }

    /* The nearest of the other side in range, if nothing stands between */
    template<typename Foes>
    static u64 nearest_foe(compo::EntityContainer& e, squad_member_t const& member, Vecf3 const& eye, Foes const& foes)
    {
        u64 best = 0;
        f32 near = sight_range;
        Vecf3 at{};
        for(auto const& foe : foes)
            if(foe.side != member.side && foe.entity != member.entity)
                if(f32 const d = glm::distance(foe.aim, eye); d < near)
                {
                    near = d;
                    best = foe.entity;
                    at   = foe.aim;
                }
        return best && in_sight(e, member.entity, best, eye, at) ? best : 0;
    }

    static bool in_sight(compo::EntityContainer& e, u64 self, u64 other, Vecf3 const& from, Vecf3 const& to)
    {
        Physics::Event   ev{.type = Physics::Event::Raycast};
        Physics::Raycast ray{.from = from, .to = to, .ignore = self, .ignore_also = other};
        e.subsystem_cast<PhysicsBus>().process(ev, &ray);
        return !ray.hit;
    }

    void fire(compo::EntityContainer& e, squad_member_t const& member, Vecf3 const& eye, Vecf3 dir)
    {
        std::uniform_real_distribution<f32> unit(-1.f, 1.f);
        Vecf3 const side = glm::normalize(glm::cross(dir, Vecf3{0.f, 0.f, 1.f}));
        Vecf3 const up   = glm::cross(side, dir);
        dir              = glm::normalize(dir + side * (unit(random) * aim_error) + up * (unit(random) * aim_error));
        GameEvent       ev{.type = GameEvent::WeaponFire};
        WeaponFireEvent shot{
            .id         = member.weapon,
            .shooter    = member.entity,
            .player_idx = ObjectHitEvent::no_player,
            .seed       = static_cast<u32>(random()),
            .power      = power,
            .position   = eye + dir * WeaponFireEvent::muzzle_distance,
            .direction  = dir,
        };
        e.subsystem_cast<GameEventBus>().inject(ev, &shot);
    }
};

} // namespace world
