#pragma once

#include "ai/nav_mesh.h"
#include "components.h"
#include "loading/blam_files.h"
#include "selected_version.h"

#include <blam/volta/blam_collision.h>
#include <blam/volta/blam_scenario.h>

#include <map>

/* Objects standing on the level's floors, which a nav mesh knows nothing of */
struct Obstacles
{
    using f32 = libc_types::f32;
    using u64 = libc_types::u64;

    /* An object pathfinding sphere the AI walks round */
    struct obstacle_t
    {
        Vecf3 center{};
        f32   radius{0.f};
        u64   entity{0};
    };

    std::vector<obstacle_t> all;

    /* Spheres are found once per tag, so a new map starts over */
    void clear()
    {
        all.clear();
        m_spheres.clear();
    }

    /* Objects' pathfinding spheres, as they stand; `skip` says which entities
     * are none */
    template<typename Proxy, typename Skip>
    void gather(Proxy& p, NavMesh& nav, Skip&& skip)
    {
        all.clear();
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const& magic = files.container.magic;
        blam::tag_index_view<halo_version> index(files.container);
        for(auto ent : p.template select<Model>())
        {
            auto const& model = ent.template get<Model>();
            auto const* tag   = model.origin_object;
            if(!tag || skip(ent.id()) ||
               !(tag->matches(blam::tag_class_t::scen) || tag->matches(blam::tag_class_t::vehi) ||
                 tag->matches(blam::tag_class_t::mach) || tag->matches(blam::tag_class_t::ctrl)))
                continue;
            auto [spheres, fresh] = m_spheres.try_emplace(tag);
            if(fresh)
                if(auto object = tag->template data<blam::scn::object>(magic); object.has_value())
                {
                    auto coll_tag = index.find(object.value()[0].collider.tag_id);
                    if(coll_tag != index.end())
                        if(auto coll = (*coll_tag).template data<blam::coll::header>(magic); coll.has_value())
                            if(auto list = coll.value()[0].pathfinding_spheres.data(magic); list.has_value())
                                for(auto const& s : list.value())
                                    spheres->second.push_back({s.center, s.radius});
                    /* Scenery with none, such as boulders and crates, is kept
                     * clear of by its bounds, which are generous; shrubs
                     * don't collide at all */
                    auto const& o = object.value()[0];
                    if(coll_tag != index.end() && spheres->second.empty() && !tag->matches(blam::tag_class_t::vehi) && o.bound_radius > 0.f)
                        spheres->second.push_back({o.bound_offset, std::min(o.bound_radius, fallback) * .7f});
                }
            for(auto const& [center, radius] : spheres->second)
                all.push_back({
                    .center = Vecf3(model.placed() * Vecf4(center, 1.f)),
                    .radius = radius,
                    .entity = ent.id(),
                });
        }
        std::vector<NavMesh::sphere_t> standing;
        standing.reserve(all.size());
        for(auto const& o : all)
            standing.push_back({o.center, o.radius});
        nav.obstruct(standing);
    }

    /* The obstacle a point stands inside, unless the goal is in it too */
    obstacle_t const* at(Vecf3 const& spot, Vecf3 const& goal, u64 aboard = 0) const
    {
        for(auto const& o : all)
            if(o.entity != aboard && std::abs(o.center.z - spot.z) < o.radius + 1.f &&
               glm::distance(Vecf2(spot), Vecf2(o.center)) < o.radius + body_radius &&
               glm::distance(Vecf2(goal), Vecf2(o.center)) >= o.radius + body_radius)
                return &o;
        return nullptr;
    }

    /* The first object pathfinding sphere a walk from a to b runs into */
    obstacle_t const* on(Vecf3 const& a, Vecf3 const& b, u64 aboard = 0) const
    {
        Vecf2 const      from{a}, to{b};
        Vecf2 const      step = to - from;
        f32 const        len2 = glm::dot(step, step);
        obstacle_t const* first = nullptr;
        f32               along = std::numeric_limits<f32>::max();
        Vecf2 const      low = glm::min(from, to), high = glm::max(from, to);
        for(auto const& o : all)
        {
            /* Most are nowhere near */
            f32 const wide = o.radius + body_radius;
            if(o.center.x + wide < low.x || o.center.x - wide > high.x || o.center.y + wide < low.y ||
               o.center.y - wide > high.y)
                continue;
            if(o.entity == aboard || o.center.z + o.radius < std::min(a.z, b.z) - .5f ||
               o.center.z - o.radius > std::max(a.z, b.z) + 1.5f)
                continue;
            Vecf2 const c{o.center};
            f32 const   t = len2 > 0.f ? std::clamp(glm::dot(c - from, step) / len2, 0.f, 1.f) : 0.f;
            f32 const   reach = wide * wide;
            auto const  inside = [&](Vecf2 const& spot) { return glm::dot(spot - c, spot - c) < reach; };
            /* Already inside one, or going into one: only what lies
             * between counts */
            if(t >= along || !inside(from + step * t) || inside(from) || inside(to))
                continue;
            along = t;
            first = &o;
        }
        return first;
    }

    /* A flat way `to` from a spot, bent round an obstacle just ahead, on the
     * side nearer its way unless told the other */
    Vecf3 round(Vecf3 const& spot, Vecf3 to, Vecf3 const& goal, bool other, u64 aboard = 0) const
    {
        if(glm::dot(to, to) > 1e-6f)
            if(auto const* o = on(spot, spot + glm::normalize(to) * std::min(glm::length(to), ahead), aboard))
            {
                Vecf3 off = spot - o->center;
                off.z     = 0.f;
                Vecf3 const round = glm::cross(Vecf3{0, 0, 1}, glm::normalize(off));
                bool const  left  = (glm::dot(round, to) >= 0.f) != other;
                to                = (left ? round : -round) * glm::length(to);
            }
        /* Standing in one, it edges out as it goes */
        if(auto const* o = at(spot, goal, aboard); o && glm::dot(to, to) > 1e-6f)
        {
            Vecf3 out = spot - o->center;
            out.z     = 0.f;
            if(glm::dot(out, out) > 1e-6f)
                to = glm::normalize(glm::normalize(to) + glm::normalize(out)) * glm::length(to);
        }
        return to;
    }

    static constexpr f32 body_radius = .3f; /* wu either side of a walking body */
    static constexpr f32 ahead       = 2.f; /* wu ahead obstacles are steered round */
    static constexpr f32 fallback    = 3.f; /* wu, the most an object's bounds count for */

  private:
    std::map<blam::tag_t const*, std::vector<NavMesh::sphere_t>> m_spheres;
};
