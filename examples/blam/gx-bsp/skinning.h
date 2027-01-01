#pragma once

/* Posed models on GX, which transforms a vertex by one of ten matrices it
 * names. Each vertex hangs off a node, or two with a weight; a part's
 * triangles are split into batches whose vertices need at most ten such
 * matrices, the two-node ones blended on the CPU (weights in quarters so few
 * blends are needed). Per frame, a pose gives each node's skin matrix. */

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/transform.hpp>

#include <algorithm>
#include <type_traits>
#include <vector>

namespace gx_skin {

using libc_types::f32;
using libc_types::i16;
using libc_types::u16;
using libc_types::u32;
using libc_types::u64;
using libc_types::u8;

constexpr u32 palette_size = 10; // GX_PNMTX0..9

/* A palette matrix: node a's skin matrix, or a mix toward b */
struct key_t
{
    u8 a{0}, b{0};
    u8 quarters{4}; // a's share

    auto operator<=>(key_t const&) const = default;
};

template<typename Vertex>
inline key_t key_of(Vertex const& v)
{
    u32 const share = (v.weight * 4u + 127u) / 255u;
    if(v.node1 == 0xFF || share >= 4 || v.node1 == v.node0)
        return {v.node0, v.node0, 4};
    if(share == 0)
        return {v.node1, v.node1, 4};
    return {v.node0, v.node1, static_cast<u8>(share)};
}

/* A vertex as a batch draws it: GX_PNMTXn first */
template<typename Vertex>
struct batch_vertex
{
    u8     matrix; // n * 3
    u8     pad[3];
    Vertex v;
};

template<typename Vertex>
struct batch_t
{
    std::vector<batch_vertex<Vertex>> verts;
    std::vector<u16>                  triangles;
    std::vector<key_t>                keys;
};

/* The triangles at `picked`, in order, of a strip as a strip of their own:
 * vertices repeat where it jumps. `seen` tells whether the batch has a vertex */
template<typename Strip, typename Seen>
inline std::vector<u16> restrip(Strip const& strip, std::vector<u32> const& picked, Seen&& seen)
{
    std::vector<u16> out;
    /* Without area, and of vertices the batch has: no need to jump over it */
    auto const flat = [&](u32 i) {
        u16 const a = strip[i], b = strip[i + 1], c = strip[i + 2];
        return (a == b || b == c || a == c) && seen(a) && seen(b) && seen(c);
    };
    u32 next = ~0u;
    for(u32 at : picked)
    {
        bool joined = next != ~0u && at - next <= 4;
        for(u32 i = next; joined && i < at; i++)
            joined = flat(i);
        if(joined)
            for(u32 i = next; i <= at; i++)
                out.push_back(strip[i + 2]);
        else
        {
            if(!out.empty())
            {
                out.push_back(out.back());
                out.push_back(strip[at]);
            }
            if((out.size() ^ at) & 1) /* strips alternate winding */
                out.push_back(strip[at]);
            for(u32 k = 0; k < 3; k++)
                out.push_back(strip[at + k]);
        }
        next = at + 1;
    }
    return out;
}

/* A triangle strip's triangles, in batches of palette_size matrices.
 * Sorted by the matrices they need, so triangles sharing them land together;
 * each batch then takes every one that still fits, in one pass, and is given
 * to emit() before the next is made. With `strips` it is a strip where that
 * is shorter, which emit() is told last */
template<bool strips = false, typename Vertices, typename Strip, typename Emit>
inline void split_each(Vertices const& verts, Strip const& strip, Emit&& emit)
{
    using Vertex = std::remove_cvref_t<decltype(verts[0])>;

    struct tri_t
    {
        u16   index[3];
        key_t key[3];
    };
    auto const corners = [&](size_t i) {
        tri_t t{{strip[i], strip[i + 1], strip[i + 2]}, {}};
        if(i & 1)
            std::swap(t.index[0], t.index[1]); // strips alternate winding
        return t;
    };
    auto const tri_at = [&](size_t i) {
        auto t = corners(i);
        for(u32 k = 0; k < 3; k++)
            t.key[k] = key_of(verts[t.index[k]]);
        return t;
    };

    /* A triangle in 64 bits: its three matrices in order, 15 bits each (nodes
     * are under 64), then where in the strip it is */
    constexpr u32    place_bits = 19;
    std::vector<u64> tris;
    auto const       each_tri = [&](auto&& visit) {
        for(size_t i = 0; i + 2 < std::min<size_t>(strip.size(), 1u << place_bits); i++)
        {
            auto const [index, key] = corners(i);
            if(index[0] != index[1] && index[1] != index[2] && index[0] != index[2] &&
               std::max({index[0], index[1], index[2]}) < verts.size())
                visit(i);
        }
    };
    size_t count = 0;
    each_tri([&](size_t) { count++; });
    tris.reserve(count);
    each_tri([&](size_t i) {
        auto t = tri_at(i);
        std::sort(t.key, t.key + 3);
        u64 packed = 0;
        for(auto const& k : t.key)
            packed = packed << 15 | u64(k.a & 63) << 9 | u64(k.b & 63) << 3 | k.quarters;
        tris.push_back(packed << place_bits | i);
    });
    std::sort(tris.begin(), tris.end());

    constexpr u16      unseen = 0xFFFF;
    std::vector<bool>  done(tris.size(), false);
    std::vector<u16>   place(verts.size());
    std::vector<u16>   picked, triangles;
    std::vector<u32>   places;
    std::vector<key_t> keys;
    size_t             left = tris.size();
    while(left)
    {
        std::fill(place.begin(), place.end(), unseen);
        picked.clear();
        triangles.clear();
        places.clear();
        keys.clear();
        for(size_t i = 0; i < tris.size(); i++)
        {
            if(done[i])
                continue;
            u32 const  from  = tris[i] & ((1u << place_bits) - 1);
            auto const t     = tri_at(from);
            u32        fresh = 0;
            for(u32 k = 0; k < 3; k++)
                fresh += std::find(keys.begin(), keys.end(), t.key[k]) == keys.end() &&
                         std::find(t.key, t.key + k, t.key[k]) == t.key + k;
            if(keys.size() + fresh > palette_size)
                continue;
            for(u32 k = 0; k < 3; k++)
            {
                if(std::find(keys.begin(), keys.end(), t.key[k]) == keys.end())
                    keys.push_back(t.key[k]);
                u16& at = place[t.index[k]];
                if(at == unseen)
                {
                    at = static_cast<u16>(picked.size());
                    picked.push_back(t.index[k]);
                }
                triangles.push_back(at);
            }
            if constexpr(strips)
                places.push_back(from);
            done[i] = true;
            left--;
        }
        /* Writes the batch's vertices, picked.size() of them */
        auto const fill = [&](batch_vertex<Vertex>* out) {
            for(u16 index : picked)
            {
                auto const slot = std::find(keys.begin(), keys.end(), key_of(verts[index])) - keys.begin();
                *out++          = {static_cast<u8>(slot * 3), {}, verts[index]};
            }
        };
        if constexpr(strips)
        {
            std::sort(places.begin(), places.end());
            auto       out     = restrip(strip, places, [&](u16 i) { return i < place.size() && place[i] != unseen; });
            bool const shorter = out.size() < triangles.size();
            if(shorter)
            {
                triangles.resize(out.size());
                std::transform(out.begin(), out.end(), triangles.begin(), [&](u16 i) { return place[i]; });
            }
            emit(picked.size(), fill, triangles, keys, shorter);
        } else
            emit(picked.size(), fill, triangles, keys);
    }
}

template<typename Vertices, typename Strip>
inline auto split(Vertices const& verts, Strip const& strip)
{
    std::vector<batch_t<std::remove_cvref_t<decltype(verts[0])>>> out;
    split_each(verts, strip, [&](size_t count, auto const& fill, auto const& triangles, auto const& keys) {
        auto& b = out.emplace_back();
        b.verts.resize(count);
        fill(b.verts.data());
        b.triangles = triangles;
        b.keys      = keys;
    });
    return out;
}

/* A model's nodes in their bind pose, rotations conjugated like antr's */
struct bone_t
{
    i16       parent{-1};
    glm::vec3 translation{0.f};
    glm::quat rotation{1.f, 0.f, 0.f, 0.f};
};

struct skeleton_t
{
    std::vector<bone_t>    bones;
    std::vector<glm::mat4> bind_inverse;
};

/* Model space of each node, from node-local transforms; parents come first */
inline std::vector<glm::mat4> model_space(
    std::vector<bone_t> const&    bones,
    std::vector<glm::quat> const* rot   = nullptr,
    std::vector<glm::vec3> const* trans = nullptr)
{
    std::vector<glm::mat4> out(bones.size(), glm::mat4{1.f});
    for(size_t i = 0; i < bones.size(); i++)
    {
        bool const posed = rot && i < rot->size() && trans && i < trans->size();
        glm::vec3 const t     = posed ? (*trans)[i] : bones[i].translation;
        glm::quat const r     = posed ? (*rot)[i] : bones[i].rotation;
        glm::mat4 const local = glm::translate(t) * glm::mat4_cast(r);
        i16 const       p     = bones[i].parent;
        out[i] = p >= 0 && static_cast<size_t>(p) < i ? out[p] * local : local;
    }
    return out;
}

inline void bind(skeleton_t& s)
{
    s.bind_inverse = model_space(s.bones);
    for(auto& m : s.bind_inverse)
        m = glm::inverse(m);
}

/* Each node's skin matrix for a pose: from bind pose to posed, model space */
inline std::vector<glm::mat4> skin(
    skeleton_t const&             s,
    std::vector<glm::quat> const& rot,
    std::vector<glm::vec3> const& trans)
{
    auto out = model_space(s.bones, &rot, &trans);
    for(size_t i = 0; i < out.size(); i++)
        out[i] = out[i] * s.bind_inverse[i];
    return out;
}

inline glm::mat4 matrix(key_t const& k, std::vector<glm::mat4> const& skin)
{
    if(k.a >= skin.size() || k.b >= skin.size())
        return glm::mat4{1.f};
    if(k.quarters == 4)
        return skin[k.a];
    f32 const w = k.quarters / 4.f;
    return skin[k.a] * w + skin[k.b] * (1.f - w);
}

} // namespace gx_skin
