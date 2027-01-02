#pragma once

#include "caching/caching_item.h"

#include <peripherals/typing/vectors/vector_types.h>

#include <limits>
#include <optional>
#include <span>
#include <vector>

/* The walkable collision surfaces of a BSP section as a graph: a node per
 * surface flat enough to stand on, a link where two share an edge or a
 * step no higher than a knee stands between them. Routes are found over
 * the nodes and pulled tight across the edges they cross */
struct NavMesh
{
    using Vecf3 = typing::vector_types::Vecf3;
    using Vecf2 = typing::vector_types::Vecf2;
    using f32   = libc_types::f32;
    using u32   = libc_types::u32;
    using i32   = libc_types::i32;
    using i64   = libc_types::i64;

    /* The edge crossed into `to`, its ends as seen walking there: in vertices */
    struct link_t
    {
        u32 to;
        u32 left;
        u32 right;

        /* `left` is one of the leaps then, where it is not simply walked */
        static constexpr u32 leap_mark = ~0u;
        bool                 leap() const
        {
            return right == leap_mark;
        }
    };

    /* A way between floors that do not meet: a ladder, a ledge, a gap or a
     * teleporter, by the points gone through, on either floor at its ends */
    struct leap_t
    {
        std::vector<Vecf3> points;
        f32                cost;
    };

    /* A teleporter's pad and its exit */
    struct hop_t
    {
        Vecf3 from;
        Vecf3 to;

        bool operator==(hop_t const&) const = default;
    };

    struct node_t
    {
        Vecf3 center;
        Vecf3 normal;
        f32   d; /* plane: dot(normal, p) == d */
        u32   first_vertex;
        u32   vertex_count;
        u32   first_link;
        u32   link_count;
    };

    std::vector<node_t> nodes;
    std::vector<Vecf3>  vertices;
    std::vector<link_t> links;
    std::vector<leap_t> leaps;

    bool empty() const
    {
        return nodes.empty();
    }

    void clear();
    void build(BSPItem const& item);
    /* What takes a player's legs, for routes that ask for it */
    void add_leaps(BSPItem const& item, std::vector<hop_t> const& hops);

    /* The node under a pair of feet, if any */
    std::optional<u32> locate(Vecf3 const& feet) const;
    /* The nearest floor to stand on for feet off the mesh */
    std::optional<Vecf3> footing(Vecf3 const& feet) const;
    /* Any floor to land on, stepping there */
    bool over_floor(Vecf3 const& feet, f32 drop = max_drop) const;
    /* Which nodes can be got to from the starts, and back from */
    std::vector<bool> joined(std::vector<Vecf3> const& starts) const;

    /* What stands on the floors, for routes to keep clear of */
    struct sphere_t
    {
        Vecf3 center;
        f32   radius;
    };
    void obstruct(std::vector<sphere_t> const& spheres);

    /* Points to walk through from `from` to reach `to`, `to` last; empty
     * when either end is off the mesh or no way joins them. Not `tight`, it
     * is the middle of every edge crossed: for a walker that cuts corners by
     * what it sees, as the floors know nothing of walls standing on them */
    std::vector<Vecf3> route(Vecf3 const& from, Vecf3 const& to, bool tight = true, bool leaping = false) const;

    /* Floor all the way along a straight walk */
    bool floored(Vecf3 const& from, Vecf3 const& to) const;

    /* A world unit is about three metres */
    static constexpr f32 min_normal_z = .7f;  /* a floor: no steeper than 45 degrees */
    static constexpr f32 step_height  = .15f; /* wu a riser may rise and be stepped over */
    static constexpr f32 body_radius  = .25f; /* wu a route keeps off an edge's ends, and the walls they meet */
    static constexpr f32 through_cost = 50.f; /* wu a route goes round to miss an obstacle */
    static constexpr f32 stride       = .5f;  /* wu between the spots a straight walk is tested at */
    static constexpr f32 cell_size    = 4.f;  /* wu, the lookup grid, at the least */
    static constexpr u32 floor_cells  = 8;    /* it gets coarser until floors take fewer than this each */
    static constexpr u32 wide_cells   = 128;  /* a floor over more of them is kept out of the grid */
    static constexpr f32 feet_below   = .25f; /* wu a floor may lie over the feet and still be theirs */
    static constexpr f32 feet_above   = 1.f;  /* wu a floor may lie under the feet */
    static constexpr f32 jump_height  = .5f;  /* wu, short of what a player jumps */
    static constexpr f32 max_gap      = 2.f;  /* wu a running jump clears, short of what it does */
    static constexpr f32 max_drop     = 4.f;  /* wu a ledge is stepped off */
    static constexpr f32 ledge_step   = .45f; /* wu past a ledge it is landed at */
    static constexpr f32 ladder_front = .35f; /* wu off its face a ladder is stood before */
    static constexpr f32 ladder_foot  = .65f; /* wu off it a climb starts, with the room, clear of its frame */
    static constexpr f32 ladder_side  = 1.2f; /* wu from there a floor is stepped off onto */
    static constexpr f32 climb_past   = .3f;  /* wu over a floor a climb aims, to clear its edge */

  private:
    i64 cell_of(f32 x, f32 y) const;
    /* Every node whose bounds reach the cell at a spot */
    template<typename Visit>
    void near(f32 x, f32 y, Visit&& visit) const;
    bool contains(node_t const& node, Vecf2 const& at) const;
    f32  height_at(node_t const& node, Vecf2 const& at) const;
    /* The floors over a spot between two heights, highest first */
    std::vector<std::pair<f32, u32>> floors_at(Vecf2 const& at, f32 low, f32 high) const;

    bool clear_walk(u32 node, Vecf3 const& a, Vecf3 const& b, Vecf3 const& from, Vecf3 const& to) const;

    /* The lookup grid, sorted by key, and the nodes in its cells */
    struct cell_t
    {
        i64 key;
        u32 first;
        u32 count;
    };
    f32                                            m_cell{cell_size};
    std::vector<cell_t>                            m_cells;
    std::vector<u32>                               m_cell_nodes;
    /* Floors as wide as a level: a few, but each in every cell */
    struct wide_t
    {
        u32   node;
        Vecf2 lo, hi; /* in cells */
    };
    std::vector<wide_t>                            m_wide;
    /* route()'s, by node: how far it is, and over which link from where.
     * Kept, as a console's memory has no such piece free for long */
    struct way_t
    {
        f32 cost{std::numeric_limits<f32>::max()};
        u32 link{0};
        u32 from{0};
    };
    mutable std::vector<way_t>                     m_way;
    std::vector<hop_t> m_hops;

    /* Which of the spheres stand on which node, sorted by node */
    struct standing_t
    {
        u32  node;
        u32  sphere;
        auto operator<=>(standing_t const&) const = default;
    };
    std::span<standing_t const> standing_on(u32 node) const;

    std::vector<sphere_t>   m_spheres;
    std::vector<standing_t> m_standing;
};
