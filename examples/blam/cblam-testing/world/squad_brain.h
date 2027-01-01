#pragma once

#include "../components.h"
#include "../game_events.h"
#include "../ai/allegiance.h"
#include "../physics.h"
#include "player_spawn.h"

#include <coffee/components/entity_container.h>

#include <glm/gtc/quaternion.hpp>

#include <optional>
#include <random>
#include <vector>

namespace world {

/*! A Halo 2/3 squad's actor, until the actor AI runs them: it turns to the
 * nearest foe it can see, closes in while it is far, and fires its weapon
 * at them in bursts; with none in sight it walks back to its post. Foes
 * are the teams its own is not allied with, as Halo 1's actors take them */
struct squad_member_t
{
    u64                              entity{0};
    GameTag<blam::tag_class_t::weap> weapon{};
    u16                              team{0}; /*!< Halo 2/3's teams number as Halo 1's */
    f32                              fire_in{0.f};
    u8                               burst_left{0};
    u64                              target{0};   /*!< Its foe, 0 = none in sight */
    f32                              look_in{0.f}; /*!< Until it looks for one again */
    std::optional<Vecf3>             post;         /*!< Where it started, and keeps near */
    bool                             walking{false};
    u64                              held{0};      /*!< Its weapon in hand, shots leave its muzzle */
    Vecf3                            muzzle{0.f};  /*!< The weapon's primary trigger, weapon space */
};

/*! A Halo 2/3 level's allegiances: what its scripts ally, besides players
 * with humans. Which teams the Covenant's factions are on differs by game
 * (Halo 3's Brutes are Prophets, its Elites Covenant), so the scripts say */
inline void ally_teams(AllegianceState& allegiance, std::vector<std::pair<u16, u16>> const& scripted)
{
    using team_t = AllegianceState::team_t;
    for(auto const& [a, b] : scripted)
        allegiance.ally(team_t(a), team_t(b));
}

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
    static constexpr f32 engage_range = 6.f;  /*!< wu: closer, it stands and fights */
    static constexpr f32 leash        = 10.f; /*!< wu it strays from its post */
    static constexpr f32 walk_speed   = 1.5f; /*!< wu/s */

    std::vector<squad_member_t> members;
    std::mt19937                random{0x5eed};

    void think(compo::EntityContainer& e, f32 dt)
    {
        /* Who can be fought, and where to aim at them */
        struct foe_t
        {
            u64   entity;
            Vecf3 aim;
            u16   team;
        };
        auto const& allegiance = e.subsystem_cast<AllegianceState>();
        std::vector<foe_t> foes;
        for(auto const& member : members)
            if(auto* status = e.get<BipedStatus>(member.entity))
                status->team = member.team;
        for(auto ent : e.select<PlayerInfo, PlayerCamera>())
        {
            auto const& info = ent.get<PlayerInfo>();
            if(!is_local_seat(info) || !info.mode.physics || dead(e, ent.id()))
                continue;
            foes.push_back({ent.id(), ent.get<PlayerCamera>().camera.position - Vecf3(0.f, 0.f, .1f), player_team});
        }
        for(auto const& member : members)
            if(auto const* model = e.get<Model>(member.entity); model && member.weapon.valid() && !dead(e, member.entity))
                foes.push_back({member.entity, model->position + Vecf3(0.f, 0.f, eye_height), member.team});
        for(auto& member : members)
        {
            auto* model = e.get<Model>(member.entity);
            if(!model || !member.weapon.valid() || dead(e, member.entity))
                continue;
            member.fire_in -= dt;
            member.look_in -= dt;
            if(!member.post)
                member.post = model->position;
            Vecf3 const eye = model->position + Vecf3(0.f, 0.f, eye_height);
            if(member.look_in <= 0.f)
            {
                member.look_in = look_period;
                member.target  = nearest_foe(e, allegiance, member, eye, foes);
            }
            auto const foe = std::ranges::find(foes, member.target, &foe_t::entity);
            Vecf3 const to = foe != foes.end() ? foe->aim - eye : Vecf3{};
            f32 const   d  = glm::length(to);
            /* Toward a far foe, back to its post with none */
            Vecf3 goal = *member.post;
            if(foe != foes.end() && d > engage_range)
                goal = model->position + to;
            else if(foe != foes.end())
                goal = model->position;
            walk(e, member, *model, goal);
            if(foe == foes.end())
            {
                member.burst_left = 0;
                continue;
            }
            if(d > sight_range || d < 1e-3f)
                continue;
            /* Facing its foe, about the vertical */
            model->rotation = glm::angleAxis(std::atan2(to.y, to.x), Vecf3(0.f, 0.f, 1.f));
            model->update_matrix();
            if(member.fire_in > 0.f)
                continue;
            if(member.burst_left == 0)
                member.burst_left = burst_shots;
            fire(e, member, eye, foe->aim);
            member.fire_in = --member.burst_left > 0 ? 1.f / burst_rate : burst_pause;
        }
    }

  private:
    using team_t                       = AllegianceState::team_t;
    static constexpr u16 player_team   = 1;

    static bool dead(compo::EntityContainer& e, u64 id)
    {
        auto const* status = e.get<BipedStatus>(id);
        return status && status->dead;
    }

    /* The nearest foe in range, if nothing stands between */
    template<typename Foes>
    static u64 nearest_foe(
        compo::EntityContainer& e, AllegianceState const& allegiance, squad_member_t const& member, Vecf3 const& eye, Foes const& foes)
    {
        u64 best = 0;
        f32 near = sight_range;
        Vecf3 at{};
        for(auto const& foe : foes)
            if(foe.entity != member.entity && allegiance.hostile(team_t(member.team), team_t(foe.team)))
                if(f32 const d = glm::distance(foe.aim, eye); d < near)
                {
                    near = d;
                    best = foe.entity;
                    at   = foe.aim;
                }
        return best && in_sight(e, member.entity, best, eye, at) ? best : 0;
    }

    /* Strides toward `goal` while it is more than a step away, staying within
     * its leash and off ledges; stops otherwise */
    static void walk(compo::EntityContainer& e, squad_member_t& member, Model const& model, Vecf3 const& goal)
    {
        Vecf3 flat = goal - model.position;
        flat.z     = 0.f;
        f32 const left = glm::length(flat);
        Vecf3     velocity{};
        if(left > .5f)
        {
            Vecf3 const dir  = flat / left;
            Vecf3 const next = model.position + dir * .5f;
            Vecf3       from_post = next - *member.post;
            from_post.z           = 0.f;
            bool const homeward   = glm::distance(goal, *member.post) < .5f;
            if((homeward || glm::length(from_post) < leash) && ground_ahead(e, member.entity, next))
                velocity = dir * walk_speed;
        }
        bool const moving = velocity != Vecf3{};
        if(!moving && !member.walking)
            return;
        member.walking = moving;
        Physics::Event    ev{Physics::Event::Velocity};
        Physics::Velocity stride{.entity_id = member.entity, .velocity = velocity, .preserve_z = true};
        e.subsystem_cast<PhysicsBus>().process(ev, &stride);
    }

    /* Something to stand on just ahead, not a drop */
    static bool ground_ahead(compo::EntityContainer& e, u64 self, Vecf3 const& at)
    {
        Physics::Event   ev{.type = Physics::Event::Raycast};
        Physics::Raycast ray{.from = at + Vecf3(0.f, 0.f, .5f), .to = at - Vecf3(0.f, 0.f, 1.f), .ignore = self};
        e.subsystem_cast<PhysicsBus>().process(ev, &ray);
        return ray.hit;
    }

    static bool in_sight(compo::EntityContainer& e, u64 self, u64 other, Vecf3 const& from, Vecf3 const& to)
    {
        Physics::Event   ev{.type = Physics::Event::Raycast};
        Physics::Raycast ray{.from = from, .to = to, .ignore = self, .ignore_also = other};
        e.subsystem_cast<PhysicsBus>().process(ev, &ray);
        return !ray.hit;
    }

    void fire(compo::EntityContainer& e, squad_member_t const& member, Vecf3 const& eye, Vecf3 const& aim)
    {
        /* From its weapon's muzzle, else just ahead of its eyes */
        auto const* gun  = member.held ? e.get<Model>(member.held) : nullptr;
        Vecf3       from = gun ? Vecf3(gun->transform * Vecf4(member.muzzle, 1.f)) : eye;
        Vecf3       dir  = aim - from;
        if(glm::length(dir) < 1e-3f)
            return;
        dir = glm::normalize(dir);
        if(!gun)
            from += dir * WeaponFireEvent::muzzle_distance;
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
            .position   = from,
            .direction  = dir,
        };
        e.subsystem_cast<GameEventBus>().inject(ev, &shot);
    }
};

} // namespace world
