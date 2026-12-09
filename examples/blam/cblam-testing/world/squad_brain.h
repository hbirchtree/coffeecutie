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

/*! A Halo 2/3 squad's actor, until the actor AI runs them: it turns to a
 * player it can see and fires its weapon at them in bursts */
struct squad_member_t
{
    u64                              entity{0};
    GameTag<blam::tag_class_t::weap> weapon{};
    bool                             hostile{false};
    f32                              fire_in{0.f};
    u8                               burst_left{0};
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

    std::vector<squad_member_t> members;
    std::mt19937                random{0x5eed};

    void think(compo::EntityContainer& e, f32 dt)
    {
        u64   player = 0;
        Vecf3 target{};
        for(auto ent : e.select<PlayerInfo, PlayerCamera>())
        {
            auto const& info = ent.get<PlayerInfo>();
            if(!is_local_seat(info) || !info.mode.physics)
                continue;
            if(auto const* status = e.get<BipedStatus>(ent.id()); status && status->dead)
                continue;
            player = ent.id();
            target = ent.get<PlayerCamera>().camera.position - Vecf3(0.f, 0.f, .1f);
            break;
        }
        if(!player)
            return;
        for(auto& member : members)
        {
            auto* model = e.get<Model>(member.entity);
            if(!member.hostile || !model)
                continue;
            if(auto const* status = e.get<BipedStatus>(member.entity); status && status->dead)
                continue;
            member.fire_in -= dt;
            Vecf3 const eye = model->position + Vecf3(0.f, 0.f, eye_height);
            Vecf3 const to  = target - eye;
            f32 const   d   = glm::length(to);
            if(d > sight_range || d < 1e-3f || !in_sight(e, member.entity, player, eye, target))
            {
                member.burst_left = 0;
                continue;
            }
            /* Facing the player, about the vertical */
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
    static bool in_sight(compo::EntityContainer& e, u64 self, u64 player, Vecf3 const& from, Vecf3 const& to)
    {
        Physics::Event   ev{.type = Physics::Event::Raycast};
        Physics::Raycast ray{.from = from, .to = to, .ignore = self, .ignore_also = player};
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
