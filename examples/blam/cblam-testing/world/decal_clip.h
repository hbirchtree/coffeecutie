#pragma once

#include "../components.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <vector>

/* Marks laid on a level's surfaces: its triangles binned for finding by box,
 * and a square clipped to the ones it covers. Shared by Halo 1's effects
 * and the Halo 2/3 particle drawer */
namespace world {

struct decal_surfaces_t
{
    using triangle_t = std::array<Vecf3, 3>;

    static constexpr f32 cell      = 2.f; /*!< wu, triangle bins */
    static constexpr libc_types::i64 max_cells = 64;  /*!< Larger triangles are tested by their box */

    std::vector<triangle_t>                   triangles;
    std::unordered_map<u64, std::vector<u32>> grid;
    std::vector<u32>                          large;

    bool empty() const
    {
        return triangles.empty();
    }

    void clear()
    {
        triangles.clear();
        grid.clear();
        large.clear();
    }

    void add(triangle_t const& t)
    {
        auto const index = static_cast<u32>(triangles.size());
        triangles.push_back(t);
        auto const [lo, hi] = bounds(t);
        glm::ivec3 const   a    = cell_of(lo), b = cell_of(hi);
        glm::i64vec3 const span = glm::i64vec3(b - a) + glm::i64vec3(1);
        /* Outdoor terrain spans thousands of cells */
        if(span.x * span.y * span.z > max_cells)
        {
            large.push_back(index);
            return;
        }
        for(i32 x = a.x; x <= b.x; x++)
            for(i32 y = a.y; y <= b.y; y++)
                for(i32 z = a.z; z <= b.z; z++)
                    grid[key({x, y, z})].push_back(index);
    }

    std::vector<u32> candidates(Vecf3 const& lo, Vecf3 const& hi) const
    {
        std::vector<u32> out;
        glm::ivec3 const a = cell_of(lo), b = cell_of(hi);
        for(i32 x = a.x; x <= b.x; x++)
            for(i32 y = a.y; y <= b.y; y++)
                for(i32 z = a.z; z <= b.z; z++)
                    if(auto it = grid.find(key({x, y, z})); it != grid.end())
                        out.insert(out.end(), it->second.begin(), it->second.end());
        for(u32 index : large)
        {
            auto const [tlo, thi] = bounds(triangles[index]);
            if(glm::all(glm::lessThanEqual(tlo, hi)) && glm::all(glm::lessThanEqual(lo, thi)))
                out.push_back(index);
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    /*! Triangles wind clockwise seen from the front */
    static Vecf3 normal(triangle_t const& t)
    {
        Vecf3 const n = glm::cross(t[2] - t[0], t[1] - t[0]);
        f32 const   l = glm::length(n);
        return l > 1e-9f ? n / l : Vecf3{};
    }

    static std::pair<Vecf3, Vecf3> bounds(triangle_t const& t)
    {
        return {glm::min(glm::min(t[0], t[1]), t[2]), glm::max(glm::max(t[0], t[1]), t[2])};
    }

  private:
    static glm::ivec3 cell_of(Vecf3 const& at)
    {
        return glm::ivec3(glm::floor(at / cell));
    }

    static u64 key(glm::ivec3 const& c)
    {
        return (u64(u32(c.x) & 0x1FFFFF) << 42) | (u64(u32(c.y) & 0x1FFFFF) << 21) | u64(u32(c.z) & 0x1FFFFF);
    }
};

/*! The surfaces within a square of `radius` about `at`, spanned by `t` and
 * `b` across the normal `n`, clipped to it and lifted off by `lift`:
 * triangles counter-clockwise seen from the front, with 0..1 coordinates.
 * `either_winding` takes faces wound either way, for meshes of mixed winding */
inline void clip_decal(
    decal_surfaces_t const& surfaces,
    Vecf3 const&            at,
    Vecf3 const&            n,
    Vecf3 const&            t,
    Vecf3 const&            b,
    f32                     radius,
    f32                     lift,
    f32                     min_facing,
    std::vector<Vecf3>&     positions,
    std::vector<Vecf2>&     uv,
    bool                    either_winding = false)
{
    Vecf3 const reach(radius * 1.5f);
    for(u32 index : surfaces.candidates(at - reach, at + reach))
    {
        auto const& tri = surfaces.triangles[index];
        f32 const facing = glm::dot(decal_surfaces_t::normal(tri), n);
        if((either_winding ? std::abs(facing) : facing) < min_facing)
            continue;
        /* Sutherland-Hodgman against the box, in decal units */
        std::vector<Vecf3> poly;
        for(auto const& v : tri)
        {
            Vecf3 const d = v - at;
            poly.push_back(Vecf3(glm::dot(d, t), glm::dot(d, b), glm::dot(d, n)) / radius);
        }
        for(u32 axis = 0; axis < 3 && poly.size() >= 3; axis++)
            for(f32 side : {-1.f, 1.f})
            {
                std::vector<Vecf3> kept;
                for(size_t i = 0; i < poly.size(); i++)
                {
                    Vecf3 const& a  = poly[i];
                    Vecf3 const& c  = poly[(i + 1) % poly.size()];
                    f32 const    da = 1.f - side * a[axis];
                    f32 const    dc = 1.f - side * c[axis];
                    if(da >= 0.f)
                        kept.push_back(a);
                    if((da >= 0.f) != (dc >= 0.f))
                        kept.push_back(glm::mix(a, c, da / (da - dc)));
                }
                poly = std::move(kept);
            }
        for(size_t i = 1; i + 1 < poly.size(); i++)
            for(auto const& v : {poly[0], poly[i + 1], poly[i]})
            {
                positions.push_back(at + (t * v.x + b * v.y + n * v.z) * radius + n * lift);
                uv.push_back((Vecf2(v.x, v.y) + 1.f) * .5f);
            }
    }
}

} // namespace world
