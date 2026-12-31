#pragma once

#include <coffee/components/types.h>
#include <glm/geometric.hpp>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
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
    std::array<i8, 4> normal{};  /*!< Shared by all of its shader at the spot; w = how much it rounds the surface */
    std::array<u8, 4> relief{};  /*!< x = how far height maps move it, | 128 where not at all, yzw = its seams: the ends of one share a bit */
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

/* World units across, from where heights are whole */
constexpr f32 whole_piece = .06f;

/* How far off a surface the labels and lights on it are, and most triangles they have */
constexpr f32 sheet_gap  = .006f;
constexpr u32 sheet_size = 64;

/*! Whether `point` lies over the triangle, close by */
inline bool lies_on(Vecf3 const& point, Vecf3 const& a, Vecf3 const& b, Vecf3 const& c)
{
    Vecf3 const cross = glm::cross(b - a, c - a);
    f32 const   area  = glm::length(cross);
    if(area < 1e-10f)
        return false;
    Vecf3 const normal = cross / area;
    if(std::abs(glm::dot(point - a, normal)) > sheet_gap)
        return false;
    f32 const u = glm::dot(glm::cross(c - b, point - b), normal) / area;
    f32 const v = glm::dot(glm::cross(a - c, point - c), normal) / area;
    return u > .01f && v > .01f && u + v < .99f;
}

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

    std::vector<u32> spot_of(vertices.size());
    for(auto const& [position, at] : spots)
        for(u32 i : at)
            spot_of[i] = at.front();

    /* Whole repeats of the texture read the same height */
    auto const same_height = [&vertices](u32 a, u32 b) {
        Vecf2 const apart = vertices[a].uv - vertices[b].uv;
        return vertices[a].shader == vertices[b].shader && std::abs(apart.x - std::round(apart.x)) < 2e-3f &&
               std::abs(apart.y - std::round(apart.y)) < 2e-3f;
    };

    /* Heights stay off the edges whose two sides read different ones, and off
     * those with one triangle, which may lie on another piece */
    struct edge_t
    {
        u32  a, b; /*!< Vertices of the first triangle on it */
        u32  count;
        bool seam;
    };
    /* Each shader has its own: a sheet over a surface is not its other side */
    std::map<std::array<u32, 3>, edge_t>     edges;
    std::unordered_map<libc_types::u64, u32> sides; /* Triangles of any shader */
    for(size_t i = 0; i + 2 < triangles.size(); i += 3)
        for(size_t c = 0; c < 3; c++)
        {
            u32 a = triangles[i + c], b = triangles[i + (c + 1) % 3];
            if(spot_of[a] > spot_of[b])
                std::swap(a, b);
            auto [it, fresh] = edges.try_emplace({spot_of[a], spot_of[b], vertices[a].shader}, edge_t{a, b, 0, false});
            auto& edge = it->second;
            if(!fresh)
                edge.seam = edge.seam || !same_height(a, edge.a) || !same_height(b, edge.b);
            edge.count++;
            sides[libc_types::u64{spot_of[a]} << 32 | spot_of[b]]++;
        }
    std::unordered_map<u32, std::vector<u32>> inner; /* Spots across an edge that is no seam */
    std::vector<edge_t const*>                seams;
    for(auto const& [key, edge] : edges)
    {
        u32 const a = spot_of[edge.a], b = spot_of[edge.b];
        if(edge.seam || edge.count != 2)
            seams.push_back(&edge);
        else
        {
            inner[a].push_back(b);
            inner[b].push_back(a);
        }
    }
    /* A bit for each, which no other edge gets at both of its ends */
    std::vector<u32> bits(vertices.size(), 0);
    for(auto const* edge : seams)
    {
        u32 const a = spot_of[edge->a], b = spot_of[edge->b];
        if(bits[a] & bits[b])
            continue;
        u32 taken = 0;
        for(u32 other : inner[a])
            taken |= bits[other];
        for(u32 other : inner[b])
            taken |= bits[other];
        /* Out of bits: another edge stays put as well, on both of its sides */
        u32 const bit = 1u << std::min(std::countr_one(taken), 23);
        bits[a] |= bit;
        bits[b] |= bit;
    }

    /* Thin pieces, such as handles, move less */
    std::vector<u32> piece(vertices.size());
    for(u32 i = 0; i < piece.size(); i++)
        piece[i] = i;
    auto const piece_of = [&piece](u32 i) {
        while(piece[i] != i)
            i = piece[i] = piece[piece[i]];
        return i;
    };
    for(auto const& [key, edge] : edges)
        piece[piece_of(spot_of[edge.a])] = piece_of(spot_of[edge.b]);
    std::unordered_map<u32, std::pair<Vecf3, Vecf3>> bounds;
    for(auto const& [position, at] : spots)
    {
        auto [it, fresh] = bounds.try_emplace(piece_of(at.front()), position, position);
        it->second       = {glm::min(it->second.first, position), glm::max(it->second.second, position)};
    }

    /* Rounding a surface would bury the sheets that lie on it */
    struct face_t
    {
        std::array<u32, 3>   spots;
        std::array<Vecf3, 3> at;
        Vecf3                normal, low, high;
        u32                  piece;
    };
    std::vector<face_t>                       faces;
    std::unordered_map<u32, std::vector<u32>> open; /* Faces of pieces with a border */
    for(auto const& [key, edge] : edges)
        if(sides.at(libc_types::u64{spot_of[edge.a]} << 32 | spot_of[edge.b]) == 1)
            open.try_emplace(piece_of(spot_of[edge.a]));
    for(size_t i = 0; i + 2 < triangles.size(); i += 3)
    {
        face_t face;
        for(size_t c = 0; c < 3; c++)
        {
            face.spots[c] = spot_of[triangles[i + c]];
            face.at[c]    = vertices[face.spots[c]].position;
        }
        Vecf3 const cross = glm::cross(face.at[1] - face.at[0], face.at[2] - face.at[0]);
        if(glm::length(cross) < 1e-10f)
            continue;
        face.normal = glm::normalize(cross);
        face.low    = glm::min(face.at[0], glm::min(face.at[1], face.at[2])) - Vecf3(sheet_gap);
        face.high   = glm::max(face.at[0], glm::max(face.at[1], face.at[2])) + Vecf3(sheet_gap);
        face.piece  = piece_of(face.spots[0]);
        if(auto it = open.find(face.piece); it != open.end())
            it->second.push_back(static_cast<u32>(faces.size()));
        faces.push_back(face);
    }
    auto const overlap = [](face_t const& a, face_t const& b) {
        auto const any_on = [](face_t const& on, face_t const& of) {
            Vecf3 const middle = (of.at[0] + of.at[1] + of.at[2]) / 3.f;
            return lies_on(middle, on.at[0], on.at[1], on.at[2]) ||
                   std::any_of(of.at.begin(), of.at.end(), [&on](Vecf3 const& point) {
                       return lies_on(point, on.at[0], on.at[1], on.at[2]);
                   });
        };
        return any_on(a, b) || any_on(b, a);
    };
    std::vector<bool> covered(vertices.size(), false);
    for(auto const& [sheet, members] : open)
    {
        if(members.size() > sheet_size)
            continue;
        for(auto const& face : faces)
        {
            if(face.piece == sheet)
                continue;
            for(u32 i : members)
            {
                auto const& own = faces[i];
                if(glm::any(glm::lessThan(own.high, face.low)) || glm::any(glm::greaterThan(own.low, face.high)) ||
                   glm::dot(own.normal, face.normal) < .9f || !overlap(own, face))
                    continue;
                for(u32 spot : own.spots)
                    covered[spot] = true;
                for(u32 spot : face.spots)
                    covered[spot] = true;
            }
        }
    }

    std::vector<vertex_t> out(vertices.size());
    for(auto const& [position, at] : spots)
    {
        auto const& first = vertices[at.front()];
        /* Another shader's surface only meets it at a seam, and may face the other way */
        auto const  normal_of = [&vertices, &at = at](source_t const& own) {
            Vecf3 sum{0.f};
            for(u32 i : at)
                if(vertices[i].shader == own.shader)
                    sum += vertices[i].normal;
            return glm::length(sum) > 1e-4f ? glm::normalize(sum) : own.normal;
        };
        Vecf3 const normal = normal_of(first);
        bool        round = !covered[at.front()], moves = bits[at.front()] == 0;
        for(u32 i : at)
        {
            auto const& v = vertices[i];
            round = round && v.shader == first.shader && glm::dot(v.normal, normal) > hard_edge;
            moves = moves && same_height(i, at.front());
        }
        vertex_t made{};
        made.normal[3] = round ? 127 : 0;
        auto const& [low, high] = bounds.at(piece_of(at.front()));
        Vecf3 const size        = high - low;
        f32 const   thin        = std::min({size.x, size.y, size.z, whole_piece}) / whole_piece;
        made.relief[0]          = static_cast<u8>(std::lround(thin * 127.f) + (moves ? 0 : 128));
        for(u32 c = 0; c < 3; c++)
            made.relief[c + 1] = static_cast<u8>(bits[at.front()] >> (c * 8));
        for(u32 i : at)
        {
            Vecf3 const own = normal_of(vertices[i]);
            for(int c = 0; c < 3; c++)
                made.normal[c] = static_cast<i8>(std::lround(std::clamp(own[c], -1.f, 1.f) * 127.f));
            out[i] = made;
        }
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

/*! World units a width of the shader's texture spans, half the triangles' area more and half less */
inline f32 texture_width(std::vector<source_t> const& vertices, std::vector<u32> const& list, u32 shader)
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
        if(a.shader != shader)
            continue;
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
