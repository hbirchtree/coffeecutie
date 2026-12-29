#pragma once

#include "squad_brain.h"

#include <coffee/components/subsystem.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <vector>

namespace world {

/*! What a Halo 2/3 script calls an `ai`: a squad, a group of them, one
 * actor's starting location, or an objective's squads */
struct squad_ref_t
{
    enum class kind_t : u8
    {
        none,
        squad,
        group,
        actor,
        objective,
    };

    kind_t kind{kind_t::none};
    i16    index{-1};
    i16    team{-1};     /*!< Halo 3: the fire team within the squad */
    i16    location{-1}; /*!< An actor's */

    /*! The kind is in the top three bits, numbered differently by the games */
    static squad_ref_t of(MapGameEvent::game_t game, u32 raw)
    {
        if(raw == 0xFFFFFFFF)
            return {};
        auto const low  = static_cast<i16>(raw & 0xFFFF);
        auto const high = static_cast<i16>((raw >> 16) & 0x1FFF);
        if(game == MapGameEvent::halo2)
            switch(raw >> 29)
            {
            case 0:
                return {kind_t::squad, low};
            case 2:
                return {kind_t::group, low};
            case 6:
                return {kind_t::actor, high, -1, low};
            default:
                return {};
            }
        switch(raw >> 29)
        {
        case 1:
            return {kind_t::squad, low};
        case 2:
            return {kind_t::group, low};
        case 4:
            return {kind_t::actor, high, static_cast<i16>((raw >> 8) & 0xFF), static_cast<i16>(raw & 0xFF)};
        case 5:
            return {kind_t::objective, low};
        default:
            return {};
        }
    }
};

/*! A Halo 2/3 level's squads. Its loader posts every actor they can have and
 * puts in the world the ones that are ordered; scripts order them, count them
 * and take them away again. The living ones think here */
struct Squads : compo::SubsystemBase
{
    using type = Squads;

    struct squad_t
    {
        i16 group{-1};
        i16 objective{-1};
    };

    /*! An actor as its squad has it, not in the world */
    struct post_t
    {
        i16   squad{-1};
        i16   team{-1};
        i16   location{-1};
        bool  extra{false}; /*!< Past its squad's count: placed only when asked for itself */
        u32   look{0};      /*!< Its loader's own */
        Vecf3 position{};
        Quatf rotation{1.f, 0.f, 0.f, 0.f};
    };

    struct order_t
    {
        i16 squad{-1}, team{-1}, location{-1};
        /*! One already there when its zone was loaded anew */
        struct kept_t
        {
            Vecf3       position{};
            Quatf       rotation{1.f, 0.f, 0.f, 0.f};
            BipedStatus status{};
        };
        std::optional<kept_t> kept{};
    };

    struct actor_t
    {
        order_t from{};
        i16     squad{-1}; /*!< Where it is now: scripts move them */
        u64     entity{0};
    };

    std::vector<squad_t> squads;
    std::vector<i16>     group_parents;
    std::vector<post_t>  posts;
    std::vector<order_t> orders;
    std::vector<actor_t> actors;
    squad_brain_t        brain;

    void start_frame(compo::ContainerProxy&, time_point const& now) override
    {
        f32 const dt = m_last == time_point{} ? 0.f : std::chrono::duration<f32>(now - m_last).count();
        m_last       = now;
        if(m_container && !brain.members.empty())
            brain.think(*m_container, std::min(dt, .1f));
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void attach(compo::EntityContainer& e)
    {
        m_container = &e;
    }

    /*! Another map */
    void clear()
    {
        squads.clear();
        group_parents.clear();
        posts.clear();
        orders.clear();
        actors.clear();
        brain.members.clear();
    }

    /*! The world is built anew around the same level: the living come back */
    void rebuild()
    {
        for(auto const& actor : actors)
            if(auto const* model = alive(actor.entity) ? m_container->get<Model>(actor.entity) : nullptr)
            {
                auto order = actor.from;
                order.kept = {model->position, model->rotation, *m_container->get<BipedStatus>(actor.entity)};
                orders.push_back(order);
            }
        posts.clear();
        actors.clear();
        brain.members.clear();
    }

    post_t const* post_of(order_t const& order) const
    {
        auto const it = std::ranges::find_if(posts, [&](post_t const& post) {
            return post.squad == order.squad && post.team == order.team && post.location == order.location;
        });
        return it != posts.end() ? &*it : nullptr;
    }

    /*! Orders a squad's actors, `limit` of them at most; how many */
    u32 place(squad_ref_t const& ref, std::optional<i32> limit = {})
    {
        u32 placed = 0;
        for(auto const& post : posts)
        {
            if(limit && static_cast<i32>(placed) >= *limit)
                break;
            if(!holds(ref, post.squad, post) || (post.extra && !limit && ref.kind != squad_ref_t::kind_t::actor))
                continue;
            orders.push_back({post.squad, post.team, post.location, {}});
            placed++;
        }
        return placed;
    }

    /*! Its loader put it in the world */
    void join(order_t const& order, squad_member_t const& member)
    {
        actors.push_back({.from = {order.squad, order.team, order.location, {}}, .squad = order.squad, .entity = member.entity});
        brain.members.push_back(member);
    }

    std::vector<u64> living(squad_ref_t const& ref) const
    {
        std::vector<u64> out;
        for(auto const& actor : actors)
            if(holds(ref, actor.squad, actor.from) && alive(actor.entity))
                out.push_back(actor.entity);
        return out;
    }

    /*! The living, and those about to be */
    u32 count(squad_ref_t const& ref) const
    {
        return static_cast<u32>(living(ref).size() + std::ranges::count_if(orders, [&](order_t const& order) {
            return holds(ref, order.squad, order) && post_of(order);
        }));
    }

    /*! All that were ever placed */
    u32 spawned(squad_ref_t const& ref) const
    {
        return static_cast<u32>(
            std::ranges::count_if(actors, [&](actor_t const& actor) { return holds(ref, actor.squad, actor.from); }) +
            std::ranges::count_if(orders, [&](order_t const& order) { return holds(ref, order.squad, order); }));
    }

    /*! Whether any of them has a foe in sight */
    bool fighting(squad_ref_t const& ref) const
    {
        for(u64 const entity : living(ref))
            if(auto const it = std::ranges::find(brain.members, entity, &squad_member_t::entity);
               it != brain.members.end() && it->target)
                return true;
        return false;
    }

    void migrate(squad_ref_t const& from, squad_ref_t const& to)
    {
        if(to.kind != squad_ref_t::kind_t::squad)
            return;
        for(auto& actor : actors)
            if(holds(from, actor.squad, actor.from))
                actor.squad = to.index;
    }

    /*! Has squads work towards another objective */
    void assign(squad_ref_t const& ref, squad_ref_t const& objective)
    {
        if(objective.kind != squad_ref_t::kind_t::objective)
            return;
        for(size_t i = 0; i < squads.size(); i++)
            if(within(ref, static_cast<i16>(i)))
                squads[i].objective = objective.index;
    }

    /*! Off the books, dead or alive; their entities are the caller's to remove */
    std::vector<u64> erase(squad_ref_t const& ref)
    {
        std::vector<u64> out;
        std::erase_if(orders, [&](order_t const& order) { return holds(ref, order.squad, order); });
        std::erase_if(actors, [&](actor_t const& actor) {
            if(!holds(ref, actor.squad, actor.from))
                return false;
            out.push_back(actor.entity);
            return true;
        });
        std::erase_if(brain.members, [&](squad_member_t const& member) { return std::ranges::contains(out, member.entity); });
        return out;
    }

  private:
    compo::EntityContainer* m_container{nullptr};
    time_point              m_last{};

    bool alive(u64 entity) const
    {
        auto const* status = m_container ? m_container->get<BipedStatus>(entity) : nullptr;
        return status && !status->dead && m_container->get<Model>(entity);
    }

    /* Whether a squad is the one meant, or in it */
    bool within(squad_ref_t const& ref, i16 squad) const
    {
        if(squad < 0 || static_cast<size_t>(squad) >= squads.size())
            return false;
        switch(ref.kind)
        {
        case squad_ref_t::kind_t::squad:
        case squad_ref_t::kind_t::actor:
            return squad == ref.index;
        case squad_ref_t::kind_t::objective:
            return squads[static_cast<size_t>(squad)].objective == ref.index;
        case squad_ref_t::kind_t::group: {
            i16 group = squads[static_cast<size_t>(squad)].group;
            for(size_t depth = 0; group >= 0 && depth <= group_parents.size(); depth++)
            {
                if(group == ref.index)
                    return true;
                group = static_cast<size_t>(group) < group_parents.size() ? group_parents[static_cast<size_t>(group)] : i16(-1);
            }
            return false;
        }
        default:
            return false;
        }
    }

    bool holds(squad_ref_t const& ref, i16 squad, auto const& from) const
    {
        if(ref.kind == squad_ref_t::kind_t::actor)
            return from.squad == ref.index && from.team == ref.team && from.location == ref.location;
        return within(ref, squad);
    }
};

} // namespace world
