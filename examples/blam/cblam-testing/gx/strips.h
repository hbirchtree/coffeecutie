#pragma once

#include <peripherals/libc/types.h>

#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace gx {

using libc_types::u16;
using libc_types::u32;

/* A triangle list as one strip, its vertices repeated where it jumps; empty
 * when that is no shorter. GX keeps no transformed vertices, so each index
 * costs a vertex */
inline std::vector<u16> strip_of(std::span<u16 const> list)
{
    constexpr u32 none = ~0u;
    struct edge_t
    {
        u32  from_to; /*!< In the triangle's own order */
        u32  corner;  /*!< Of the vertex across from it */
        bool operator<(edge_t const& other) const
        {
            return from_to < other.from_to;
        }
    };
    auto const pack = [](u32 a, u32 b) { return a << 16 | b; };

    u32 const           count = static_cast<u32>(list.size() / 3);
    std::vector<edge_t> edges;
    std::vector<bool>   used(count, false);
    edges.reserve(count * 3);
    for(u32 t = 0; t < count; t++)
    {
        u16 const *v = &list[t * 3];
        if(v[0] == v[1] || v[1] == v[2] || v[0] == v[2])
            used[t] = true;
        else
            for(u32 k = 0; k < 3; k++)
                edges.push_back({pack(v[k], v[(k + 1) % 3]), t * 3 + (k + 2) % 3});
    }
    std::sort(edges.begin(), edges.end());

    /* Across an edge, whichever way round the other triangle has it */
    auto const each_beside = [&](u32 t, auto&& visit) {
        for(u32 k = 0; k < 3; k++)
        {
            u32 const edge = pack(list[t * 3 + (k + 1) % 3], list[t * 3 + k]);
            for(auto it = std::lower_bound(edges.begin(), edges.end(), edge_t{edge, 0});
                it != edges.end() && it->from_to == edge; ++it)
                if(!used[it->corner / 3])
                    visit(it->corner / 3);
        }
    };
    /* Strips start where there are the fewest ways on, or those are left
     * over as strips of one. By that count; an entry whose count has changed
     * since is passed over */
    std::array<std::vector<u32>, 4> starts;
    std::vector<libc_types::u8>     ways(count, 0);
    auto const                      place = [&](u32 t) {
        u32 n = 0;
        each_beside(t, [&](u32) { n++; });
        ways[t] = static_cast<libc_types::u8>(std::min(n, 3u));
        starts[ways[t]].push_back(t);
    };
    for(u32 t = count; t-- > 0;)
        if(!used[t])
            place(t);
    auto const next_start = [&]() -> u32 {
        for(u32 n = 0; n < starts.size(); n++)
            while(!starts[n].empty())
            {
                u32 const t = starts[n].back();
                starts[n].pop_back();
                if(!used[t] && ways[t] == n)
                    return t;
            }
        return none;
    };

    std::vector<u32> taken;
    /* On from a triangle's corner `k`, as far as it goes */
    auto const run = [&](u32 t, u32 k, std::vector<u16>& out) {
        out.clear();
        taken.assign(1, t);
        for(u32 i = 0; i < 3; i++)
            out.push_back(list[t * 3 + (k + i) % 3]);
        for(;;)
        {
            u32 const a = out[out.size() - 2], b = out.back();
            u32 const edge = out.size() & 1 ? pack(b, a) : pack(a, b);
            u32       next = none;
            for(auto it = std::lower_bound(edges.begin(), edges.end(), edge_t{edge, 0});
                it != edges.end() && it->from_to == edge && next == none; ++it)
                if(!used[it->corner / 3] && std::find(taken.begin(), taken.end(), it->corner / 3) == taken.end())
                    next = it->corner;
            if(next == none || taken.size() >= 64)
                return;
            taken.push_back(next / 3);
            out.push_back(list[next]);
        }
    };

    std::vector<u16> out, tried, best;
    std::vector<u32> best_taken;
    for(u32 t = next_start(); t != none; t = next_start())
    {
        best.clear();
        for(u32 k = 0; k < 3; k++)
        {
            run(t, k, tried);
            if(tried.size() > best.size())
                best.swap(tried), best_taken = taken;
        }
        for(u32 done : best_taken)
            used[done] = true;
        for(u32 done : best_taken)
            each_beside(done, place);
        if(!out.empty())
        {
            out.push_back(out.back());
            out.push_back(best.front());
            if(out.size() & 1) /* strips alternate winding */
                out.push_back(best.front());
        }
        out.insert(out.end(), best.begin(), best.end());
        if(out.size() >= list.size())
            return {};
    }
    return out;
}

} // namespace gx
