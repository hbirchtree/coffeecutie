#include "ai/nav_mesh.h"

#include <blam/volta/blam_bsp_structures.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <utility>

using namespace typing::vector_types;
using libc_types::f32;
using libc_types::i32;
using libc_types::i64;
using libc_types::u32;

namespace {

constexpr u32 max_edges = 32; /* round a surface */

/* The edges round a surface, in walking order; false if the data loops */
template<typename Visit>
bool walk_edges(
    Span<blam::collision::surface const> surfaces,
    Span<blam::collision::edge const>    edges,
    i32                                  si,
    Visit&&                              visit)
{
    i32 const first = surfaces[si].first_edge;
    i32       e     = first;
    for(u32 n = 0; n < max_edges; n++)
    {
        if(e < 0 || static_cast<size_t>(e) >= edges.size())
            return false;
        auto const& edge = edges[e];
        visit(e, edge);
        e = edge.left_surface == si ? edge.forward_edge : edge.reverse_edge;
        if(e == first)
            return true;
    }
    return false;
}

Vecf3 vertex_of(Span<blam::collision::vertex const> vertices, i32 i)
{
    return i >= 0 && static_cast<size_t>(i) < vertices.size() ? vertices[i].point : Vecf3{};
}

/* The side of a portal end: left of the way across, or right */
bool left_of(Vecf3 const& from, Vecf3 const& to, Vecf3 const& point)
{
    Vecf2 const dir{to.x - from.x, to.y - from.y};
    Vecf2 const off{point.x - from.x, point.y - from.y};
    return dir.x * off.y - dir.y * off.x >= 0.f;
}

/* Whether a line goes through a flat polygon */
bool pierces(std::vector<Vecf3> const& corners, Vecf3 const& a, Vecf3 const& b)
{
    Vecf3 const normal = glm::cross(corners[1] - corners[0], corners[2] - corners[0]);
    f32 const   from = glm::dot(normal, a - corners[0]), to = glm::dot(normal, b - corners[0]);
    if((from >= 0.f) == (to >= 0.f))
        return false;
    Vecf3 const at   = glm::mix(a, b, from / (from - to));
    bool        left = false, right = false;
    for(size_t i = 0; i < corners.size(); i++)
    {
        Vecf3 const& c   = corners[i];
        f32 const    side = glm::dot(normal, glm::cross(corners[(i + 1) % corners.size()] - c, at - c));
        left  = left || side > 0.f;
        right = right || side < 0.f;
    }
    return !(left && right);
}

f32 cross2(Vecf3 const& a, Vecf3 const& b, Vecf3 const& c)
{
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

} // namespace

template<typename Visit>
void NavMesh::near(f32 x, f32 y, Visit&& visit) const
{
    auto const key = cell_of(x, y);
    auto const it  = std::lower_bound(
        m_cells.begin(), m_cells.end(), key, [](cell_t const& c, i64 k) { return c.key < k; });
    if(it != m_cells.end() && it->key == key)
        for(u32 i = 0; i < it->count; i++)
            visit(m_cell_nodes[it->first + i]);
    Vecf2 const at{std::floor(x / m_cell), std::floor(y / m_cell)};
    for(auto const& wide : m_wide)
        if(glm::all(glm::lessThanEqual(wide.lo, at)) && glm::all(glm::lessThanEqual(at, wide.hi)))
            visit(wide.node);
}

void NavMesh::clear()
{
    nodes.clear();
    vertices.clear();
    links.clear();
    leaps.clear();
    m_hops.clear();
    m_cells.clear();
    m_cell_nodes.clear();
    m_wide.clear();
    m_way.clear();
    m_standing.clear();
}

void NavMesh::obstruct(std::vector<sphere_t> const& spheres)
{
    m_spheres = spheres;
    m_standing.clear();
    for(u32 i = 0; i < m_spheres.size(); i++)
    {
        auto const& s     = m_spheres[i];
        auto const  first = m_standing.size();
        for(f32 y = std::floor((s.center.y - s.radius) / m_cell); y <= std::floor((s.center.y + s.radius) / m_cell); y++)
            for(f32 x = std::floor((s.center.x - s.radius) / m_cell); x <= std::floor((s.center.x + s.radius) / m_cell);
                x++)
                near(x * m_cell, y * m_cell, [&](u32 n) {
                    if(std::abs(height_at(nodes[n], Vecf2(s.center)) - s.center.z) >= s.radius + 1.f)
                        return;
                    m_standing.push_back({n, i});
                });
        /* Once for a floor over several cells */
        std::sort(m_standing.begin() + first, m_standing.end());
        m_standing.erase(std::unique(m_standing.begin() + first, m_standing.end()), m_standing.end());
    }
    std::sort(m_standing.begin(), m_standing.end());
}

std::span<NavMesh::standing_t const> NavMesh::standing_on(u32 node) const
{
    auto const on = std::ranges::equal_range(m_standing, node, {}, &standing_t::node);
    return {on.begin(), on.end()};
}

/* A walk across a node past what stands there, save what it starts or ends in */
bool NavMesh::clear_walk(u32 node, Vecf3 const& a, Vecf3 const& b, Vecf3 const& from, Vecf3 const& to) const
{
    for(auto const& on : standing_on(node))
    {
        auto const& s = m_spheres[on.sphere];
        Vecf2 const c{s.center};
        f32 const   reach = s.radius + body_radius;
        if(glm::distance(Vecf2(from), c) < reach || glm::distance(Vecf2(to), c) < reach)
            continue;
        Vecf2 const step = Vecf2(b) - Vecf2(a);
        f32 const   len2 = glm::dot(step, step);
        f32 const   t    = len2 > 0.f ? std::clamp(glm::dot(c - Vecf2(a), step) / len2, 0.f, 1.f) : 0.f;
        if(glm::distance(Vecf2(a) + step * t, c) < reach)
            return false;
    }
    return true;
}

void NavMesh::build(BSPItem const& item)
{
    clear();
    auto const& surfaces = item.coll_surfaces;
    auto const& edges    = item.coll_edges;
    auto const& verts    = item.coll_vertices;
    if(surfaces.empty() || edges.empty() || verts.empty())
        return;

    /* A surface's polygon, one at a time: together they are more than a
     * GameCube holds */
    struct polygon_t
    {
        std::array<i32, max_edges> vertex, edge;
        u32                        count{0};
        Vecf3                      normal{}, center{};
        f32                        z_min{0.f}, z_max{0.f};
    };
    auto const polygon_of = [&](i32 si, polygon_t& poly) {
        poly.count    = 0;
        bool const ok = walk_edges(surfaces, edges, si, [&](i32 e, blam::collision::edge const& edge) {
            poly.edge[poly.count]     = e;
            poly.vertex[poly.count++] = edge.left_surface == si ? edge.start_vertex : edge.end_vertex;
        });
        if(!ok || poly.count < 3)
            return false;
        Vecf3 normal{};
        Vecf3 center{};
        poly.z_min = std::numeric_limits<f32>::max();
        poly.z_max = std::numeric_limits<f32>::lowest();
        for(u32 i = 0; i < poly.count; i++)
        {
            Vecf3 const a = vertex_of(verts, poly.vertex[i]);
            Vecf3 const b = vertex_of(verts, poly.vertex[(i + 1) % poly.count]);
            normal.x += (a.y - b.y) * (a.z + b.z);
            normal.y += (a.z - b.z) * (a.x + b.x);
            normal.z += (a.x - b.x) * (a.y + b.y);
            center += a;
            poly.z_min = std::min(poly.z_min, a.z);
            poly.z_max = std::max(poly.z_max, a.z);
        }
        f32 const len = glm::length(normal);
        if(len < 1e-8f)
            return false;
        poly.normal = normal / len;
        poly.center = center / static_cast<f32>(poly.count);
        return true;
    };

    std::vector<i32> node_of(surfaces.size(), -1);
    std::vector<u32> risers; /* low enough to step over */
    polygon_t        poly;
    /* Counted first: grown, the lists would take twice their size */
    u32 floors = 0, corners = 0;
    for(u32 si = 0; si < surfaces.size(); si++)
        if(polygon_of(static_cast<i32>(si), poly) && poly.normal.z >= min_normal_z)
        {
            floors++;
            corners += poly.count;
        }
    nodes.reserve(floors);
    vertices.reserve(corners);
    for(u32 si = 0; si < surfaces.size(); si++)
    {
        if(!polygon_of(static_cast<i32>(si), poly))
            continue;
        if(poly.normal.z < min_normal_z)
        {
            if(std::abs(poly.normal.z) <= .5f && poly.z_max - poly.z_min <= step_height)
                risers.push_back(si);
            continue;
        }
        node_of[si] = static_cast<i32>(nodes.size());
        nodes.push_back(node_t{
            .center       = poly.center,
            .normal       = poly.normal,
            .d            = glm::dot(poly.normal, poly.center),
            .first_vertex = static_cast<u32>(vertices.size()),
            .vertex_count = poly.count,
        });
        for(u32 i = 0; i < poly.count; i++)
            vertices.push_back(vertex_of(verts, poly.vertex[i]));
    }

    /* Every way from a floor to the next, over the edge a to b of `side` */
    auto const each_link = [&](auto&& visit) {
        auto const floor_at = [&](i32 surface) {
            return surface >= 0 && static_cast<size_t>(surface) < surfaces.size() ? node_of[surface] : -1;
        };
        auto const link = [&](i32 from, i32 to, i32 side, blam::collision::edge const& edge) {
            if(from >= 0 && to >= 0 && from != to)
                visit(from, to, side, vertex_of(verts, edge.start_vertex), vertex_of(verts, edge.end_vertex));
        };
        for(auto const& edge : edges)
        {
            i32 const left = floor_at(edge.left_surface), right = floor_at(edge.right_surface);
            link(left, right, left, edge);
            link(right, left, right, edge);
        }
        /* A low riser joins the floors on either side of it */
        for(u32 si : risers)
        {
            polygon_of(static_cast<i32>(si), poly);
            auto const across = [&](u32 i) {
                auto const& edge = edges[poly.edge[i]];
                return floor_at(edge.left_surface == static_cast<i32>(si) ? edge.right_surface : edge.left_surface);
            };
            for(u32 i = 0; i < poly.count; i++)
                for(u32 j = 0; j < poly.count; j++)
                    link(across(i), across(j), across(j), edges[poly.edge[j]]);
        }
    };
    /* Room for each node's, then those of them that lead somewhere new */
    each_link([&](i32 from, i32, i32, Vecf3 const&, Vecf3 const&) { nodes[from].link_count++; });
    u32 room = 0;
    for(auto& node : nodes)
    {
        node.first_link = room;
        room += std::exchange(node.link_count, 0);
    }
    links.resize(room);
    each_link([&](i32 from, i32 to, i32 side, Vecf3 const& a, Vecf3 const& b) {
        auto&      node  = nodes[from];
        auto const begin = links.begin() + node.first_link, end = begin + node.link_count;
        if(std::any_of(begin, end, [to](link_t const& l) { return l.to == static_cast<u32>(to); }))
            return;
        auto const corner = [&](Vecf3 const& at) {
            auto const first = vertices.begin() + nodes[side].first_vertex;
            return static_cast<u32>(std::find(first, first + nodes[side].vertex_count, at) - vertices.begin());
        };
        bool const a_left = left_of(node.center, nodes[to].center, a);
        *end              = {.to = static_cast<u32>(to), .left = corner(a_left ? a : b), .right = corner(a_left ? b : a)};
        node.link_count++;
    });
    room = 0;
    for(auto& node : nodes)
    {
        std::copy_n(links.begin() + node.first_link, node.link_count, links.begin() + room);
        node.first_link = room;
        room += node.link_count;
    }
    links.resize(room);
    links.shrink_to_fit();

    /* The grid, by each node's footprint */
    auto const each_cell = [this](auto&& visit, auto&& visit_wide) {
        for(u32 n = 0; n < nodes.size(); n++)
        {
            auto const& node = nodes[n];
            Vecf2       lo{std::numeric_limits<f32>::max()}, hi{std::numeric_limits<f32>::lowest()};
            for(u32 i = 0; i < node.vertex_count; i++)
            {
                auto const& v = vertices[node.first_vertex + i];
                lo            = glm::min(lo, Vecf2{v.x, v.y});
                hi            = glm::max(hi, Vecf2{v.x, v.y});
            }
            lo = glm::floor(lo / m_cell);
            hi = glm::floor(hi / m_cell);
            if((hi.x - lo.x + 1.f) * (hi.y - lo.y + 1.f) > wide_cells)
            {
                visit_wide(wide_t{.node = n, .lo = lo, .hi = hi});
                continue;
            }
            for(f32 y = lo.y; y <= hi.y; y++)
                for(f32 x = lo.x; x <= hi.x; x++)
                    visit(cell_of(x * m_cell, y * m_cell), n);
        }
    };
    size_t placed = 0;
    for(m_cell = cell_size;; m_cell *= 2.f)
    {
        placed = 0;
        each_cell([&placed](i64, u32) { placed++; }, [](wide_t const&) {});
        if(placed <= nodes.size() * floor_cells)
            break;
    }
    each_cell([](i64, u32) {}, [this](wide_t const& wide) { m_wide.push_back(wide); });
    std::vector<std::pair<i64, u32>> by_cell;
    by_cell.reserve(placed);
    each_cell([&by_cell](i64 key, u32 n) { by_cell.emplace_back(key, n); }, [](wide_t const&) {});
    std::sort(by_cell.begin(), by_cell.end());
    m_cell_nodes.reserve(placed);
    for(auto const& [key, n] : by_cell)
    {
        if(m_cells.empty() || m_cells.back().key != key)
            m_cells.push_back({.key = key, .first = static_cast<u32>(m_cell_nodes.size()), .count = 0});
        m_cells.back().count++;
        m_cell_nodes.push_back(n);
    }
    m_cells.shrink_to_fit();
    m_way.reserve(nodes.size());
}

void NavMesh::add_leaps(BSPItem const& item, std::vector<hop_t> const& hops)
{
    std::vector<std::vector<link_t>> per_node(nodes.size());
    for(u32 n = 0; n < nodes.size(); n++)
        per_node[n].assign(links.begin() + nodes[n].first_link, links.begin() + nodes[n].first_link + nodes[n].link_count);
    auto const leap = [&](u32 from, u32 to, std::vector<Vecf3> points, f32 cost) {
        if(from == to)
            return;
        auto it = std::ranges::find(per_node[from], to, &link_t::to);
        if(it != per_node[from].end() && (!it->leap() || leaps[it->left].cost <= cost))
            return;
        if(it == per_node[from].end())
            it = per_node[from].insert(it, link_t{.to = to});
        it->left  = static_cast<u32>(leaps.size());
        it->right = link_t::leap_mark;
        leaps.push_back({std::move(points), cost});
    };
    auto const corners_of = [&item](u32 si) {
        std::vector<Vecf3> corners;
        bool const         whole =
            walk_edges(item.coll_surfaces, item.coll_edges, static_cast<i32>(si), [&](i32, blam::collision::edge const& edge) {
                corners.push_back(vertex_of(
                    item.coll_vertices, edge.left_surface == static_cast<i32>(si) ? edge.start_vertex : edge.end_vertex));
            });
        return whole && corners.size() > 2 ? corners : std::vector<Vecf3>{};
    };
    /* Sheets such as window panes, which the solid tree leaves out */
    using surface_t = blam::collision::surface;
    std::vector<std::vector<Vecf3>> sheets;
    for(u32 si = 0; si < item.coll_surfaces.size(); si++)
        if(auto const flags = item.coll_surfaces[si].flags; (flags & surface_t::two_sided) && !(flags & surface_t::climbable))
            if(auto corners = corners_of(si); !corners.empty())
                sheets.push_back(std::move(corners));
    /* Room for a body to pass, from the knee to the head */
    auto const clear = [&](Vecf3 a, Vecf3 b, f32 lift = 0.f) {
        for(f32 const height : {.2f, .45f, .65f})
        {
            Vecf3 const up{0.f, 0.f, height + lift};
            if(item.raycast(a + up, b + up) ||
               std::ranges::any_of(sheets, [&](auto const& sheet) { return pierces(sheet, a + up, b + up); }))
                return false;
        }
        return true;
    };

    /* Ledges: off a floor's edge onto what lies below, and back up if low */
    for(u32 n = 0; n < nodes.size(); n++)
    {
        auto const node = nodes[n];
        for(u32 i = 0; i < node.vertex_count; i++)
        {
            Vecf3 const a    = vertices[node.first_vertex + i];
            Vecf3 const b    = vertices[node.first_vertex + (i + 1) % node.vertex_count];
            Vecf2 const side = Vecf2(b) - Vecf2(a);
            f32 const   len  = glm::length(side);
            if(len < body_radius)
                continue;
            Vecf2 out = Vecf2{side.y, -side.x} / len;
            if(glm::dot(out, Vecf2(a) - Vecf2(node.center)) < 0.f)
                out = -out;
            u32 const samples = std::clamp(static_cast<u32>(len / 2.f), 1u, 4u);
            for(u32 s = 0; s < samples; s++)
            {
                Vecf3 const edge  = glm::mix(a, b, (static_cast<f32>(s) + .5f) / samples);
                Vecf3 const over  = edge + Vecf3(out * ledge_step, 0.f);
                auto const  below = floors_at(Vecf2(over), edge.z - max_drop, edge.z + step_height);
                Vecf3 const back  = edge - Vecf3(out * ledge_step * .5f, 0.f);
                /* A gap a running jump clears onto a floor about as high */
                if(below.empty() || edge.z - below.front().first > jump_height)
                    for(f32 gap = ledge_step; gap <= max_gap; gap += body_radius)
                    {
                        Vecf2 const far = Vecf2(edge) + out * gap, in = far + out * ledge_step;
                        auto const  there = floors_at(far, edge.z - jump_height, edge.z + jump_height);
                        if(there.empty())
                            continue;
                        auto const on = floors_at(in, there.front().first - step_height, there.front().first + step_height);
                        Vecf3 const high{Vecf2(back), std::max(edge.z, there.front().first)};
                        if(Vecf3 const land{in, high.z}; !on.empty() && clear(high, land) && clear(high, land, jump_height))
                            leap(n, on.front().second, {edge, Vecf3(in, on.front().first)}, gap + 4.f);
                        break;
                    }
                if(below.empty() || below.front().second == n)
                    continue;
                auto const [z, to] = below.front();
                f32 const   drop   = edge.z - z;
                Vecf3 const land{Vecf2(over), z};
                if(!clear(back, over) ||
                   item.raycast(over + Vecf3{0.f, 0.f, .2f}, land + Vecf3{0.f, 0.f, .05f}))
                    continue;
                f32 const cost = ledge_step + std::max(drop, 0.f) + 1.f;
                leap(n, to, {edge, land}, cost);
                if(drop <= jump_height)
                    leap(to, n, {land, back}, cost);
            }
        }
    }

    /* Ladders: the climbable faces over one another, as columns */
    struct ladder_t
    {
        Vecf2 center;
        Vecf2 out;
        f32   low, high;
    };
    std::vector<ladder_t> ladders;
    for(u32 si = 0; si < item.coll_surfaces.size(); si++)
    {
        auto const corners = item.coll_surfaces[si].flags & surface_t::climbable ? corners_of(si) : std::vector<Vecf3>{};
        if(corners.empty())
            continue;
        Vecf3 lo = corners[0], hi = corners[0];
        for(auto const& c : corners)
        {
            lo = glm::min(lo, c);
            hi = glm::max(hi, c);
        }
        Vecf3 const normal = glm::cross(corners[1] - corners[0], corners[2] - corners[0]);
        if(glm::length(Vecf2(normal)) < 1e-6f || std::abs(normal.z) > glm::length(Vecf2(normal)))
            continue;
        ladder_t face{Vecf2(lo + hi) * .5f, glm::normalize(Vecf2(normal)), lo.z, hi.z};
        /* Whatever it touches joins it */
        for(auto it = ladders.begin(); it != ladders.end();)
            if(glm::distance(it->center, face.center) < ladder_front && std::abs(glm::dot(it->out, face.out)) > .9f &&
               it->low < face.high + step_height && it->high > face.low - step_height)
            {
                face.low  = std::min(face.low, it->low);
                face.high = std::max(face.high, it->high);
                it        = ladders.erase(it);
            } else
                ++it;
        ladders.push_back(face);
    }
    struct stop_t
    {
        f32   away;
        u32   node;
        Vecf3 at;
    };
    for(auto const& ladder : ladders)
        for(f32 const facing : {1.f, -1.f})
        {
            Vecf2 const front = ladder.center + ladder.out * facing * ladder_front;
            auto const  foot  = floors_at(front, ladder.low - jump_height, ladder.low + jump_height);
            if(foot.empty())
                continue;
            Vecf3 const base{front, foot.front().first};
            Vecf3       start = base;
            u32         stand = foot.front().second;
            Vecf2 const off   = ladder.center + ladder.out * facing * ladder_foot;
            if(auto const wide = floors_at(off, base.z - step_height, base.z + step_height);
               !wide.empty() && clear(base, Vecf3(off, wide.front().first)))
            {
                start = Vecf3(off, wide.front().first);
                stand = wide.front().second;
            }
            f32 const   behind = std::atan2(-ladder.out.y * facing, -ladder.out.x * facing);
            /* The floors along it, each where it is nearest, straight on first */
            std::vector<stop_t> stops;
            for(f32 away = body_radius; away <= ladder_side; away += body_radius)
                for(i32 way = 0; way < 16; way++)
                {
                    f32 const   turn  = glm::two_pi<f32>() / 16.f * static_cast<f32>((way + 1) / 2);
                    f32 const   angle = behind + (way % 2 ? turn : -turn);
                    Vecf2 const at    = front + Vecf2{std::cos(angle), std::sin(angle)} * away;
                    for(auto const& [z, node] : floors_at(at, base.z + jump_height, ladder.high + step_height * 2.f))
                        if(std::ranges::none_of(stops, [z = z](stop_t const& s) { return std::abs(s.at.z - z) < jump_height; }) &&
                           clear(Vecf3(front, z), Vecf3(at, z)))
                            stops.push_back({away, node, Vecf3(at, z)});
                }
            for(auto const& stop : stops)
            {
                f32 const   rise = stop.at.z - base.z;
                Vecf3 const into{ladder.center - ladder.out * facing * step_height, stop.at.z + climb_past};
                leap(stand, stop.node, {start, into, stop.at}, rise * 1.5f + 1.f);
                if(rise <= max_drop)
                    leap(stop.node, foot.front().second, {stop.at, base}, rise + 1.f);
                /* On up from a floor along the way */
                for(auto const& next : stops)
                    if(next.at.z > stop.at.z)
                        leap(stop.node, next.node,
                             {stop.at, Vecf3(Vecf2(into), next.at.z + climb_past), next.at},
                             (next.at.z - stop.at.z) * 1.5f + 1.f);
            }
        }

    for(auto const& hop : hops)
        if(auto const from = locate(hop.from), to = locate(hop.to); from && to)
        {
            leap(*from, *to, {hop.from, hop.to}, 1.f);
            m_hops.push_back(hop);
        }

    links.clear();
    for(u32 n = 0; n < nodes.size(); n++)
    {
        nodes[n].first_link = static_cast<u32>(links.size());
        nodes[n].link_count = static_cast<u32>(per_node[n].size());
        links.insert(links.end(), per_node[n].begin(), per_node[n].end());
    }
}

std::vector<bool> NavMesh::joined(std::vector<Vecf3> const& starts) const
{
    std::vector<std::vector<u32>> back(nodes.size());
    for(u32 n = 0; n < nodes.size(); n++)
        for(u32 l = nodes[n].first_link; l < nodes[n].first_link + nodes[n].link_count; l++)
            back[links[l].to].push_back(n);
    auto const flood = [&](auto&& next) {
        std::vector<bool> seen(nodes.size());
        std::vector<u32>  open;
        auto const        visit = [&](u32 n) {
            if(!seen[n])
                open.push_back(n);
            seen[n] = true;
        };
        for(auto const& start : starts)
            if(auto const n = locate(start))
                visit(*n);
        while(!open.empty())
        {
            u32 const n = open.back();
            open.pop_back();
            next(n, visit);
        }
        return seen;
    };
    auto       out  = flood([&](u32 n, auto&& visit) {
        for(u32 l = nodes[n].first_link; l < nodes[n].first_link + nodes[n].link_count; l++)
            visit(links[l].to);
    });
    auto const home = flood([&](u32 n, auto&& visit) {
        for(u32 from : back[n])
            visit(from);
    });
    for(size_t n = 0; n < out.size(); n++)
        out[n] = out[n] && home[n];
    return out;
}

std::vector<std::pair<f32, u32>> NavMesh::floors_at(Vecf2 const& at, f32 low, f32 high) const
{
    std::vector<std::pair<f32, u32>> out;
    near(at.x, at.y, [&](u32 n) {
        if(contains(nodes[n], at))
            if(f32 const z = height_at(nodes[n], at); z >= low && z <= high)
                out.push_back({z, n});
    });
    std::ranges::sort(out, std::greater{});
    return out;
}

std::optional<Vecf3> NavMesh::footing(Vecf3 const& feet) const
{
    for(f32 const away : {0.f, .3f, .6f, 1.f, 1.5f})
        for(u32 way = 0; way < 8; way++)
        {
            f32 const  angle  = glm::two_pi<f32>() * static_cast<f32>(way) / 8.f;
            Vecf2 const at    = Vecf2(feet) + Vecf2{std::cos(angle), std::sin(angle)} * away;
            auto const floors = floors_at(at, feet.z - feet_above, feet.z + jump_height);
            if(!floors.empty())
                return Vecf3(at, floors.front().first);
        }
    return std::nullopt;
}

bool NavMesh::over_floor(Vecf3 const& feet, f32 drop) const
{
    return !floors_at(Vecf2(feet), feet.z - drop, feet.z + jump_height).empty();
}

i64 NavMesh::cell_of(f32 x, f32 y) const
{
    i64 const cx = static_cast<i64>(std::floor(x / m_cell));
    i64 const cy = static_cast<i64>(std::floor(y / m_cell));
    return (cx << 32) ^ (cy & 0xffffffff);
}

bool NavMesh::contains(node_t const& node, Vecf2 const& at) const
{
    bool inside = false;
    for(u32 i = 0, j = node.vertex_count - 1; i < node.vertex_count; j = i++)
    {
        auto const& a = vertices[node.first_vertex + i];
        auto const& b = vertices[node.first_vertex + j];
        if((a.y > at.y) != (b.y > at.y) && at.x < (b.x - a.x) * (at.y - a.y) / (b.y - a.y) + a.x)
            inside = !inside;
    }
    return inside;
}

f32 NavMesh::height_at(node_t const& node, Vecf2 const& at) const
{
    return (node.d - node.normal.x * at.x - node.normal.y * at.y) / node.normal.z;
}

std::optional<u32> NavMesh::locate(Vecf3 const& feet) const
{
    Vecf2 const        at{feet.x, feet.y};
    std::optional<u32> best;
    f32                nearest = std::numeric_limits<f32>::max();
    near(feet.x, feet.y, [&](u32 n) {
        auto const& node = nodes[n];
        if(!contains(node, at))
            return;
        f32 const dz = feet.z - height_at(node, at);
        if(dz < -feet_below || dz > feet_above)
            return;
        if(std::abs(dz) < nearest)
        {
            nearest = std::abs(dz);
            best    = n;
        }
    });
    return best;
}

bool NavMesh::floored(Vecf3 const& from, Vecf3 const& to) const
{
    Vecf2 const way   = Vecf2(to) - Vecf2(from);
    u32 const   steps = static_cast<u32>(glm::length(way) / stride) + 1;
    Vecf3       feet  = from;
    for(u32 i = 1; i <= steps; i++)
    {
        feet = Vecf3(Vecf2(from) + way * (static_cast<f32>(i) / steps), feet.z);
        /* Uphill the next floor is over the feet, up to the steepest slope */
        auto node = locate(feet + Vecf3{0.f, 0.f, stride});
        if(!node)
            return false;
        feet.z = height_at(nodes[*node], Vecf2(feet));
    }
    /* Not on the floor over or under the one it leads to */
    return std::abs(feet.z - to.z) < feet_above;
}

std::vector<Vecf3> NavMesh::route(Vecf3 const& from, Vecf3 const& to, bool tight, bool leaping) const
{
    auto const start = locate(from);
    auto const goal  = locate(to);
    if(!start || !goal)
        return {};
    if(*start == *goal)
        return {to};

    /* The least there is to go, a teleporter on the way or not */
    f32 out_to_goal = std::numeric_limits<f32>::max();
    for(auto const& hop : m_hops)
        out_to_goal = std::min(out_to_goal, glm::distance(hop.to, to));
    auto const ahead = [&](Vecf3 const& p) {
        f32 least = glm::distance(p, to);
        if(leaping)
            for(auto const& hop : m_hops)
                least = std::min(least, glm::distance(p, hop.from) + out_to_goal);
        return least;
    };

    /* A* over the nodes, each reached at the middle of the edge crossed */
    struct open_t
    {
        f32 f;
        u32 node;
        bool operator>(open_t const& o) const
        {
            return f > o.f;
        }
    };
    std::priority_queue<open_t, std::vector<open_t>, std::greater<>> open;
    m_way.assign(nodes.size(), way_t{});
    /* Where a node was entered */
    auto const at = [&](u32 node) {
        if(node == *start)
            return from;
        auto const& link = links[m_way[node].link];
        return link.leap() ? leaps[link.left].points.back() : (vertices[link.left] + vertices[link.right]) * .5f;
    };
    m_way[*start].cost = 0.f;
    open.push({ahead(from), *start});
    bool found = false;
    while(!open.empty())
    {
        auto const [f, node] = open.top();
        open.pop();
        if(node == *goal)
        {
            found = true;
            break;
        }
        /* Reached more cheaply since it was queued */
        Vecf3 const here = at(node);
        if(f > m_way[node].cost + ahead(here) + 1e-3f)
            continue;
        auto const& n = nodes[node];
        for(u32 l = n.first_link; l < n.first_link + n.link_count; l++)
        {
            auto const& link = links[l];
            if(link.leap() && !leaping)
                continue;
            Vecf3 const mid  = link.leap() ? leaps[link.left].points.front() : (vertices[link.left] + vertices[link.right]) * .5f;
            f32 const   past = m_way[node].cost + glm::distance(here, mid);
            /* Through something standing there only for want of a way round */
            f32 const   g = past + (clear_walk(node, here, mid, from, to) ? 0.f : through_cost) +
                              (link.leap() ? leaps[link.left].cost : 0.f);
            if(m_way[link.to].cost <= g)
                continue;
            m_way[link.to] = {.cost = g, .link = l, .from = node};
            open.push({g + ahead(at(link.to)), link.to});
        }
    }
    if(!found)
        return {};

    /* The edges crossed, start to goal, pulled in from their ends by a
     * body's width */
    std::vector<std::pair<Vecf3, Vecf3>> portals;
    for(u32 node = *goal; node != *start;)
    {
        auto const& [_, l, previous] = m_way[node];
        auto const& link          = links[l];
        if(link.leap())
        {
            auto const& points = leaps[link.left].points;
            for(auto it = points.rbegin(); it != points.rend(); ++it)
                portals.emplace_back(*it, *it);
            node = previous;
            continue;
        }
        Vecf3 left = vertices[link.left], right = vertices[link.right];
        f32 const   width = glm::distance(left, right);
        /* Past what stands there as it was found, not pulled tight */
        if(width > body_radius * 2.f && standing_on(node).empty() && standing_on(previous).empty())
        {
            Vecf3 const in = (right - left) / width * body_radius;
            left += in;
            right -= in;
        } else
            left = right = (left + right) * .5f;
        portals.emplace_back(left, right);
        node = previous;
    }
    std::reverse(portals.begin(), portals.end());
    portals.emplace_back(to, to);
    if(!tight)
    {
        std::vector<Vecf3> crossed;
        for(auto const& [left, right] : portals)
            crossed.push_back((left + right) * .5f);
        return crossed;
    }

    /* The funnel: corners where the way bends round a portal's end */
    std::vector<Vecf3> out;
    Vecf3              apex = from, left = from, right = from;
    size_t             apex_i = 0, left_i = 0, right_i = 0;
    for(size_t i = 0; i < portals.size(); i++)
    {
        auto const& [pl, pr] = portals[i];
        if(cross2(apex, right, pr) <= 0.f)
        {
            if(glm::distance(Vecf2(apex), Vecf2(right)) < 1e-4f || cross2(apex, left, pr) > 0.f)
            {
                right   = pr;
                right_i = i;
            } else
            {
                out.push_back(left);
                apex = left;
                apex_i = left_i;
                left = right = apex;
                left_i = right_i = apex_i;
                i                = apex_i;
                continue;
            }
        }
        if(cross2(apex, left, pl) >= 0.f)
        {
            if(glm::distance(Vecf2(apex), Vecf2(left)) < 1e-4f || cross2(apex, right, pl) < 0.f)
            {
                left   = pl;
                left_i = i;
            } else
            {
                out.push_back(right);
                apex = right;
                apex_i = right_i;
                left = right = apex;
                left_i = right_i = apex_i;
                i                = apex_i;
                continue;
            }
        }
    }
    if(out.empty() || glm::distance(out.back(), to) > 1e-3f)
        out.push_back(to);
    return out;
}
