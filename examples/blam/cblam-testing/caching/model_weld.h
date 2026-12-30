#pragma once

#include <coffee/components/types.h>
#include <glm/geometric.hpp>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

/*! What tessellation needs to know of a model's vertices to leave no cracks:
 *  the vertices at one spot, split over hard edges, texture seams and parts,
 *  have to move as one */
namespace model_weld {

using libc_types::f32;
using libc_types::i8;
using std::size_t;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;

/*! One per vertex, in a buffer of its own beside the model's */
struct vertex_t
{
    std::array<i8, 4> normal{};  /*!< Shared by all at the spot; w = how much it rounds the surface */
    std::array<u8, 4> relief{};  /*!< x = how much height maps move it */
};

static_assert(sizeof(vertex_t) == 8);

struct source_t
{
    Vecf3 position, normal;
    Vecf2 uv; /*!< In widths of the texture */
    u32   shader;
};

/* Past about 37 degrees apart an edge is meant to be hard */
constexpr f32 hard_edge = .8f;

/*! `triangles` index `vertices`, of the whole model */
inline std::vector<vertex_t> weld(std::vector<source_t> const& vertices, std::vector<u32> const& triangles)
{
    struct hash_t
    {
        size_t operator()(Vecf3 const& v) const
        {
            std::array<u32, 3> bits{};
            std::memcpy(bits.data(), &v[0], sizeof(bits));
            size_t out = 0;
            for(u32 b : bits)
                out = (out ^ b) * 0x9E3779B97F4A7C15ull;
            return out ^ (out >> 32);
        }
    };
    std::unordered_map<Vecf3, std::vector<u32>, hash_t> spots;
    for(u32 i = 0; i < vertices.size(); i++)
        spots[vertices[i].position + Vecf3(0.f)].push_back(i);

    /* An edge with one triangle is a border, which may lie on another piece */
    std::vector<u32> spot_of(vertices.size());
    for(auto const& [position, at] : spots)
        for(u32 i : at)
            spot_of[i] = at.front();
    std::unordered_map<libc_types::u64, u32> edges;
    for(size_t i = 0; i + 2 < triangles.size(); i += 3)
        for(size_t c = 0; c < 3; c++)
        {
            auto const [a, b] = std::minmax(spot_of[triangles[i + c]], spot_of[triangles[i + (c + 1) % 3]]);
            edges[libc_types::u64{a} << 32 | b]++;
        }
    std::vector<bool> border(vertices.size(), false);
    for(auto const& [edge, count] : edges)
        if(count == 1)
            border[edge >> 32] = border[edge & 0xFFFFFFFF] = true;

    std::vector<vertex_t> out(vertices.size());
    for(auto const& [position, at] : spots)
    {
        auto const& first = vertices[at.front()];
        Vecf3       sum{0.f};
        for(u32 i : at)
            sum += vertices[i].normal;
        Vecf3 const normal = glm::length(sum) > 1e-4f ? glm::normalize(sum) : first.normal;
        bool        round = true, moves = !border[at.front()];
        for(u32 i : at)
        {
            auto const& v = vertices[i];
            /* Whole repeats of the texture read the same height */
            Vecf2 const apart = v.uv - first.uv;
            bool const  same  = std::abs(apart.x - std::round(apart.x)) < 2e-3f &&
                              std::abs(apart.y - std::round(apart.y)) < 2e-3f;
            round = round && v.shader == first.shader && glm::dot(v.normal, normal) > hard_edge;
            moves = moves && v.shader == first.shader && same;
        }
        vertex_t made{};
        for(int c = 0; c < 3; c++)
            made.normal[c] = static_cast<i8>(std::lround(std::clamp(normal[c], -1.f, 1.f) * 127.f));
        made.normal[3] = round ? 127 : 0;
        made.relief[0] = moves ? 255 : 0;
        for(u32 i : at)
            out[i] = made;
    }
    return out;
}

/*! A triangle strip as a list, the same way round, without its empty joints */
template<typename Index>
std::vector<Index> strip_to_list(Index const* strip, size_t count)
{
    std::vector<Index> out;
    out.reserve(count * 3);
    for(size_t i = 0; i + 2 < count; i++)
    {
        Index const a = strip[i], b = strip[i + 1], c = strip[i + 2];
        if(a == b || b == c || a == c)
            continue;
        if(i & 1)
            out.insert(out.end(), {b, a, c});
        else
            out.insert(out.end(), {a, b, c});
    }
    return out;
}

/*! World units a width of the texture spans, half the triangles' area more and half less */
template<typename Index>
f32 texture_width(source_t const* vertices, std::vector<Index> const& list)
{
    struct sample_t
    {
        f32 width, area;
    };
    std::vector<sample_t> samples;
    f32                   total = 0.f;
    for(size_t i = 0; i + 2 < list.size(); i += 3)
    {
        auto const &a = vertices[list[i]], &b = vertices[list[i + 1]], &c = vertices[list[i + 2]];
        f32 const   area = glm::length(glm::cross(b.position - a.position, c.position - a.position));
        Vecf2 const s = b.uv - a.uv, t = c.uv - a.uv;
        f32 const   flat = std::abs(s.x * t.y - s.y * t.x);
        if(area <= 0.f || flat < 1e-9f)
            continue;
        samples.push_back({std::sqrt(area / flat), area});
        total += area;
    }
    std::sort(samples.begin(), samples.end(), [](auto const& a, auto const& b) { return a.width < b.width; });
    f32 below = 0.f;
    for(auto const& s : samples)
        if((below += s.area) >= total * .5f)
            return s.width;
    return 0.f;
}

} // namespace model_weld
