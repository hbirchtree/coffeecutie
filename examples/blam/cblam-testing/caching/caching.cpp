#include "caching/caching.h"
#include "caching/model_weld.h"

#include <coffee/core/CProfiling>

#include "render/map_marker.h"
#include "render/materials.h"
#include "selected_version.h"
#include <blam/common/vertex_pack.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_antr_sample.h>
#include <coffee/graphics/apis/gleam/rhi_texture_atlas.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <glm/ext/quaternion_common.hpp>

#include <magic_enum/magic_enum.hpp>
#include <peripherals/stl/magic_enum.hpp>

using Profiler = Coffee::Profiler;

namespace {

/* Skin and nature, which height maps may shape; they only dent metal and armor */
bool is_uneven(blam::shader::radiosity_properties::physics_material material)
{
    using material_t = blam::shader::radiosity_properties::physics_material;
    switch(material)
    {
    case material_t::dirt:
    case material_t::sand:
    case material_t::stone:
    case material_t::snow:
    case material_t::wood:
    case material_t::ice:
    case material_t::grunt:
    case material_t::hunter_skin:
    case material_t::jackal:
    case material_t::engineer_skin:
    case material_t::flood_combat_form:
    case material_t::flood_carrier_form:
    case material_t::human_skin:
        return true;
    default:
        return false;
    }
}

/* What stands and gives in the wind, by its model's name */
bool is_plant(std::string_view name)
{
    using namespace std::string_view_literals;
    auto const has = [name](std::string_view word) { return name.find(word) != std::string_view::npos; };
    if(has("stump"sv) || has("fallen"sv) || has("streetlight"sv))
        return false;
    for(auto word : {"tree"sv, "plant"sv, "shrub"sv, "bush"sv, "fern"sv, "palm"sv, "foliage"sv})
        if(has(word))
            return true;
    return false;
}

/* Copies of a plant's leaves, each turned and a little smaller, after the
 * vertices and triangles they are made from. Boughs that touch turn as one:
 * about the trunk where they reach it, else about their own middle */
constexpr u32 leaf_copies = 2;

/* Which clump each vertex belongs to: triangles whose bounds touch */
template<typename Vertex, typename Index>
std::vector<u32> leaf_clumps(std::vector<Vertex> const& vertices, std::vector<Index> const& triangles)
{
    std::vector<u32> parent(vertices.size());
    for(u32 i = 0; i < parent.size(); i++)
        parent[i] = i;
    auto const root = [&parent](u32 i) {
        while(parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    };
    for(size_t i = 0; i + 2 < triangles.size(); i += 3)
        for(size_t c = 1; c < 3; c++)
            parent[root(triangles[i + c])] = root(triangles[i]);
    struct box_t
    {
        u32   clump;
        Vecf3 lo, hi;
    };
    std::vector<box_t> boxes;
    std::vector<i32>   box_of(vertices.size(), -1);
    for(u32 i = 0; i < vertices.size(); i++)
    {
        u32 const r = root(i);
        if(box_of[r] < 0)
        {
            box_of[r] = static_cast<i32>(boxes.size());
            boxes.push_back({r, vertices[i].position, vertices[i].position});
        }
        auto& box = boxes[static_cast<size_t>(box_of[r])];
        box.lo    = glm::min(box.lo, vertices[i].position);
        box.hi    = glm::max(box.hi, vertices[i].position);
    }
    for(size_t a = 0; a < boxes.size(); a++)
        for(size_t b = a + 1; b < boxes.size(); b++)
            if(glm::all(glm::lessThanEqual(boxes[a].lo, boxes[b].hi)) &&
               glm::all(glm::lessThanEqual(boxes[b].lo, boxes[a].hi)))
                parent[root(boxes[b].clump)] = root(boxes[a].clump);
    std::vector<u32> out(vertices.size());
    for(u32 i = 0; i < out.size(); i++)
        out[i] = root(i);
    return out;
}

template<typename Vertex, typename Index>
void add_leaves(std::vector<Vertex>& vertices, std::vector<Index>& triangles)
{
    size_t const count = vertices.size(), corners = triangles.size();
    if(count == 0 || count * (leaf_copies + 1) > 0xFFFF)
        return;
    struct clump_t
    {
        Vecf3 sum{0.f};
        f32   count{0.f}, nearest{std::numeric_limits<f32>::max()};
    };
    auto const                       clump_of = leaf_clumps(vertices, triangles);
    std::unordered_map<u32, clump_t> clumps;
    Vecf3                            middle{0.f};
    f32                              reach = 0.f;
    for(auto const& v : vertices)
        middle += v.position / static_cast<f32>(count);
    for(size_t i = 0; i < count; i++)
    {
        auto&     clump = clumps[clump_of[i]];
        f32 const away  = glm::length(Vecf2(vertices[i].position) - Vecf2(middle));
        clump.sum += vertices[i].position;
        clump.count += 1.f;
        clump.nearest = std::min(clump.nearest, away);
        reach         = std::max(reach, away);
    }
    for(u32 copy = 1; copy <= leaf_copies; copy++)
    {
        /* The golden angle: no copy lands on another whatever the plant's symmetry */
        f32 const   angle  = 2.39996f * static_cast<f32>(copy);
        f32 const   scale  = 1.f - .07f * static_cast<f32>(copy);
        Quatf const turn   = glm::angleAxis(angle, Vecf3{0.f, 0.f, 1.f});
        auto const  turned = [&turn](auto& n) {
            if constexpr(std::is_same_v<std::decay_t<decltype(n)>, u32>)
                n = blam::vertex_pack::pack_11_11_10(turn * blam::vertex_pack::unpack_11_11_10(n));
            else
                n = turn * n;
        };
        for(size_t i = 0; i < count; i++)
        {
            Vertex      v     = vertices[i];
            auto const& clump = clumps[clump_of[i]];
            Vecf3 const about = clump.nearest < reach * .2f ? Vecf3(middle.x, middle.y, 0.f)
                                                            : clump.sum / clump.count;
            v.position        = about + turn * ((v.position - about) * scale);
            turned(v.normal);
            turned(v.binorm);
            turned(v.tangent);
            vertices.push_back(v);
        }
        for(size_t i = 0; i < corners; i++)
            triangles.push_back(static_cast<Index>(triangles[i] + copy * count));
    }
}

/* The shortest turn taking direction `from` onto `to` */
Quatf arc(Vecf3 const& from, Vecf3 const& to)
{
    f32 const c = glm::dot(from, to);
    if(c < -.9999f)
    {
        Vecf3 side = glm::cross(from, Vecf3{1.f, 0.f, 0.f});
        if(glm::dot(side, side) < 1e-6f)
            side = glm::cross(from, Vecf3{0.f, 1.f, 0.f});
        return glm::angleAxis(glm::pi<f32>(), glm::normalize(side));
    }
    Vecf3 const axis = glm::cross(from, to);
    return glm::normalize(Quatf(1.f + c, axis.x, axis.y, axis.z));
}

/* Two-bone reach of `arm` (upper, fore, hand nodes) toward `target`, by
 * `weight`; everything below each bone moves with it. The elbow keeps to
 * the side the pose bends it */
template<typename Parent>
void reach_arm(
    std::vector<Matf4a>&      world,
    Parent const&             parent_of,
    std::array<u32, 3> const& arm,
    Matf4 const&              target,
    f32                       weight)
{
    u32 const k = static_cast<u32>(world.size());
    for(u32 node : arm)
        if(node >= k)
            return;
    auto const under = [&](u32 node, u32 root) {
        for(u32 i = node; i < k;)
        {
            if(i == root)
                return true;
            u32 const up = parent_of(i);
            if(up >= i)
                return false;
            i = up;
        }
        return false;
    };
    auto const turn = [&](u32 root, Vecf3 const& pivot, Quatf const& by) {
        Matf4a const m(
            glm::translate(Matf4(1), pivot) * glm::mat4_cast(by) * glm::translate(Matf4(1), -pivot));
        for(u32 j = root; j < k; j++)
            if(under(j, root))
                world[j] = m * world[j];
    };
    auto const at = [&](u32 node) { return Vecf3(Matf4(world[node])[3]); };

    Vecf3 const s = at(arm[0]), e = at(arm[1]), h = at(arm[2]);
    Vecf3 const goal = glm::mix(h, Vecf3(target[3]), weight);
    f32 const   a    = glm::distance(s, e);
    f32 const   b    = glm::distance(e, h);
    f32         d    = glm::distance(s, goal);
    if(a < 1e-5f || b < 1e-5f || d < 1e-5f)
        return;
    Vecf3 const dir = (goal - s) / d;
    d               = std::clamp(d, std::abs(a - b) + 1e-4f, a + b - 1e-4f);
    Vecf3 bend      = (e - s) - dir * glm::dot(e - s, dir);
    if(glm::dot(bend, bend) < 1e-10f)
        return;
    bend              = glm::normalize(bend);
    f32 const   cos_s = std::clamp((a * a + d * d - b * b) / (2.f * a * d), -1.f, 1.f);
    Vecf3 const elbow = s + dir * (a * cos_s) + bend * (a * std::sqrt(1.f - cos_s * cos_s));
    turn(arm[0], s, arc(glm::normalize(e - s), glm::normalize(elbow - s)));
    Vecf3 const wrist = at(arm[2]);
    if(glm::distance(wrist, elbow) > 1e-5f && glm::distance(goal, elbow) > 1e-5f)
        turn(arm[1], elbow, arc(glm::normalize(wrist - elbow), glm::normalize(goal - elbow)));
    /* The hand turns to the grip */
    Matf4 const hand(world[arm[2]]);
    Quatf const now  = glm::normalize(glm::quat_cast(Matf3(hand)));
    Quatf const want = glm::slerp(now, glm::normalize(glm::quat_cast(Matf3(target))), weight);
    turn(arm[2], Vecf3(hand[3]), want * glm::inverse(now));
}

template<typename Bytes, typename LightBytes, typename Faces>
void add_light_probe(
    BSPItem&                   out,
    blam::bsp::material const& mat,
    generation_idx_t           light_bitm,
    generation_idx_t           shader,
    Bytes const&               vertices,
    LightBytes const&          light_vertices,
    Faces const&               faces)
{
    using pc_light_vertex   = blam::bsp::material::pc_light_vertex;
    using xbox_light_vertex = blam::bsp::material::xbox_light_vertex;
    if(!faces.has_value())
        return;
    bool const packed =
        mat.vertex_size() != sizeof(blam::bsp::material::pc_vertex);
    size_t const vsize = mat.vertex_size();
    size_t const lsize =
        packed ? sizeof(xbox_light_vertex) : sizeof(pc_light_vertex);
    size_t const count =
        std::min(vertices.size() / vsize, light_vertices.size() / lsize);

    auto& probe      = out.light_probes.emplace_back();
    probe.light_bitm = light_bitm;
    probe.shader     = shader;
    for(auto const& face : faces.value())
    {
        BSPItem::LightProbe::triangle_t tri;
        bool                            ok = true;
        for(u32 k = 0; k < 3 && ok; k++)
        {
            size_t const i = face[k];
            if(i >= count)
            {
                ok = false;
                break;
            }
            std::memcpy(
                &tri.position[k], vertices.data() + i * vsize, sizeof(Vecf3));
            /* Last of a vertex, whichever its encoding */
            std::memcpy(
                &tri.base_uv[k], vertices.data() + (i + 1) * vsize - sizeof(Vecf2), sizeof(Vecf2));
            u8 const* lv = light_vertices.data() + i * lsize;
            if(packed)
            {
                u32 normal;
                i16 uv[2];
                std::memcpy(&normal, lv, sizeof(normal));
                std::memcpy(uv, lv + sizeof(normal), sizeof(uv));
                tri.direction[k] = blam::vertex_pack::unpack_11_11_10(normal);
                tri.uv[k]        = Vecf2(uv[0], uv[1]) / 32767.f;
            } else
            {
                std::memcpy(&tri.direction[k], lv, sizeof(Vecf3));
                std::memcpy(&tri.uv[k], lv + sizeof(Vecf3), sizeof(Vecf2));
            }
            probe.bmin = glm::min(probe.bmin, tri.position[k]);
            probe.bmax = glm::max(probe.bmax, tri.position[k]);
        }
        if(ok)
            probe.triangles.push_back(tri);
    }
}

} // namespace

std::optional<BSPItem::light_sample_t> BSPItem::light_below(
    Vecf3 const& point) const
{
    constexpr f32 above = .05f; /* surfaces just over the point still count */
    std::optional<light_sample_t> out;
    f32                           best = std::numeric_limits<f32>::lowest();
    for(auto const& probe : light_probes)
    {
        if(point.x < probe.bmin.x || point.x > probe.bmax.x ||
           point.y < probe.bmin.y || point.y > probe.bmax.y ||
           probe.bmin.z > point.z + above || probe.bmax.z < best)
            continue;
        for(auto const& tri : probe.triangles)
        {
            Vecf2 const a   = Vecf2(tri.position[0]);
            Vecf2 const e0  = Vecf2(tri.position[1]) - a;
            Vecf2 const e1  = Vecf2(tri.position[2]) - a;
            Vecf2 const d   = Vecf2(point) - a;
            f32 const   den = e0.x * e1.y - e0.y * e1.x;
            if(std::abs(den) < 1e-9f)
                continue;
            f32 const u = (d.x * e1.y - d.y * e1.x) / den;
            f32 const v = (e0.x * d.y - e0.y * d.x) / den;
            if(u < 0.f || v < 0.f || u + v > 1.f)
                continue;
            Vecf3 const w(1.f - u - v, u, v);
            f32 const   z = w.x * tri.position[0].z + w.y * tri.position[1].z +
                          w.z * tri.position[2].z;
            if(z > point.z + above || z <= best)
                continue;
            best = z;
            out  = light_sample_t{
                 .light_bitm = probe.light_bitm,
                 .uv = tri.uv[0] * w.x + tri.uv[1] * w.y + tri.uv[2] * w.z,
                 .direction = tri.direction[0] * w.x + tri.direction[1] * w.y +
                             tri.direction[2] * w.z,
            };
        }
    }
    return out;
}

template<typename V>
BSPItem BSPCache<V>::predict_impl(const blam::bsp::info& bsp)
{
    using namespace semantic::chunk_ops;

    //        GFX::DBG::SCOPE _("BSPCache");

    auto        bsp_magic = bsp.bsp_magic(magic);
    auto const& section_ =
        bsp.to_bsp(bsp_magic).to_header().data(bsp_magic, blam::single_value);
    if(section_.has_error())
    {
        cDebug("Failed to find BSP section");
        return {};
    }
    auto const& section = *section_.value();

    BSPItem out;
    out.mesh      = &section;
    out.tag       = &(*index.find(bsp.tag));
    out.bsp_magic = bsp_magic;
    for(auto const& [i, info] : stl_types::const_enumerate(sections))
        if(info == &bsp)
            out.section_idx = static_cast<libc_types::i16>(i);

    u32 const mcc_vert_base = bsp.to_bsp(bsp_magic).xbox_vertices.offset;

    if(!out.tag->valid())
        return {};

    //        auto shader = section.shaders.data(bsp_magic);

    Span<blam::bsp::cluster_portal const> portals =
        section.cluster_portals.data(bsp_magic).value();

    {
        auto bg_sound = section.background_sound.data(bsp_magic);
        if(bg_sound.has_value())
        {
            for(auto const& snd : bg_sound.value())
                out.bg_sound_palette.push_back(&snd);
        }
        auto sound_env = section.sound_env.data(bsp_magic);
        if(sound_env.has_value())
        {
            for(auto const& env : sound_env.value())
                out.sound_env_palette.push_back(&env);
        }
    }

    //        for(auto const& portal : portals)
    //        {
    //            auto vertices = portal.vertices.data(bsp_magic).value();
    //            std::copy(
    //                vertices.begin(),
    //                vertices.end(),
    //                portal_buffer.begin() + portal_ptr);
    //            portal_color_buffer[portal_color_ptr] = Vecf3(1);
    //            out.portals.push_back({
    //                .arrays = {
    //                     .count  = static_cast<u32>(vertices.size()),
    //                     .offset = static_cast<u32>(portal_ptr),
    //                },
    //            });
    //            out.portal_color_ptrs.push_back(portal_color_ptr);

    //            portal_ptr += vertices.size();
    //            portal_color_ptr++;
    //        }

    /* A fog volume for each plane, with its region's palette entry's tag */
    if(auto planes = section.fog_planes.data(bsp_magic); planes.has_value())
    {
        auto regions = section.fog_regions.data(bsp_magic);
        auto palette = section.fog_palettes.data(bsp_magic);
        for(auto const& plane : planes.value())
        {
            BSPItem::FogVolume volume{.planes = {Vecf4(plane.normal, plane.offset)}};
            i16 const entry = regions.has_value() && plane.front_region >= 0 &&
                                      static_cast<size_t>(plane.front_region) < regions.value().size()
                                  ? regions.value()[plane.front_region].fog_palette
                                  : i16(-1);
            if(palette.has_value() && entry >= 0 && static_cast<size_t>(entry) < palette.value().size())
            {
                auto const& ref = palette.value()[entry].fog;
                if(auto it = index.find(ref); ref.valid() && it != index.end())
                    if(auto data = (*it).template data<blam::scn::fog>(magic); data.has_value())
                        volume.tag = data.value();
            }
            out.fogs.push_back(std::move(volume));
        }
    }

    /* With the top bit set a cluster names a fog plane; otherwise the region
     * it lies wholly in, which no map fogs */
    auto fog_of = [&out](i16 fog) -> i16 {
        if(fog >= 0 || fog == -1)
            return -1;
        auto const plane = static_cast<size_t>(fog & 0x7fff);
        return plane < out.fogs.size() && out.fogs[plane].tag ? static_cast<i16>(plane) : -1;
    };

    auto bclusters = section.clusters.data(bsp_magic).value();
    for(blam::bsp::cluster const& cluster : bclusters)
    {
        if(auto mirrors = cluster.mirrors.data(bsp_magic); mirrors.has_value())
            for(auto const& mirror : mirrors.value())
            {
                auto it = index.find(mirror.shader);
                if(!mirror.shader.valid() || it == index.end() ||
                   !(*it).matches(blam::tag_class_t::senv))
                    continue;
                auto senv =
                    (*it).template data<blam::shader::shader_env>(magic);
                if(!senv.has_value() ||
                   (static_cast<u16>(senv.value()[0].reflection.flags) &
                    static_cast<u16>(blam::shader::shader_env::
                                         reflection_flags::dynamic_mirror)) ==
                       0)
                    continue;
                auto verts = mirror.vertices.data(bsp_magic);
                if(!verts.has_value() || verts.value().empty())
                    continue;
                BSPItem::Mirror m{
                    .plane   = Vecf4(mirror.plane, mirror.d),
                    .cluster = static_cast<u32>(out.clusters.size()),
                    .bmin    = verts.value()[0],
                    .bmax    = verts.value()[0],
                };
                for(Vecf3 const& v : verts.value())
                    m.bmin = glm::min(m.bmin, v), m.bmax = glm::max(m.bmax, v);
                out.mirrors.push_back(m);
            }
        out.clusters.push_back({
            .cluster = &cluster,
            .fog     = fog_of(cluster.fog),
        });
        BSPItem::Cluster& it          = out.clusters.back();
        auto              portal_idxs = cluster.portals.data(bsp_magic).value();
        auto subclusters = cluster.sub_clusters.data(bsp_magic).value();
        for(auto const& portal_idx : portal_idxs)
        {
            auto const&     p     = portals[portal_idx];
            auto            verts = p.vertices.data(bsp_magic);
            BSPItem::Portal entry;
            entry.data = &p;
            if(verts.has_value())
                entry.vertices.assign(
                    verts.value().begin(), verts.value().end());
            it.portals.push_back(std::move(entry));
        }
        for(blam::bsp::subcluster const& sub : subclusters)
        {
            auto indices  = sub.indices.data(bsp_magic).value();
            auto [p1, p2] = sub.bounds.points();
            /* 16-vertex wire box tracing all 12 edges of the subcluster AABB,
             * appended through the shared debug-marker cursor. */
            DebugDraw box = debug_markers->create_box(p1, p2, Vecf3(0, 1, 0));
            out.portals.push_back(box.data);
            it.sub.push_back(
                BSPItem::Subcluster{
                    .cluster         = &sub,
                    .indices         = indices,
                    .debug_color_idx = box.color_ptr,
                });
        }
    }

    /* Build flat sorted subcluster list for find_cluster().
     * Sorted by volume ascending so find_cluster() can return on first hit. */
    {
        out.sorted_subclusters.reserve(out.clusters.size() * 4);
        for(u32 ci = 0; ci < static_cast<u32>(out.clusters.size()); ci++)
        {
            auto const& cluster = out.clusters[ci];
            for(u32 si = 0; si < static_cast<u32>(cluster.sub.size()); si++)
            {
                auto [p1, p2] = cluster.sub[si].cluster->bounds.points();
                out.sorted_subclusters.push_back({
                    .bmin        = glm::min(p1, p2),
                    .bmax        = glm::max(p1, p2),
                    .cluster_idx = ci,
                    .sub_idx     = si,
                });
            }
        }
        std::sort(
            out.sorted_subclusters.begin(),
            out.sorted_subclusters.end(),
            [](BSPItem::FlatSubcluster const& a,
               BSPItem::FlatSubcluster const& b) {
                auto da = a.bmax - a.bmin;
                auto db = b.bmax - b.bmin;
                return (da.x * da.y * da.z) < (db.x * db.y * db.z);
            });
    }

    /* NOTE: the `cluster_data` blob (cluster_data_size bytes after the cluster
     * array) was previously read as a precomputed PVS bitset. Halo CE has no
     * such PVS — visibility is portal-walked at runtime — and the bytes there
     * are not a per-cluster bitmask (and the read location was out of bounds).
     * Culling uses portal_visible_set; the blob is intentionally not decoded.
     */

    /* Collision surface mesh for the physics subsystem; tree queries
     * (point→cluster, hitscan) go through section/bsp_magic on demand. */
    if(auto collision =
           section.collision_header.data(bsp_magic, blam::single_value);
       collision.has_value())
    {
        auto const& coll = *collision.value();
        if(auto surfaces = coll.surfaces.data(bsp_magic); surfaces.has_value())
            out.coll_surfaces = surfaces.value();
        if(auto edges = coll.edges.data(bsp_magic); edges.has_value())
            out.coll_edges = edges.value();
        if(auto verts = coll.vertices.data(bsp_magic); verts.has_value())
            out.coll_vertices = verts.value();
        Span<blam::globals::material const> kinds;
        if(auto globals = index.tag_of("globals\\globals"); globals.has_value())
            if(auto data = (*globals)->template data<blam::globals::globals>(magic); data.has_value())
                if(auto list = data.value()[0].materials.data(magic); list.has_value())
                    kinds = list.value();
        if(auto materials = section.collision_materials.data(bsp_magic); materials.has_value())
            for(auto const& material : materials.value())
            {
                f32  scale  = 1.f;
                auto shader = index.find(material.shader);
                if(material.shader.valid() && shader != index.end())
                    if(auto surface = (*shader).template data<blam::shader::radiosity_properties>(magic);
                       surface.has_value())
                        if(auto const kind = static_cast<size_t>(surface.value()[0].physics);
                           kind < kinds.size() && kinds[kind].ground_friction_scale > 0.f)
                            scale = kinds[kind].ground_friction_scale;
                out.coll_ground_friction.push_back(scale);
            }
        if(auto const slick = std::count_if(
               out.coll_ground_friction.begin(), out.coll_ground_friction.end(), [](f32 f) { return f != 1.f; }))
            cDebug("BSP: {} of {} collision materials change vehicle traction", slick, out.coll_ground_friction.size());
        cDebug(
            "BSP tree: {} nodes, {} planes, {} render leaves",
            coll.nodes_3d.count,
            coll.planes.count,
            section.leaves.count);
    }
    {
        u32 total = 0, degenerate = 0;
        for(auto const& cluster : out.clusters)
            for(auto const& portal : cluster.portals)
            {
                total++;
                if(portal.vertices.size() < 3)
                    degenerate++;
            }
        cDebug(
            "BSP portals: {} in cluster lists, {} global, {} with <3 vertices",
            total,
            portals.size(),
            degenerate);
    }

    /* TODO: Find link between indices in cluster and submeshes */

    //        auto submeshes      = section.lightmaps.data(bsp_magic);
    auto surfaces_      = section.surfaces.data(bsp_magic);
    auto lightmaps_     = section.lightmaps.data(bsp_magic);
    auto leaves_        = section.leaves.data(bsp_magic);
    auto leaf_surfaces_ = section.leaf_surfaces.data(bsp_magic);
    auto clusters_      = section.clusters.data(bsp_magic);

    if(surfaces_.has_error() || lightmaps_.has_error() || leaves_.has_error() ||
       leaf_surfaces_.has_error() || clusters_.has_error())
    {
        cWarning("BSP: a render block lies outside the map");
        return {};
    }

    auto surfaces      = surfaces_.value();
    auto lightmaps     = lightmaps_.value();
    auto leaves        = leaves_.value();
    auto leaf_surfaces = leaf_surfaces_.value();
    auto clusters      = clusters_.value();

    cDebug(
        "Surfaces={} lightmaps={} leaves={} leaf_surfaces={} nodes={} "
        "clusters={}",
        surfaces.size(),
        lightmaps.size(),
        leaves.size(),
        leaf_surfaces.size(),
        section.nodes.count,
        clusters.size());

    std::map<i32, std::vector<blam::vert::face const*>> node_surfaces;

    for(auto const& assoc : leaf_surfaces)
    {
        if(assoc.surface > surfaces.size())
            Throw(std::out_of_range("surface idx out of bounds"));
        node_surfaces[assoc.node].push_back(&surfaces[assoc.surface]);
    }

    std::map<i32, std::vector<std::pair<u16, u16>>> cluster_surfaces;
    u16                                             max_reference = 0;

    for(auto const& leaf : leaves)
    {
        if(leaf.surface_reference_count < 1)
            continue;
        max_reference = std::max<u16>(
            max_reference,
            leaf.surface_reference_index + leaf.surface_reference_count);
        cluster_surfaces[leaf.cluster].push_back(
            {leaf.surface_reference_index, leaf.surface_reference_count});
        //            cDebug(
        //                "Leaf {} contains {}+{} surfaces in cluster {}",
        //                &leaf - leaves.data(),
        //                leaf.surface_reference_index,
        //                leaf.surface_reference_count,
        //                leaf.cluster);
    }

    cDebug("Max referenced surface index: {}", max_reference);
    cDebug("Nodes with surfaces: {}", node_surfaces.size());
    cDebug("Clusters with surfaces: {}", cluster_surfaces.size());

    /* Build authoritative face → cluster map using the leaf hierarchy.
     * leaf.cluster names the cluster; leaf.surface_reference_{index,count}
     * index into leaf_surfaces[]; leaf_surface.surface is the face index
     * into header.surfaces (same index space as material::surfaces.count). */
    /* A face referenced from the leaves of more than one cluster straddles a
     * cluster boundary (large terrain faces do this constantly); it must stay
     * visible whenever ANY of those clusters is. Keep the full owner set per
     * face — assigning whichever cluster wrote last used to punch holes in
     * the ground next to the camera, and dropping the assignment entirely
     * left an always-visible checkerboard of terrain chunks when everything
     * around them was occluded. */
    std::vector<std::vector<u16>> face_clusters(surfaces.size());
    const auto add_face_cluster = [&face_clusters](u32 fi, u32 cid) {
        if(fi >= face_clusters.size())
            return;
        auto& owners = face_clusters[fi];
        u16   cid16  = static_cast<u16>(cid);
        if(std::find(owners.begin(), owners.end(), cid16) == owners.end())
            owners.push_back(cid16);
    };
    for(auto const& leaf : leaves)
    {
        if(leaf.cluster < 0)
            continue;
        u32 cid = static_cast<u32>(leaf.cluster);
        u16 ref_end =
            leaf.surface_reference_index + leaf.surface_reference_count;
        for(u16 ri = leaf.surface_reference_index; ri < ref_end; ri++)
        {
            if(ri >= leaf_surfaces.size())
                break;
            add_face_cluster(leaf_surfaces[ri].surface, cid);
        }
    }

    /* Build face → (cluster, subcluster) map from the subcluster index lists.
     * Each subcluster stores the global face indices (into header.surfaces)
     * that fall within its AABB.  This gives a finer split than the
     * cluster-only leaf map: one ECS entity per (material × subcluster) instead
     * of per (material × cluster), so the occluder can cull per-AABB rather
     * than per-cluster. */
    constexpr u32 kInvalid = std::numeric_limits<u32>::max();
    using SubclusterKey =
        std::pair<u32, u32>; /* (cluster_idx, subcluster_idx) */

    std::vector<SubclusterKey> face_subcluster(
        surfaces.size(), {kInvalid, kInvalid});
    for(u32 ci = 0; ci < out.clusters.size(); ci++)
    {
        for(u32 si = 0; si < out.clusters[ci].sub.size(); si++)
        {
            for(u32 fi : out.clusters[ci].sub[si].indices)
            {
                if(fi >= face_subcluster.size())
                    continue;
                auto& key = face_subcluster[fi];
                add_face_cluster(fi, ci);
                if(key.first == kInvalid)
                    key = {ci, si};
                else if(key.first != ci)
                    /* Straddles clusters: the owner set (face_clusters) does
                     * the culling; no single subcluster AABB applies. */
                    key = {kInvalid, kInvalid};
                else if(key.second != si)
                    /* Multiple subclusters of one cluster: cull by cluster
                     * PVS only, not by a single subcluster AABB. */
                    key.second = kInvalid;
            }
        }
    }

    for(auto& owners : face_clusters)
        std::sort(owners.begin(), owners.end());

    /* First, load up the vertices into the vertex buffer
     * We leave references to where they are in the vertex_ranges map
     * Later we want to point to them from each of the leaves
     */
    std::map<u64, std::pair<u16, u16>>                           vertex_ranges;
    std::map<u64, std::pair<u16, u16>>                           index_ranges;
    std::map<u64, std::pair<generation_idx_t, generation_idx_t>> lightmap_refs;
    for(auto const& lightmap : lightmaps)
    {
        auto light_bitm =
            bitm_cache.predict(section.lightmap_, lightmap.lightmap_idx);

        auto materials_r = lightmap.materials.data(bsp_magic);
        if(materials_r.has_error())
            return {};
        auto materials = materials_r.value();
        out.groups.emplace_back();
        auto& group = out.groups.back();

        for(blam::bsp::material const& mat : materials)
        {
            auto shader    = shader_cache.predict(mat.shader);
            auto vertex_id = lightmap.lightmap_idx |
                             (static_cast<u64>(mat.shader.tag_id.value()) << 32);

            auto [vr, lr] = [&] {
                if constexpr(std::is_same_v<V, blam::mcc_version_t>)
                {
                    using lv = blam::bsp::material::pc_light_vertex;
                    blam::vertex_reference<libc_types::u8, blam::xbox_t>
                        vref{}, lref{};
                    u32 vsz     = mat.pc.count * mat.vertex_size();
                    u32 vend    = mat.pc.padding2[0];
                    vref.count  = vsz;
                    vref.offset = mcc_vert_base + vend - vsz;
                    lref.count  = mat.pc.count * sizeof(lv);
                    lref.offset = mcc_vert_base + vend;
                    return std::pair(
                        vref.data(vertex_magic), lref.data(vertex_magic));
                } else
                    return std::pair(
                        mat.vertices().data(bsp_magic),
                        mat.light_verts().data(bsp_magic));
            }();
            auto const faces_r = mat.indices(section).data(bsp_magic);
            if(!vr.has_value() || !lr.has_value() || !faces_r.has_value())
            {
                cWarning("BSP: material {} has no vertices or faces", mat.shader.tag_id.value());
                continue;
            }
            auto vertices       = vr.value();
            auto light_vertices = lr.value();

            vertex_ranges[vertex_id] = {vert_ptr, vertices.size()};
            index_ranges[vertex_id] = {mat.surfaces.count, mat.surfaces.offset};
            lightmap_refs[vertex_id] = {light_bitm, shader};
            add_light_probe(
                out,
                mat,
                light_bitm,
                shader,
                vertices,
                light_vertices,
                faces_r);

            std::copy(
                vertices.begin(),
                vertices.end(),
                vert_buffer.begin() + vert_ptr);
            if constexpr(std::is_same_v<V, blam::xbox_version_t>)
                if(snorm8_normals)
                {
                    using xvert = blam::vert::vertex<blam::vert::compressed>;
                    auto* dest  = reinterpret_cast<xvert*>(
                        vert_buffer.data() + vert_ptr);
                    auto  count = vertices.size_bytes() / sizeof(xvert);
                    for(auto i : range<size_t>(count))
                        repack_normals_snorm8(dest[i]);
                }
            std::copy(
                light_vertices.begin(),
                light_vertices.end(),
                light_buffer.begin() + light_ptr);

            /* Split material faces into sub-meshes by (owner cluster set ×
             * subcluster). Single-owner faces keep their subcluster split as
             * before; boundary-straddling faces group by their full owner set
             * so the occluder can hide them when no owner is visible.
             * Faces with no owner at all (empty set) are always visible. */
            auto faces     = faces_r.value();
            u32  mat_start = mat.surfaces.count;
            u32  mat_end   = mat_start + mat.surfaces.offset;
            u32  vert_base = vert_ptr / mat.vertex_size();
            u32  vert_size = mat.vertex_size();

            struct ChunkKey
            {
                std::vector<u16> owners;
                u32              subcluster;

                bool operator<(ChunkKey const& other) const
                {
                    if(owners != other.owners)
                        return owners < other.owners;
                    return subcluster < other.subcluster;
                }
            };

            std::map<ChunkKey, std::vector<u32>> sub_faces;
            for(u32 fi = mat_start; fi < mat_end; fi++)
            {
                std::vector<u16> owners = fi < face_clusters.size()
                                              ? face_clusters[fi]
                                              : std::vector<u16>{};
                u32              sid    = kInvalid;
                if(owners.size() == 1 && fi < face_subcluster.size() &&
                   face_subcluster[fi].first == owners.front())
                    sid = face_subcluster[fi].second;
                sub_faces[ChunkKey{std::move(owners), sid}].push_back(fi);
            }

            for(auto const& [key, face_idxs] : sub_faces)
            {
                auto const& [owners, sid] = key;
                u32 cid = owners.size() == 1 ? static_cast<u32>(owners.front())
                                             : kInvalid;
                u32 sub_start = element_ptr;
                /* Chunk AABB from the chunk's own vertices; both vertex
                 * layouts (compressed/uncompressed) start with Vecf3
                 * position. */
                Vecf3 bmin{std::numeric_limits<f32>::max()};
                Vecf3 bmax{std::numeric_limits<f32>::lowest()};
                bool  has_bounds = false;
                for(u32 fi : face_idxs)
                {
                    auto const& face            = faces[fi - mat_start];
                    element_buffer[element_ptr] = face;
                    element_ptr++;
                    for(u32 k = 0; k < 3; k++)
                    {
                        size_t voff = static_cast<size_t>(face[k]) * vert_size;
                        if(voff + sizeof(Vecf3) > vertices.size_bytes())
                            continue;
                        Vecf3 pos{};
                        std::memcpy(
                            &pos, vertices.data() + voff, sizeof(Vecf3));
                        bmin       = glm::min(bmin, pos);
                        bmax       = glm::max(bmax, pos);
                        has_bounds = true;
                    }
                }

                group.meshes.emplace_back();
                auto& mesh = group.meshes.back();
                mesh.mesh  = &mat;
                mesh.draw  = {
                     .elements =
                        {
                             .count  = static_cast<u32>(face_idxs.size() * 3),
                             .offset = sub_start * sizeof(blam::vert::face),
                             .vertex_offset = vert_base,
                             .type          = semantic::type_t::u16,
                        },
                     .instances =
                        {
                             .count = 1,
                        },
                };
                mesh.shader         = shader_cache.predict(mat.shader);
                mesh.light_bitm     = light_bitm;
                mesh.cluster_idx    = cid;
                mesh.subcluster_idx = sid;
                mesh.clusters       = owners;
                mesh.bmin           = bmin;
                mesh.bmax           = bmax;
                mesh.has_bounds     = has_bounds;
            }

            vert_ptr += vertices.size_bytes();
            light_ptr += light_vertices.size_bytes();
        }
    }

    {
        u32 single = 0, multi = 0, unassigned = 0;
        for(auto const& grp : out.groups)
            for(auto const& m : grp.meshes)
                (m.clusters.empty()       ? unassigned
                 : m.clusters.size() == 1 ? single
                                          : multi)++;
        cDebug(
            "BSP mesh cluster assignment: {} single-cluster, {} multi-cluster,"
            " {} unassigned of {}",
            single,
            multi,
            unassigned,
            single + multi + unassigned);
    }

    return out;
}

template BSPItem BSPCache<halo_version>::predict_impl(
    const blam::bsp::info& bsp);

template<typename V>
ModelItem<V> ModelCache<V>::predict_impl(
    const blam::tagref_t& mod2, blam::mod2::mod2_lod lod, u32 permutations)
{
    auto _ = allocator->debug().scope("ModelCache");

    using namespace blam::mod2;

    blam::mod2::header<V> const* header = get_header(mod2);

    if(!header)
        return {};

    ModelItem<V> out;
    out.mesh   = {};
    out.header = header;
    out.tag    = &(*index.find(mod2));
    if(before_upload)
        before_upload();

    Span<const blam::shader::shader_desc> shaders;
    if(auto const& shaders_ = header->shaders.data(magic); shaders_.has_error())
        Throw(undefined_behavior("no shaders found"));
    else
        shaders = shaders_.value();

    blam::mod2::model_data_t model_data;
    if(auto model_data_ = header->model_at(lod, magic, permutations); model_data_.has_value())
        model_data = std::move(model_data_.value());
    else
        return {};
    //        auto const& geom =
    //        header[0].geometries.data(magic).value()[geom_idx];
    {
        //            out.mesh.header = &geom;

        //            for(auto const& model : geom.meshes(magic))
        bool const plant = is_plant(mod2.to_name().to_string(magic));
        std::vector<model_weld::source_t> welds;
        std::vector<u32>                  weld_triangles;
        u32 weld_first = 0; /* Vertex the model starts at */
        for(auto const* part : model_data.parts)
        {
            auto elements_ = index_data(*part);
            auto vertices_ = vertex_data(*part);

            if(!elements_.has_value() || !vertices_.has_value())
            {
                cWarning(
                    "Invalid element/vertex data for model: {0}",
                    mod2.to_name().to_string(magic));
                continue;
            }
            auto elements = elements_.value();
            auto source   = vertices_.value();

            if(elements.empty() || source.empty())
            {
                cWarning(
                    "Failed to get element/vertex data for model: {0}",
                    mod2.to_name().to_string(magic));
                continue;
            }

            using element_type = typename std::remove_const<
                typename decltype(elements)::value_type>::type;
            using vertex_type = typename std::remove_const<
                typename decltype(source)::value_type>::type;
            std::vector<vertex_type> vertices(source.begin(), source.end());

            out.mesh.sub.emplace_back();
            auto& draw_data         = out.mesh.sub.back();
            draw_data.header        = part;
            auto triangles = model_weld::strip_to_list(elements.data(), elements.size());
            draw_data.draw.elements = {
                .count         = static_cast<u32>(triangles.size()),
                .offset        = element_ptr,
                .vertex_offset = vert_ptr / sizeof(vertex_type),
                .type          = semantic::type_t::u16,
            };
            draw_data.draw.instances.count = 1;
            draw_data.shader =
                shader_cache.predict(shaders[part->shader_idx].ref);

            if(plant)
                if(auto leaves = shader_cache.find(draw_data.shader);
                   leaves != shader_cache.end() && leaves->second.two_sided())
                {
                    size_t const own = triangles.size();
                    add_leaves(vertices, triangles);
                    draw_data.lush_count = static_cast<u32>(triangles.size() - own);
                }

            auto vert_dest =
                (*vert_buffer.at(vert_ptr)).template as<vertex_type>();
            auto element_dest =
                (*element_buffer.at(element_ptr)).template as<element_type>();

            std::copy(vertices.begin(), vertices.end(), vert_dest.begin());
            if constexpr(std::is_same_v<V, blam::xbox_version_t>)
                if(snorm8_normals)
                    for(auto i : range<size_t>(vertices.size()))
                        repack_normals_snorm8(vert_dest[i]);
            std::copy(triangles.begin(), triangles.end(), element_dest.begin());

            if(plant)
                for(auto const& v : vertices)
                    out.plant_height = std::max(out.plant_height, v.position.z);

            if(!weld_buffer.empty())
            {
                size_t const first = welds.size();
                if(first == 0)
                    weld_first = vert_ptr / sizeof(vertex_type);
                Vecf2 const scale = header->uvscale;
                for(auto const& v : vertices)
                    if constexpr(std::is_same_v<V, blam::xbox_version_t>)
                        welds.push_back({
                            .position = v.position,
                            .normal   = blam::vertex_pack::unpack_11_11_10(v.normal),
                            .uv       = Vecf2(v.texcoord.x, v.texcoord.y) / 32767.f * scale,
                            .shader   = part->shader_idx,
                        });
                    else
                        welds.push_back({v.position, v.normal, v.texcoord * scale, part->shader_idx});
                for(auto i : triangles)
                    weld_triangles.push_back(static_cast<u32>(first + i));
                draw_data.texture_width = model_weld::texture_width(welds.data() + first, triangles);
            }

            /* Remap local node indices to global bone indices (PC only) */
            if constexpr(!std::is_same_v<V, blam::xbox_version_t>)
            {
                using flags_t = blam::mod2::model_flags_t;
                if(static_cast<u16>(header->flags) &
                   static_cast<u16>(flags_t::local_nodes))
                {
                    auto const* wrap = reinterpret_cast<
                        blam::mod2::part_wrap_header<V> const*>(part);
                    u8     node_count = wrap->unknown_2[3];
                    size_t vcount     = vertices.size();
                    if(node_count > 0)
                    {
                        /* Bound to this part's verts; vert_dest spans the rest
                         * of the shared buffer. */
                        for(size_t k = 0; k < vcount; k++)
                        {
                            auto& v = vert_dest[k];
                            if(v.weights.node0 < node_count)
                                v.weights.node0 =
                                    wrap->unknown_2[4 + v.weights.node0];
                            if(v.weights.node1 < node_count)
                                v.weights.node1 =
                                    wrap->unknown_2[4 + v.weights.node1];
                        }
                    }
                }
            }

            vert_ptr += vertices.size() * sizeof(vertex_type);
            element_ptr += triangles.size() * sizeof(element_type);
        }
        if(!welds.empty())
        {
            auto const made = model_weld::weld(welds, weld_triangles);
            auto       dest = (*weld_buffer.at(weld_first * sizeof(model_weld::vertex_t)))
                            .template as<model_weld::vertex_t>();
            std::copy(made.begin(), made.end(), dest.begin());
        }
    }

    if(auto bones_opt = header->bones.data(magic); bones_opt.has_value())
    {
        auto bones = bones_opt.value();
        u32  n     = static_cast<u32>(bones.size());
        out.inv_bind.resize(n);

        /* Compute world bind transforms by walking the parent chain.
         * Bones are stored in DFS order so parent index < child index. */
        std::vector<Matf4> world_bind(n);
        for(u32 i = 0; i < n; i++)
        {
            auto const& b = bones[i];
            /* Halo bone rotations are stored as the conjugate (inverse) of the
             * rotation GLM's forward kinematics expects, so conjugate them. */
            Quatf br = glm::conjugate(b.rotation);
            Matf4 local =
                glm::translate(Matf4(1), b.translation) * glm::mat4_cast(br);
            if(b.parent != blam::mod2::bone::invalid_bone && b.parent < i)
                world_bind[i] = world_bind[b.parent] * local;
            else
                world_bind[i] = local;

            /* inv_bind = inverse of world bind transform.
             * world_bind * inv(world_bind) = I, so the bind pose comes out as
             * identity and an unposed model needs no bone matrices at all. */
            out.inv_bind[i] = glm::inverse(world_bind[i]);
        }
    }

    return out;
}

template ModelItem<halo_version> ModelCache<halo_version>::predict_impl(
    const blam::tagref_t& mod2, blam::mod2::mod2_lod lod, u32 permutations);

template<typename V>
u32 ModelCache<V>::bone_count(generation_idx_t model_id)
{
    /* A model from before a map switch, still on a player who has not been
     * remounted yet: nothing to pose */
    if(model_id.gen < this->generation)
        return 0;
    return this->get(model_id).bone_count();
}

template u32 ModelCache<halo_version>::bone_count(generation_idx_t);

/* The animation a layer plays, rejecting what we cannot pose: a bad index,
 * or compressed frame data. */
template<typename V>
blam::antr::animation const* ModelCache<V>::find_animation(
    AnimationLayer const& layer)
{
    if(!layer.graph)
        return nullptr;

    auto anims_opt = layer.graph->animations.data(magic);
    if(!anims_opt.has_value())
        return nullptr;

    auto anims = anims_opt.value();
    if(layer.animation >= static_cast<u32>(anims.size()))
        return nullptr;

    auto const& anim = anims[layer.animation];
    if(frame_count(anim) == 0 || anim.frame_size < 0)
        return nullptr;

    return &anim;
}

/* One animation's node channels at `frame`, as node-local TRS */
template<typename V>
bool ModelCache<V>::sample_animation(
    blam::antr::animation const& anim,
    u32                          frame,
    u32                          node_count,
    std::vector<Quatf>&          rot,
    std::vector<Vecf3>&          trans,
    std::vector<f32>&            scale)
{
    auto default_bytes_opt = anim.default_data.data(magic);
    auto frame_bytes_opt   = anim.frame_data.data(magic);
    if(anim.is_compressed())
        return frame_bytes_opt.has_value() &&
               blam::antr::sample_compressed(
                   anim, frame_bytes_opt.value(), frame, node_count, rot, trans, &scale);
    if(!default_bytes_opt.has_value() ||
       (!frame_bytes_opt.has_value() && anim.frame_size > 0))
        return false;

    return blam::antr::sample_uncompressed(
        anim,
        default_bytes_opt.value(),
        frame_bytes_opt.has_value() ? frame_bytes_opt.value() : semantic::Span<const u8>{},
        frame,
        node_count,
        rot,
        trans,
        &scale);
}

/* Whether the foot frame came up between two frame positions, wrapping
 * through the loop start when the second is behind the first */
static bool foot_down(i32 foot, u32 count, f32 from, f32 to, f32 start)
{
    /* Turn animations count past their own end */
    if(foot < 0 || foot >= static_cast<i32>(count))
        return false;
    f32 const f = static_cast<f32>(foot);
    if(to >= from)
        return f > from && f <= to;
    return f > from || (f >= start && f <= to);
}

/* Whether a key frame was passed going from one frame position to the next;
 * inclusive of where the layer starts, so a key on frame 0 is heard */
static bool key_passed(i32 key, i32 count, f32 from, f32 to, f32 start)
{
    if(key < 0 || key >= count)
        return false;
    f32 const f = static_cast<f32>(key);
    if(to >= from)
        return f >= from && f < to;
    return f >= from || (f >= start && f < to);
}

template<typename V>
void ModelCache<V>::advance_playback(AnimationPlayback& anim, f32 delta)
{
    anim.footsteps = AnimationPlayback::no_feet;
    anim.cue_count = 0;

    /* Synced layers follow the heaviest one's phase */
    AnimationLayer* lead = nullptr;
    for(auto& layer : anim.layers)
        if(layer.sync && layer.active() &&
           (!lead || layer.weight > lead->weight))
            lead = &layer;
    f32 lead_phase = -1.f;

    std::array<AnimationLayer*, AnimationPlayback::max_layers> order{};
    size_t                                                     count = 0;
    if(lead)
        order[count++] = lead;
    for(auto& layer : anim.layers)
        if(&layer != lead)
            order[count++] = &layer;

    for(size_t i = 0; i < count; i++)
    {
        AnimationLayer& layer = *order[i];
        if(!layer.graph)
            continue;
        if(layer.target >= 0.f && layer.weight != layer.target)
        {
            f32 const step = layer.fade > 0.f ? layer.fade * delta : 1.f;
            layer.weight   = layer.weight < layer.target
                                 ? std::min(layer.target, layer.weight + step)
                                 : std::max(layer.target, layer.weight - step);
        }
        if(layer.weight <= 0.f && layer.target == 0.f)
        {
            layer = AnimationLayer{};
            continue;
        }
        if(!layer.active() || layer.paused || layer.finished ||
           layer.grid_columns > 0)
            continue;

        auto const* clip = find_animation(layer);
        if(!clip)
            continue;

        f32 const rate   = frame_rate(*clip);
        f32 const length = static_cast<f32>(frame_count(*clip)) / rate;
        f32 const before = layer.time * rate;
        bool const follower = layer.sync && lead && &layer != lead &&
                              lead_phase >= 0.f;
        if(follower)
            layer.time = lead_phase * length;
        else
            layer.time = std::max(0.f, layer.time + delta * layer.rate);

        if(layer.time >= length && layer.loop)
        {
            /* A looping animation restarts at loop_frame, not at zero. */
            f32 const start = static_cast<f32>(loop_frame(*clip)) / rate;
            f32 const span  = length - start;
            layer.time      = span > 0.f
                                  ? start + std::fmod(layer.time - start, span)
                                  : start;
        }
        if(&layer == lead)
            lead_phase = length > 0.f ? layer.time / length : 0.f;

        f32 const after = layer.time * rate;
        f32 const start = static_cast<f32>(loop_frame(*clip));
        u32 const count = frame_count(*clip);
        /* A blend's feet are the lead's, or they would double up */
        if(!follower)
        {
            if(auto const feet = foot_frames(*clip))
            {
                if(foot_down((*feet)[0], count, before, after, start))
                    anim.footsteps |= AnimationPlayback::left_foot;
                if(foot_down((*feet)[1], count, before, after, start))
                    anim.footsteps |= AnimationPlayback::right_foot;
            }
            if(auto const key = sound_key(*clip);
               key && anim.cue_count < anim.cues.size() &&
               key_passed(key->frame, static_cast<i32>(count), before, after, start))
                anim.cues[anim.cue_count++] = {layer.graph, static_cast<i16>(key->sound)};
        }
        if(layer.time < length)
            continue;

        if(layer.loop)
            continue;

        /* Chain where the tag says to, else hold the last frame. One step
         * per call, so a cyclic next_animation cannot spin. */
        if(auto const next = next_clip(*clip))
        {
            layer.animation = *next;
            layer.time      = 0.f;
        } else
        {
            layer.time     = length - 1.f / rate;
            layer.finished = true;
        }
    }
}

template void ModelCache<halo_version>::advance_playback(
    AnimationPlayback&, f32);

/* Exact where both agree, so unscaled nodes stay at 1 */
static f32 mix_scale(f32 a, f32 b, f32 t)
{
    return a == b ? a : glm::mix(a, b, t);
}

/* Blends `from` toward `to` by t, node by node */
static void mix_into(
    std::vector<Quatf>&       rot,
    std::vector<Vecf3>&       trans,
    std::vector<f32>&         scale,
    std::vector<Quatf> const& to_rot,
    std::vector<Vecf3> const& to_trans,
    std::vector<f32> const&   to_scale,
    f32                       t)
{
    for(size_t i = 0; i < rot.size(); i++)
    {
        rot[i]   = glm::slerp(rot[i], to_rot[i], t);
        trans[i] = glm::mix(trans[i], to_trans[i], t);
        scale[i] = mix_scale(scale[i], to_scale[i], t);
    }
}

/* Bilinear between the four grid frames around a layer's cell */
template<typename V>
bool ModelCache<V>::sample_grid(
    blam::antr::animation const& clip, AnimationLayer const& layer, u32 n)
{
    i32 const cols = layer.grid_columns;
    i32 const rows = std::max(1, static_cast<i32>(frame_count(clip)) / cols);
    f32 const x    = layer.grid_wrap
                         ? std::fmod(std::fmod(layer.cell.x, f32(cols)) + cols,
                                     f32(cols))
                         : std::clamp(layer.cell.x, 0.f, static_cast<f32>(cols - 1));
    f32 const y    = std::clamp(layer.cell.y, 0.f, static_cast<f32>(rows - 1));
    i32 const c0   = static_cast<i32>(x);
    i32 const r0   = static_cast<i32>(y);
    i32 const c1   = layer.grid_wrap ? (c0 + 1) % cols : std::min(c0 + 1, cols - 1);
    i32 const r1   = std::min(r0 + 1, rows - 1);
    f32 const fx   = x - static_cast<f32>(c0);
    f32 const fy   = y - static_cast<f32>(r0);

    auto frame = [&](i32 c, i32 r) {
        return static_cast<u32>(std::min(r * cols + c, static_cast<i32>(frame_count(clip)) - 1));
    };
    if(!sample_animation(clip, frame(c0, r0), n, m_layer_rot, m_layer_trans, m_layer_scale))
        return false;
    if(fx > 0.f && sample_animation(clip, frame(c1, r0), n, m_ref_rot, m_ref_trans, m_ref_scale))
        mix_into(m_layer_rot, m_layer_trans, m_layer_scale, m_ref_rot, m_ref_trans, m_ref_scale, fx);
    if(fy <= 0.f ||
       !sample_animation(clip, frame(c0, r1), n, m_row_rot, m_row_trans, m_row_scale))
        return true;
    if(fx > 0.f && sample_animation(clip, frame(c1, r1), n, m_ref_rot, m_ref_trans, m_ref_scale))
        mix_into(m_row_rot, m_row_trans, m_row_scale, m_ref_rot, m_ref_trans, m_ref_scale, fx);
    mix_into(m_layer_rot, m_layer_trans, m_layer_scale, m_row_rot, m_row_trans, m_row_scale, fy);
    return true;
}

template<typename V>
void ModelCache<V>::evaluate_pose(
    generation_idx_t         model_id,
    AnimationPlayback const& anim,
    Span<Matf4>              dest,
    f32                      lookahead)
{
    if(model_id.gen < this->generation)
        return;
    ModelItem<V>& item = this->get(model_id);

    u32 const n = item.bone_count();
    if(n == 0 || dest.size() < static_cast<ptrdiff_t>(n) || !item.header)
        return;

    /* A pose driven from outside is already in skinning space. */
    if(anim.external_pose.size() >= n)
    {
        std::copy_n(anim.external_pose.begin(), n, dest.begin());
        return;
    }

    /* In PC cache files antr::nodes is stripped, so the mod2 bone list is the
     * skeleton for both the parent chain and the bind pose. */
    auto bones_opt = item.header->bones.data(magic);
    if(!bones_opt.has_value() || bones_opt.value().size() < n)
        return;
    auto bones = bones_opt.value();

    /* With bone_nodes, pose the whole graph and read bones off its nodes */
    m_node_parents.clear();
    if(anim.bone_nodes.size() >= n && anim.graph)
        if(auto nodes = anim.graph->nodes.data(magic); nodes.has_value())
            for(auto const& node : nodes.value())
                m_node_parents.push_back(node.parent);
    bool const remap = !m_node_parents.empty();
    u32 const  k = remap ? static_cast<u32>(m_node_parents.size()) : n;
    auto       node_of = [&anim, remap](u32 bone) -> u32 {
        return remap ? static_cast<u32>(anim.bone_nodes[bone]) : bone;
    };

    /* Start from the bind pose: a layer that animates nothing then leaves
     * the model as its vertices already stand. */
    m_rot.assign(k, Quatf(1, 0, 0, 0));
    m_trans.assign(k, Vecf3(0));
    m_scale.assign(k, 1.f);
    for(u32 i = 0; i < n; i++)
    {
        if(node_of(i) >= k)
            continue;
        m_rot[node_of(i)]   = glm::conjugate(bones[i].rotation);
        m_trans[node_of(i)] = bones[i].translation;
    }

    f32 base_weight = 0.f;
    /* Base weight of world-relative clips, of all clips */
    f32 world_weight = 0.f, all_weight = 0.f;
    for(auto const& layer : anim.layers)
    {
        if(!layer.active())
            continue;

        auto const* clip = find_animation(layer);
        if(!clip)
            continue;
        if(clip->type == blam::antr::anim_type::base && !layer.animated_only)
        {
            all_weight += std::clamp(layer.weight, 0.f, 1.f);
            if(clip->is_world_relative())
                world_weight += std::clamp(layer.weight, 0.f, 1.f);
        }

        f32 const rate  = frame_rate(*clip);
        u32 const count = frame_count(*clip);

        if(layer.grid_columns > 0)
        {
            if(!sample_grid(*clip, layer, k))
                continue;
        } else
        {
            f32 time = layer.time;
            if(lookahead > 0.f && !layer.paused && !layer.finished)
            {
                f32 const length = static_cast<f32>(count) / rate;
                time += lookahead * layer.rate;
                if(time >= length)
                {
                    f32 const start =
                        static_cast<f32>(loop_frame(*clip)) / rate;
                    time = layer.loop && length > start
                               ? start + std::fmod(time - start, length - start)
                               : length - 1.f / rate;
                }
            }
            f32 const position = time * rate;
            u32       f0       = static_cast<u32>(position);
            if(f0 >= count)
                f0 = count - 1;
            u32 const f1    = f0 + 1 < count ? f0 + 1
                              : layer.loop   ? loop_frame(*clip)
                                             : f0;
            f32 const blend = position - std::floor(position);

            if(!sample_animation(*clip, f0, k, m_layer_rot, m_layer_trans, m_layer_scale))
                continue;

            /* Source runs at 30Hz, we do not, so ride between the two
             * frames. */
            if(f1 != f0 && blend > 0.f &&
               sample_animation(*clip, f1, k, m_ref_rot, m_ref_trans, m_ref_scale))
                mix_into(
                    m_layer_rot, m_layer_trans, m_layer_scale, m_ref_rot, m_ref_trans, m_ref_scale, blend);
        }


        f32 const w = std::clamp(layer.weight, 0.f, 1.f);

        using blam::anim::blend_t;
        using blam::anim::channel_t;
        auto const type = layer.animated_only && blend(*clip) == blend_t::base ? blend_t::replacement
                                                                                : blend(*clip);
        switch(type)
        {
        case blend_t::base:
        {
            /* Sets the whole skeleton; base layers average by weight, so
             * the first replaces the bind pose outright */
            if(w <= 0.f)
                break;
            base_weight += w;
            mix_into(
                m_rot, m_trans, m_scale, m_layer_rot, m_layer_trans, m_layer_scale, w / base_weight);
            break;
        }
        case blend_t::replacement:
            /* Only the nodes it animates; a lower layer keeps the rest. */
            for(u32 i = 0; i < k; i++)
            {
                if(animates(*clip, i, channel_t::rotation))
                    m_rot[i] = glm::slerp(m_rot[i], m_layer_rot[i], w);
                if(animates(*clip, i, channel_t::translation))
                    m_trans[i] = glm::mix(m_trans[i], m_layer_trans[i], w);
                if(animates(*clip, i, channel_t::scale))
                    m_scale[i] = mix_scale(m_scale[i], m_layer_scale[i], w);
            }
            break;
        case blend_t::overlay:
            /* Frames are deltas from the neutral pose (identity at an aim
             * grid's centre), added to what is already posed. */
            for(u32 i = 0; i < k; i++)
            {
                if(animates(*clip, i, channel_t::rotation))
                    m_rot[i] = m_rot[i] *
                               glm::slerp(Quatf(1, 0, 0, 0), m_layer_rot[i], w);
                if(animates(*clip, i, channel_t::translation))
                    m_trans[i] += m_layer_trans[i] * w;
                if(animates(*clip, i, channel_t::scale))
                    m_scale[i] *= mix_scale(1.f, m_layer_scale[i], w);
            }
            break;
        }
    }

    /* Bones are in DFS order, so a parent is always resolved before its
     * child. */
    m_world.assign(k, Matf4a(1));
    for(u32 i = 0; i < k; i++)
    {
        Matf4a local(glm::mat4_cast(m_rot[i]));
        for(u32 axis = 0; axis < 3; axis++)
            local[axis] *= m_scale[i];
        local[3] = Vecf4a(m_trans[i], 1.f);
        /* Graph roots name themselves or -1, neither below i */
        u32 parent = remap ? static_cast<u32>(m_node_parents[i])
                           : bones[i].parent;
        m_world[i] = (parent != blam::mod2::bone::invalid_bone && parent < i)
                         ? m_world[parent] * local
                         : local;
    }
    /* Root placed in the world by the clip: back into the object's space */
    if(world_weight > 0.f && world_weight * 2.f >= all_weight)
        for(auto& node : m_world)
            node = Matf4a(anim.object_inverse) * node;

    if(anim.reach)
    {
        auto const& reach = *anim.reach;
        auto const  bone  = [&](i16 b) {
            return b >= 0 && static_cast<u32>(b) < n ? node_of(static_cast<u32>(b)) : k;
        };
        u32 const anchor = bone(reach.anchor);
        auto const& action = anim.layers[AnimationPlayback::action_slot];
        f32 const   weight = action.active() && !action.finished ? 1.f - std::clamp(action.weight, 0.f, 1.f) : 1.f;
        if(anchor < k && weight > 0.f)
            reach_arm(
                m_world,
                [&](u32 i) {
                    return remap ? static_cast<u32>(m_node_parents[i]) : static_cast<u32>(bones[i].parent);
                },
                {bone(reach.arm[0]), bone(reach.arm[1]), bone(reach.arm[2])},
                Matf4(m_world[anchor] * Matf4a(item.inv_bind[static_cast<u32>(reach.anchor)])) *
                    reach.target,
                weight);
    }

    for(u32 i = 0; i < n; i++)
        dest[i] = node_of(i) < k
                      ? Matf4(m_world[node_of(i)] * Matf4a(item.inv_bind[i]))
                      : Matf4(1);
}

template void ModelCache<halo_version>::evaluate_pose(
    generation_idx_t, AnimationPlayback const&, Span<Matf4>, f32);

template<typename V>
ShaderItem ShaderCache<V>::predict_impl(const blam::tagref_t& shader)
{
    auto _ = bitm_cache.allocator->debug().scope("ShaderCache");

    using blam::tag_class_t;
    using namespace blam::shader;

    if(!shader.valid())
        return {};

    auto it                    = index.find(shader);
    C_UNUSED(auto shader_name) = shader.to_name().to_string(magic);

    if(it == index.end())
        return {};

    ShaderItem out = {};
    out.tag        = &(*it);
    out.tag_class  = shader.class_id();
    out.header     = extract_shader<blam::shader::radiosity_properties>(it);

    switch(shader.class_id())
    {
    case tag_class_t::senv: {
        auto const& shader_model = *extract_shader<shader_env>(it);

        out.senv.base_bitm    = get_bitm_idx(shader_model.diffuse.base);
        out.senv.primary_bitm = get_bitm_idx(shader_model.diffuse.primary.map);
        out.senv.secondary_bitm =
            get_bitm_idx(shader_model.diffuse.secondary.map);
        out.senv.micro_bitm = get_bitm_idx(shader_model.diffuse.micro.map);

        out.senv.self_illum = get_bitm_idx(shader_model.self_illum.map.map);
        out.senv.bump       = get_bitm_idx(shader_model.bump.map);
        out.senv.reflection_bitm =
            get_bitm_idx(shader_model.reflection.reflection);

        auto parallax_layer = [this](auto const& ref) {
            if(!textures || !ref.valid())
                return -1;
            return (*textures)[TexturePack::height].layer_of(ref.to_name().to_string(magic));
        };
        out.senv.parallax[0] = parallax_layer(shader_model.bump.map);
        out.senv.parallax[1] = parallax_layer(shader_model.diffuse.primary.map);
        out.senv.parallax[2] = parallax_layer(shader_model.diffuse.secondary.map);
        /* The pack's own normals for a bump map replace it, at its scale */
        if(auto pack = bitm_cache.pack_image(shader_model.bump.map, TexturePack::normal); pack.valid())
        {
            out.senv.bump         = pack;
            out.senv.bump_is_pack = true;
            out.senv.pack_scale   = shader_model.bump.scale;
        } else if(!shader_model.bump.map.valid())
        {
            out.senv.bump         = bitm_cache.pack_image(shader_model.diffuse.base, TexturePack::normal);
            out.senv.bump_is_pack = out.senv.bump.valid();
            out.senv.pack_scale   = 1.f;
            if(out.senv.bump_is_pack)
                out.senv.parallax[0] = parallax_layer(shader_model.diffuse.base);
            /* A floor's pattern can live in its one detail map, the base only tinting it */
            auto const& detail = shader_model.diffuse.primary;
            if(!out.senv.bump_is_pack && detail.map.valid() && !shader_model.diffuse.secondary.map.valid())
                if(auto pack = bitm_cache.pack_image(detail.map, TexturePack::normal); pack.valid())
                {
                    out.senv.bump         = pack;
                    out.senv.bump_is_pack = true;
                    out.senv.pack_scale   = detail.scale;
                    out.senv.parallax[0]  = parallax_layer(detail.map);
                }
        }

        break;
    }
    case tag_class_t::soso: {
        blam::shader::shader_model const& shader_model =
            *extract_shader<blam::shader::shader_model>(it);

        out.soso.base_bitm   = get_bitm_idx(shader_model.maps.base);
        out.soso.multi_bitm  = get_bitm_idx(shader_model.maps.multipurpose);
        out.soso.detail_bitm = get_bitm_idx(shader_model.maps.detail.map);
        out.soso.reflection_bitm =
            get_bitm_idx(shader_model.reflection.reflection);
        out.soso.surface = textures && shader_model.maps.base.valid()
            ? (*textures)[TexturePack::surface].layer_of(shader_model.maps.base.to_name().to_string(magic))
            : -1;
        out.soso.relief = textures && shader_model.maps.base.valid() && is_uneven(shader_model.physics)
            ? (*textures)[TexturePack::relief].layer_of(shader_model.maps.base.to_name().to_string(magic))
            : -1;
        out.soso.normal_bitm = bitm_cache.pack_image(shader_model.maps.base, TexturePack::normal);
        if(textures && !out.soso.normal_bitm.valid())
        {
            out.soso.normal_bitm      = bitm_cache.pack_image(shader_model.maps.detail.map, TexturePack::normal);
            out.soso.normal_is_detail = out.soso.normal_bitm.valid();
        }
        out.soso.mask_bitm   = bitm_cache.pack_image(shader_model.maps.base, TexturePack::mask);

        break;
    }
    case tag_class_t::schi: {
        auto const& shader_model =
            *extract_shader<shader_chicago<blam::pc_version_t>>(it);

        if(auto maps = shader_model.maps.data(magic); maps.has_value())
        {
            u8 i = 0;
            for(chicago::map_t const& map : maps.value())
            {
                out.schi.maps.at(i++) = get_bitm_idx(map.map.map);
            }
        }
        if(auto layers = shader_model.layers.data(magic); layers.has_value())
        {
            u8 i = 0;
            for(auto const& layer : layers.value())
                out.schi.layers.at(i++) = predict(layer);
        }

        break;
    }
    case tag_class_t::scex: {
        auto const& shader_model =
            *extract_shader<shader_chicago_extended<blam::pc_version_t>>(it);

        if(auto maps4 = shader_model.maps_4stage.data(magic); maps4.has_value())
        {
            u8 i = 0;
            for(chicago::map_t const& map : maps4.value())
                out.scex.maps.at(i++) = get_bitm_idx(map.map.map);
        }
        if(auto layers = shader_model.layers.data(magic); layers.has_value())
        {
            u8 i = 0;
            for(auto const& layer : layers.value())
                out.scex.layers.at(i++) = predict(layer);
        }

        break;
    }
    case tag_class_t::sgla: {
        shader_glass const& shader_model = *extract_shader<shader_glass>(it);
        out.sgla.diffuse         = get_bitm_idx(shader_model.diffuse.map.map);
        out.sgla.reflection_cube = get_bitm_idx(shader_model.reflection.map);
        out.sgla.bump = get_bitm_idx(shader_model.reflection.bump_map.map);
        break;
    }
    case tag_class_t::swat: {
        shader_water const& shader_model = *extract_shader<shader_water>(it);

        out.swat.base       = get_bitm_idx(shader_model.base);
        out.swat.reflection = get_bitm_idx(shader_model.reflection_map);
        out.swat.bump       = get_bitm_idx(shader_model.ripple.map);

        break;
    }
    case tag_class_t::spla: {
        auto const& shader_model = *extract_shader<shader_plasma>(it);
        out.spla.primary_noise =
            get_bitm_idx(shader_model.primary_noise.noise.map);
        out.spla.secondary_noise =
            get_bitm_idx(shader_model.secondary_noise.noise.map);
        break;
    }
    case tag_class_t::smet: {
        auto const& shader_model = *extract_shader<shader_meter>(it);
        out.smet.map             = get_bitm_idx(shader_model.map);
        break;
    }
    case tag_class_t::sotr: {
        shader_transparent const& shader_model =
            *extract_shader<shader_transparent>(it);

        if(auto maps = shader_model.maps.data(magic); maps.has_value())
        {
            u32 i = 0;
            for(shader_transparent::map_t const& map : maps.value())
                out.sotr.maps.at(i++) = get_bitm_idx(map.map.map);
        }

        break;
    }
    default:
        Throw(undefined_behavior("unhandled shader type"));
    }

    return out;
}

template ShaderItem ShaderCache<halo_version>::predict_impl(
    const blam::tagref_t& shader);

/* A meter's fill comes from one of the object's exported functions. Nothing
 * here runs object logic, so the debug values stand in; a meter naming no
 * source (all of the stock ones) gets meter_value. */
template<typename V>
std::array<f32, 4> ShaderCache<V>::resolved_functions(
    std::optional<material_context> const& context) const
{
    auto const*        params = bitm_cache.params;
    std::array<f32, 4> out{{0.f, 0.f, 0.f, 0.f}};
    for(auto i : range<size_t>(4))
    {
        if(context.has_value() && context->object_function[i] >= 0.f)
            out[i] = context->object_function[i];
        else if(params)
            out[i] = params->object_function[i];
    }
    return out;
}

template<typename V>
f32 ShaderCache<V>::meter_value_of(
    blam::shader::animation_src            src,
    std::optional<material_context> const& context) const
{
    using blam::shader::animation_src;

    auto const* params    = bitm_cache.params;
    auto const  functions = resolved_functions(context);
    switch(src)
    {
    case animation_src::A_out:
        return functions[0];
    case animation_src::B_out:
        return functions[1];
    case animation_src::C_out:
        return functions[2];
    case animation_src::D_out:
        return functions[3];
    default:
        if(context.has_value() && context->meter_value >= 0.f)
            return context->meter_value;
        return params ? params->meter_value : 0.f;
    }
}

template<typename V>
void ShaderCache<V>::first_map_cube(
    materials::shader_data&         mat,
    blam::shader::chicago::map_type type,
    generation_idx_t const&         map)
{
    if(type == blam::shader::chicago::map_type::map_2d || !map.valid())
        return;
    mat.lightmap.reflection = bitm_cache.get_atlas_layer(map);
    mat.lightmap.meta2 |= static_cast<u32>(type) << 8;
}

template<typename V>
void ShaderCache<V>::populate_material(
    materials::shader_data&            mat,
    const generation_idx_t&            shader_id,
    const typing::vector_types::Vecf2& base_map_scale,
    std::optional<material_context>    context)
{
    using blam::tag_class_t;
    using namespace blam::shader;
    using enum_helpers::feval;

    ShaderItem const& shader = find(shader_id)->second;

    mat = {};

    switch(shader.tag_class)
    {
    case tag_class_t::scex: {
        shader_chicago_extended<blam::pc_version_t> const* info =
            shader.header->as<
                blam::shader::shader_chicago_extended<blam::pc_version_t>>();

        auto maps = info->maps_4stage.data(magic).value();
        for(auto i : range<>(4))
        {
            auto id = shader.scex.maps.at(i);
            if(!shader.scex.maps.at(i).valid())
                continue;
            BitmapItem const& bitm =
                *bitm_cache.assign_atlas_data(mat.maps[i], id);
            chicago::map_t const& map = maps[i];
            mat.maps[i].uv_scale      = map.map.uv_scale * base_map_scale;
            mat.maps[i].bias          = bitm.image.bias - 2.f;

            u16 flags = static_cast<u8>(map.color_func) |
                        (static_cast<u8>(map.alpha_func) << 4);
            mat.lightmap.meta1 |= flags << (i * 8);
        }

        mat.lightmap.meta2 = static_cast<u32>(info->transparent.blend_function);
        first_map_cube(mat, info->transparent.first_map_type, shader.scex.maps.at(0));

        mat.material.material = materials::id::scex;
        break;
    }
    case tag_class_t::schi: {
        shader_chicago<blam::pc_version_t> const* info =
            shader.header
                ->as<blam::shader::shader_chicago<blam::pc_version_t>>();

        auto maps = info->maps.data(magic).value();
        /* A numeric counter: the first map's frames are digits, and the
         * part shows one digit of the first function times the limit */
        bool const numeric =
            (static_cast<u8>(info->transparent.flags) &
             static_cast<u8>(chicago::flags_t::numeric)) != 0 &&
            context && context->object_function[0] >= 0.f && !maps.empty();
        for(auto i : range<>(4))
        {
            auto id = shader.schi.maps.at(i);
            if(!shader.schi.maps.at(i).valid())
                continue;
            if(numeric && i == 0)
            {
                u32 const limit = std::max<u32>(info->transparent.numeric_counter_limit, 1);
                u32       n     = static_cast<u32>(std::lround(
                    std::clamp(context->object_function[0], 0.f, 1.f) * limit));
                if(static_cast<u32>(info->ex_flags) &
                   static_cast<u32>(chicago::extra_flags::numeric_countdown_timer))
                    n = limit - n;
                for(u8 place = 0; place < context->numeric_place; place++)
                    n /= 10;
                if(auto digit = bitm_cache.resolve(maps[0].map.map, static_cast<i16>(n % 10));
                   digit.valid())
                    id = digit;
            }
            BitmapItem const& bitm =
                *bitm_cache.assign_atlas_data(mat.maps[i], id);
            chicago::map_t const& map = maps[i];
            mat.maps[i].uv_scale      = map.map.uv_scale * base_map_scale;
            mat.maps[i].bias          = bitm.image.bias - 2.f;

            u16 flags = static_cast<u8>(map.color_func) |
                        (static_cast<u8>(map.alpha_func) << 4);
            mat.lightmap.meta1 |= flags << (i * 8);
        }

        mat.lightmap.meta2 = static_cast<u32>(info->transparent.blend_function);
        first_map_cube(mat, info->transparent.first_map_type, shader.schi.maps.at(0));

        mat.material.material = materials::id::schi;
        break;
    }
    case tag_class_t::senv: {
        shader_env const* info = shader.header->as<blam::shader::shader_env>();

        auto base =
            bitm_cache.assign_atlas_data(mat.maps[0], shader.senv.base_bitm);
        if(base)
        {
            mat.maps[0].uv_scale = Vecf2{1};
            mat.maps[0].bias     = base->image.bias;
        }

        auto* primary =
            bitm_cache.assign_atlas_data(mat.maps[2], shader.senv.primary_bitm);
        if(primary)
        {
            mat.maps[2].uv_scale = Vecf2(info->diffuse.primary.scale);
            mat.maps[2].bias     = primary->image.bias;
        }

        auto* secondary = bitm_cache.assign_atlas_data(
            mat.maps[3], shader.senv.secondary_bitm);
        if(secondary)
        {
            mat.maps[3].uv_scale = Vecf2(info->diffuse.secondary.scale);
            mat.maps[3].bias     = secondary->image.bias;
        }

        auto* bump =
            bitm_cache.assign_atlas_data(mat.maps[4], shader.senv.bump);
        if(bump)
        {
            mat.maps[4].uv_scale = Vecf2(shader.senv.bump_is_pack ? shader.senv.pack_scale : info->bump.scale);
            mat.maps[4].bias     = bump->image.bias;
        }

        mat.material.material = materials::id::senv;
        mat.material.flags    = static_cast<u32>(info->flags) |
                             static_cast<u32>(info->shader_type) << 4;

        mat.material.flags |= (primary && secondary ? 1 : 0) << 9;
        mat.material.flags |= (bump && shader.senv.bump_is_pack ? 1 : 0) << 24;

        mat.material.flags |= static_cast<u32>(info->diffuse.detail_function)
                              << 20;
        mat.material.flags |= static_cast<u32>(info->diffuse.micro_function)
                              << 22;

        // Self-illum takes map slot 1 when present; micro otherwise.
        if(shader.senv.self_illum.valid())
        {
            auto* si = bitm_cache.assign_atlas_data(
                mat.maps[1], shader.senv.self_illum);
            if(si)
                mat.maps[1].uv_scale = Vecf2(info->self_illum.map.scale);
            mat.lightmap.meta1 = 1;
        } else
        {
            auto* micro = bitm_cache.assign_atlas_data(
                mat.maps[1], shader.senv.micro_bitm);
            if(micro)
            {
                mat.maps[1].uv_scale = Vecf2(info->diffuse.micro.scale);
                mat.maps[1].bias     = micro->image.bias;
            }
            mat.material.flags |= (micro ? 1 : 0) << 10;
            mat.lightmap.meta1 = 0;
        }
        mat.material.inputs1[0] = info->reflection.lightmap_brightness;
        mat.material.inputs1[1] = info->specular.brightness;
        mat.material.inputs[10] = Vecf4(
            static_cast<f32>(shader.senv.parallax[0]),
            static_cast<f32>(shader.senv.parallax[1]),
            static_cast<f32>(shader.senv.parallax[2]),
            textures ? textures->cone_max : 0.f);

        auto& reflection = info->reflection;
        if(shader.senv.reflection_bitm.valid())
        {
            mat.material.inputs[0] = Vecf4(
                info->specular.perpendicular_color,
                reflection.perpendicular_brightness);
            mat.material.inputs[1] = Vecf4(
                info->specular.parallel_color, reflection.parallel_brightness);
            mat.lightmap.reflection =
                bitm_cache.get_atlas_layer(shader.senv.reflection_bitm);
            mat.material.flags |= 1 << 6; /* Flag for reflection */
            mat.material.flags |= static_cast<u32>(reflection.type) << 7;
        }
        if((static_cast<u16>(reflection.flags) &
            static_cast<u16>(
                blam::shader::shader_env::reflection_flags::dynamic_mirror)) !=
           0)
            mat.material.flags |= 1 << 11;

        /* Allocation of flag bits:
         * 0-3:   Top-level flags (senv::flags)
         * 4-5:   Shader type
         *          * Reflection properties:
         * 6:     Reflection toggle
         * 7-8:   Reflection map type
         *          * Blending properties:
         * 9:     Primary + secondary detail maps present
         * 10:    Micro detail map present
         * 11:    Live mirror (reflection.flags dynamic_mirror)
         * 20-21: Detail map function
         * 22-23: Micro map function
         * 24:    The bump map is a TexturePack normal map
         *          * Texture scrolling animation:
         * 12-15: U-animation function
         * 16-19: V-animation function
         *
         * Allocation of material inputs:
         * i1.0: lightmap brightness
         * i1.1: specular brightness
         * 0: specular perp. color + brightness
         * 1: specular paral. color + brightness
         * 2: uv offset + ???
         * 3: power on/off/plasma in partitioned vector
         * 10: TexturePack height layers (bump, primary, secondary) + cone_max
         */

        break;
    }
    case tag_class_t::swat: {
        shader_water const* info = shader.header->as<shader_water>();
        bitm_cache.assign_atlas_data(mat.maps[0], shader.swat.base);
        mat.maps[0].uv_scale = base_map_scale;
        mat.maps[0].bias     = 0;

        mat.lightmap.reflection =
            bitm_cache.get_atlas_layer(shader.swat.reflection);

        bitm_cache.assign_atlas_data(mat.maps[1], shader.swat.bump);
        mat.maps[1].uv_scale = base_map_scale * info->ripple.scale;
        mat.maps[1].bias     = info->ripple.mipmap_bias;

        mat.material.material = materials::id::swat;
        mat.material.flags    = static_cast<u32>(info->flags);
        mat.material.inputs[0] =
            Vecf4(info->parallel.tint_color, info->parallel.brightness);
        mat.material.inputs[1] = Vecf4(
            info->perpendicular.tint_color, info->perpendicular.brightness);

        Vecf4 angles{}, velocities{}, contributions{}, offsets_01{},
            offsets_23{}, repeats{1.f};
        auto         ripples = info->ripple.ripples.data(magic);
        size_t const count   = ripples.has_value()
                                   ? std::min<size_t>(ripples.value().size(), 4)
                                   : 0;
        for(size_t i = 0; i < count; i++)
        {
            auto const& ripple      = ripples.value()[i];
            angles[i]               = ripple.anim_angle;
            velocities[i]           = ripple.anim_velocity;
            contributions[i]        = ripple.contribution;
            repeats[i]              = std::max<f32>(ripple.map_repeats, 1.f);
            Vecf4& offset           = i < 2 ? offsets_01 : offsets_23;
            offset[(i % 2) * 2]     = ripple.map_offset.x;
            offset[(i % 2) * 2 + 1] = ripple.map_offset.y;
        }
        if(count == 0)
        {
            /* Shaders with no ripple block animate off the top-level angle
             * and velocity instead. */
            angles[0]        = info->ripple.anim_angle;
            velocities[0]    = info->ripple.anim_velocity;
            contributions[0] = 1.f;
        }
        mat.material.inputs[2] = angles;
        mat.material.inputs[3] = velocities;
        mat.material.inputs[4] = contributions;
        mat.material.inputs[5] = offsets_01;
        mat.material.inputs[6] = offsets_23;
        mat.material.inputs[7] = repeats;
        /* Aesthetic mip bias */
        mat.material.inputs[8] = Vecf4(2.f, 0.f, 0.f, 0.f);
        break;
    }
    case tag_class_t::sgla: {
        auto const* info = shader.header->as<blam::shader::shader_glass>();
        bitm_cache.assign_atlas_data(mat.maps[0], shader.sgla.diffuse);
        mat.maps[0].uv_scale = Vecf2(info->diffuse.map.scale);
        mat.maps[0].bias     = 0;
        if(shader.sgla.bump.valid())
        {
            bitm_cache.assign_atlas_data(mat.maps[1], shader.sgla.bump);
            mat.maps[1].uv_scale = Vecf2(info->reflection.bump_map.scale);
            mat.maps[1].bias     = 0;
        }
        if(shader.sgla.reflection_cube.valid())
            mat.lightmap.reflection =
                bitm_cache.get_atlas_layer(shader.sgla.reflection_cube);
        mat.material.flags     = static_cast<u32>(info->flags);
        /* a: whether a diffuse map adds colour and masks the reflection */
        mat.material.inputs[0] = Vecf4(info->background_tint.color, shader.sgla.diffuse.valid() ? 1.f : 0.f);
        mat.material.inputs[1] = Vecf4(
            info->reflection.perpendicular.tint_color,
            info->reflection.perpendicular.brightness);
        mat.material.inputs[2] = Vecf4(
            info->reflection.parallel.tint_color,
            info->reflection.parallel.brightness);
        mat.material.material = materials::id::sgla;
        break;
    }
    case tag_class_t::smet: {
        auto const* info = shader.header->as<blam::shader::shader_meter>();
        bitm_cache.assign_atlas_data(mat.maps[0], shader.smet.map);
        mat.maps[0].uv_scale = Vecf2(1);
        mat.maps[0].bias     = 0;
        mat.material.flags   = static_cast<u32>(info->flags);
        mat.material.inputs1 = Vecf2{
            meter_value_of(info->ext_func_src.value, context),
            info->colors.transparency};
        mat.material.inputs[0] = Vecf4(
            info->colors.gradient_min, info->colors.background_transparency);
        mat.material.inputs[1] = Vecf4(info->colors.gradient_max, 1.f);
        mat.material.inputs[2] = Vecf4(info->colors.background, 1.f);
        mat.material.inputs[3] = Vecf4(info->colors.flash, 1.f);
        mat.material.inputs[4] = Vecf4(info->colors.tint, 1.f);
        mat.material.material  = materials::id::smet;
        break;
    }
    case tag_class_t::spla: {
        auto const* info = shader.header->as<blam::shader::shader_plasma>();
        bitm_cache.assign_atlas_data(mat.maps[0], shader.spla.primary_noise);
        mat.maps[0].uv_scale = Vecf2(info->primary_noise.noise.scale);
        mat.maps[0].bias     = 0;
        if(shader.spla.secondary_noise.valid())
        {
            bitm_cache.assign_atlas_data(
                mat.maps[1], shader.spla.secondary_noise);
            mat.maps[1].uv_scale = Vecf2(info->secondary_noise.noise.scale);
            mat.maps[1].bias     = 0;
        }
        /* Lit by the function its intensity names, fully without one */
        mat.material.inputs1 = Vecf2{
            info->intensity.exponent,
            info->intensity.source == animation_src::none
                ? 1.f
                : meter_value_of(info->intensity.source, context)};
        mat.material.inputs[0] = Vecf4(
            info->color.perpendicular_tint,
            info->color.perpendicular_brightness);
        mat.material.inputs[1] =
            Vecf4(info->color.parellel_tint, info->color.parallel_brightness);
        mat.material.inputs[2] = Vecf4(
            info->primary_noise.anim_dir,
            info->primary_noise.anim_period > 0.f
                ? 1.f / info->primary_noise.anim_period
                : 0.f);
        mat.material.inputs[3] = Vecf4(
            info->secondary_noise.anim_dir,
            info->secondary_noise.anim_period > 0.f
                ? 1.f / info->secondary_noise.anim_period
                : 0.f);
        mat.material.material = materials::id::spla;
        break;
    }
    case tag_class_t::sotr: {
        shader_transparent const* info =
            shader.header->as<shader_transparent>();
        auto maps_ = info->maps.data(magic);
        if(maps_.has_error())
        {
            mat.material.material = materials::id::sotr;
            break;
        }
        auto maps = maps_.value();

        for(auto i : range<>(maps.size()))
        {
            bitm_cache.assign_atlas_data(mat.maps[i], shader.sotr.maps[i]);
            mat.maps[i].uv_scale = maps[i].map.uv_scale * base_map_scale;
            mat.maps[i].bias     = maps[i].map.mip_bias;
        }

        mat.material.material = materials::id::sotr;
        break;
    }
    case tag_class_t::soso: {
        shader_model const* info =
            shader.header->as<blam::shader::shader_model>();
        using flags_t       = blam::shader::shader_model::model_flags;
        using detail_func_t = blam::shader::shader_model::detail_function_t;
        using detail_mask_t = blam::shader::shader_model::detail_mask_t;

        mat.material.flags =
            (feval(info->flags & flags_t::detail_after_reflection) ? 0x1 : 0) |
            (info->maps.detail.function == detail_func_t::multiply ? 0x2 : 0) |
            (info->maps.detail.function == detail_func_t::double_biased_add
                 ? 0x4
                 : 0) |
            (info->maps.detail.mask == detail_mask_t::reflection_mask ? 0x8
                                                                      : 0) |
            (info->maps.detail.mask == detail_mask_t::reflection_mask_inverse
                 ? 0x10
                 : 0) |
            (info->maps.detail.mask == detail_mask_t::change_color_mask ? 0x20
                                                                        : 0) |
            (info->maps.detail.mask == detail_mask_t::change_color_mask_inverse
                 ? 0x40
                 : 0) |
            (info->maps.detail.mask == detail_mask_t::self_illum_mask ? 0x80
                                                                      : 0) |
            (info->maps.detail.mask == detail_mask_t::self_illum_mask_inverse
                 ? 0x100
                 : 0) |
            (info->maps.detail.mask == detail_mask_t::multipurpose_map_alpha
                 ? 0x200
                 : 0) |
            (info->maps.detail.mask ==
                     detail_mask_t::multipurpose_map_alpha_inverse
                 ? 0x400
                 : 0) |
            (feval(info->flags & flags_t::no_alpha_test) ? 0x800 : 0);

        auto* soso_base =
            bitm_cache.assign_atlas_data(mat.maps[0], shader.soso.base_bitm);
        mat.maps[0].uv_scale = base_map_scale;
        mat.maps[0].bias     = soso_base ? soso_base->image.bias - 2.f : -2.f;

        auto* soso_multi =
            bitm_cache.assign_atlas_data(mat.maps[1], shader.soso.multi_bitm);
        mat.maps[1].uv_scale = base_map_scale;
        mat.maps[1].bias     = soso_multi ? soso_multi->image.bias - 2.f : -2.f;

        auto* detail =
            bitm_cache.assign_atlas_data(mat.maps[2], shader.soso.detail_bitm);
        Vecf2 const detail_scale =
            info->maps.detail.scale * Vecf2(1.f, info->maps.detail.v_scale != 0.f ? info->maps.detail.v_scale : 1.f);
        if(detail)
        {
            mat.maps[2].uv_scale = detail_scale;
            mat.maps[2].bias     = detail->image.bias;
        }

        mat.lightmap.reflection =
            bitm_cache.get_atlas_layer(shader.soso.reflection_bitm);

        mat.material.inputs[1] = Vecf4(
            info->reflection.perpendicular_tint,
            info->reflection.perpendicular_brightness);
        mat.material.inputs[2] = Vecf4(
            info->reflection.parallel_tint,
            info->reflection.parallel_brightness);

        mat.material.inputs[0] = Vecf4(Vecf3(1.f), 0.f);
        /* TexturePack images: normals for the base map, or else for the detail
         * map, and the flesh mask. Input 10 says which there are */
        auto* soso_normal = bitm_cache.assign_atlas_data(mat.maps[3], shader.soso.normal_bitm);
        mat.maps[3].uv_scale = shader.soso.normal_is_detail ? detail_scale / TexturePack::detail_repeats : base_map_scale;
        mat.maps[3].bias     = soso_normal ? soso_normal->image.bias : 0.f;
        auto* soso_mask = bitm_cache.assign_atlas_data(mat.maps[4], shader.soso.mask_bitm);
        mat.maps[4].uv_scale = base_map_scale;
        mat.maps[4].bias     = soso_mask ? soso_mask->image.bias : 0.f;
        mat.material.inputs[10] = Vecf4(soso_normal ? 1.f : 0.f, soso_mask ? 1.f : 0.f, 0.f, 0.f);
        /* Scatter tint (rgb, strength) and sheen (amount, power, wrap) */
        mat.material.inputs[3] = Vecf4(0.f);
        mat.material.inputs[4] = Vecf4(0.f);
        if(auto const s = textures ? textures->surface_at(shader.soso.surface) : std::nullopt)
        {
            mat.material.inputs[3] = Vecf4(s->scatter[0], s->scatter[1], s->scatter[2], s->strength);
            mat.material.inputs[4] = Vecf4(s->sheen, s->power, s->wrap, 0.f);
        }
        using change_color_t   = blam::shader::shader_model::change_color_t;
        if(context.has_value() && context->unit)
        {
            do
            {
                if(info->change_color_src == change_color_t::none)
                    break;
                auto unit   = context->unit;
                auto colors = unit->change_colors.data(magic).value();
                auto i = static_cast<u32>(info->change_color_src) - 1u;
                /* A slot the unit leaves out is filled by the game, e.g. a player's colour */
                if(i >= colors.size())
                {
                    mat.material.inputs[0] = Vecf4(Vecf3(1.f), static_cast<f32>(i + 1));
                    break;
                }
                auto perms = colors[i].permutations.data(magic).value();
                /* The alpha names the source, 1..4, for an object to put
                 * its own colour in its place */
                if(perms.empty())
                {
                    mat.material.inputs[0] = Vecf4(colors[i].lower_bound, static_cast<f32>(i + 1));
                    break;
                }
                // TODO: Figure out what weights on permutations actually mean
                // The game doesn't use them, but chooses one that's not [0]
                mat.material.inputs[0] = Vecf4(perms[0].upper_bound, static_cast<f32>(i + 1));
            } while(false);
        }

        mat.material.material = materials::id::soso;
        break;
    }
    default: {
        // cDebug(
        //     "Material not set up: {0}/{1}",
        //     shader.tag->tagclass.at(0).str(),
        //     shader.tag->to_name().to_string(magic));
        break;
    }
    }
}

template std::array<f32, 4> ShaderCache<halo_version>::resolved_functions(
    std::optional<material_context> const& context) const;

template void ShaderCache<halo_version>::populate_material(
    materials::shader_data&            mat,
    const generation_idx_t&            shader_id,
    const typing::vector_types::Vecf2& base_map_scale,
    std::optional<material_context>    context);

template<typename V>
u32 BitmapCache<V>::bias_of(blam::bitm::image_t const& img) const
{
    /* Never shrink a texture below 64px on its smallest axis — full bias
     * turns small-but-important textures (the 128px Basis planet) into
     * unrecognizable mush. */
    u32  bias = params->mipmap_bias;
    auto sz   = img.isize;
    i32  mind = std::min(sz.x, sz.y);
    while(bias > 0 &&
          ((mind >> bias) < 64 || img.mipmaps <= static_cast<i16>(bias)))
        bias--;
    return bias;
}

static u32 cube_mip_levels(PixDesc const& fmt, Veci2 const& max_size)
{
    /* Block-compressed levels stop at one 4x4 block */
    bool const blocks = fmt.pixfmt == pix_fmt::BCn || fmt.pixfmt == pix_fmt::ETC2;
    i32 smallest = blocks ? 4 : 1;
    u32 levels   = 1;
    while((max_size.x >> levels) >= smallest &&
          (max_size.y >> levels) >= smallest)
        levels++;
    return levels;
}

template<typename V>
void BitmapCache<V>::calculate_storage()
{
    ProfContext _("Calculating texture storage");

    m_slots.clear();
    m_census.clear();
    m_reservations.clear();

    /* Every bitm tag in the map is measured, because a bucket's layer size is
     * set by the largest image that can ever land in it. Nothing is packed or
     * committed here: that waits for the first request, so only what the map
     * actually draws takes up storage. */
    for(blam::tag_t const& tag : index)
    {
        if(!tag.valid() || !tag.matches(blam::tag_class_t::bitm))
            continue;

        auto res = index.template resource<blam::bitm::header_t>(tag.tag_id);
        if(!res.has_value())
            continue;

        auto [_, header, curr_magic] = *res;

        auto images = header->images.data(curr_magic);
        if(images.has_error())
            continue;

        i16 idx = 0;
        for(blam::bitm::image_t const& image : images.value())
        {
            i16 this_idx = idx++;

            PixDesc fmt  = upload_fmt(image);
            auto    hash = create_hash(fmt, image.type);

            auto& pool = m_reservations[hash];
            pool.fmt   = fmt;
            pool.type  = image.type;

            u32  bias = bias_of(image);
            auto size = image.isize;
            size.x >>= bias;
            size.y >>= bias;

            /* Cubemaps are never atlased, and without 2D array textures each
             * bitmap becomes its own full-size layer. */
            bool own_layer = header->type == blam::bitm::bitmap_type_t::cube ||
                             !supports_tex3d;

            m_census.insert({
                std::make_tuple(tag.tag_id, this_idx),
                census_entry_t{
                    .bucket    = hash,
                    .size      = Veci2(size.x, size.y),
                    .bias      = bias,
                    .mipmaps   = image.mipmaps,
                    .own_layer = own_layer,
                },
            });

            pool.max_size.x = std::max<i32>(pool.max_size.x, size.x);
            pool.max_size.y = std::max<i32>(pool.max_size.y, size.y);
        }

        if(!textures || !supports_tex3d)
            continue;
        for(auto kind : atlased_kinds)
        {
            auto const& set = (*textures)[kind];
            if(set.layers.empty() || set.layer_of(tag.to_name().to_string(magic)) < 0)
                continue;
            blam::bitm::image_t image{};
            image.isize.x = static_cast<decltype(image.isize.x)>(set.size);
            image.isize.y = static_cast<decltype(image.isize.y)>(set.size);
            image.type    = blam::bitm::type_t::tex_2d;
            image.format  = blam::bitm::format_t::A8Y8;
            for(u32 size = set.size / 2; size >= 4; size /= 2)
                image.mipmaps++;
            PixDesc const fmt  = upload_fmt(image);
            auto const    hash = create_hash(fmt, image.type);
            u32 const     bias = bias_of(image);
            i32 const     size = static_cast<i32>(set.size >> bias);
            auto&         pool = m_reservations[hash];
            pool.fmt           = fmt;
            pool.type          = image.type;
            pool.max_size      = Veci2(std::max(pool.max_size.x, size), std::max(pool.max_size.y, size));
            m_census.insert({
                std::make_tuple(tag.tag_id, pack_index(kind)),
                census_entry_t{
                    .bucket  = hash,
                    .size    = Veci2(size, size),
                    .bias    = bias,
                    .mipmaps = image.mipmaps,
                },
            });
        }
    }

    cDebug(
        "Texture storage: {} images in {} buckets, committed on demand",
        m_census.size(),
        m_reservations.size());
}

template<typename V>
void BitmapCache<V>::reserve_storage()
{
    ProfContext _("Reserving texture storage");

    for(auto const& [hash, res] : m_reservations)
    {
        TextureBucket* bucket = nullptr;

        switch(res.type)
        {
#if GLEAM_MAX_VERSION >= 0x301 || GLEAM_MAX_VERSION_ES >= 0x300
        case blam::bitm::type_t::tex_3d: {
            if(!allocator->feature_info().texture.texture_3d)
                continue;
            bucket = &get_bucket<gfx::texture_3d_t>(res.fmt, res.type);
            break;
        }
#endif
        case blam::bitm::type_t::tex_2d: {
            bucket = &get_bucket<gfx::compat::texture_2da_t>(res.fmt, res.type);
            break;
        }
        case blam::bitm::type_t::tex_cube: {
            bucket = &get_bucket<gfx::compat::texture_cube_array_t>(
                res.fmt, res.type);
            break;
        }
        default:
            continue;
        }

        if(!bucket)
            continue;

        bucket->max_size = res.max_size;
        bucket->layers   = 0;

        if(res.type == blam::bitm::type_t::tex_cube)
            bucket->surface->m_mipmaps = cube_mip_levels(res.fmt, res.max_size);

        /* The packer needs the bucket's real mip count: the gutter has to
         * survive down to the coarsest level anything samples. */
        u32 const mips = res.fmt.pixfmt == pix_fmt::RGB565 ? 1u
                         : max_mipmap > params->mipmap_bias
                             ? max_mipmap - params->mipmap_bias
                             : 1u;
        bucket->packer = gfx::texture_atlas_t(res.max_size, mips);

        auto [type, fmt, _, __, comp, ___] = hash;
        bucket->debug_name            = fmt::format(
            "cache_{0}_{1}_{2}",
            magic_enum::enum_name(type),
            magic_enum::enum_name(fmt),
            magic_enum::enum_name(comp));
    }
}

template<typename V>
typename BitmapCache<V>::slot_map_t::iterator BitmapCache<V>::assign_slot(
    std::tuple<blam::tag_index<>, i16> const& key)
{
    auto census = m_census.find(key);
    if(census == m_census.end())
        return m_slots.end();
    census_entry_t const& e = census->second;

    auto bucket_it = tex_buckets.find(e.bucket);
    if(bucket_it == tex_buckets.end())
        return m_slots.end();
    TextureBucket& bucket = bucket_it->second;

    bitmap_slot_t slot;
    slot.max_size = bucket.max_size;

    if(e.bias > 0)
    {
        slot.mip_base = e.bias;
        slot.mip_last = e.bias + std::min<i32>(8, e.mipmaps - e.bias);
    } else
    {
        slot.mip_base = 0;
        slot.mip_last = e.mipmaps;
    }

    auto const placement = e.own_layer ? bucket.packer.reserve_layer(e.size)
                                       : bucket.packer.reserve(e.size);
    auto const rect      = bucket.packer.reference_of(placement);

    slot.layer        = placement.layer;
    slot.pixel_offset = placement.offset;
    slot.gutter       = placement.gutter;
    slot.offset       = rect.offset;
    slot.scale        = rect.scale;

    if(e.own_layer)
    {
        /* A layer to itself is addressed whole, whatever it holds. */
        slot.offset = {0.f, 0.f};
        slot.scale  = {1.f, 1.f};

        /* GL ES 2 cubes are textures of their own size (see get_bucket) */
        if(bucket.type == blam::bitm::type_t::tex_cube && supports_tex3d)
        {
            u32 level = 0;
            while(level < 15 && (bucket.max_size.x >> level) > e.size.x &&
                  (bucket.max_size.y >> level) > e.size.y)
                level++;
            if((bucket.max_size.x >> level) == e.size.x &&
               (bucket.max_size.y >> level) == e.size.y)
                slot.array_level = level;
        }
    }

    return m_slots.insert({key, slot}).first;
}

template<typename V>
bool BitmapCache<V>::place(BitmapItem& out, std::tuple<blam::tag_index<>, i16> const& key)
{
    auto slot_it = m_slots.find(key);
    if(slot_it == m_slots.end())
        slot_it = assign_slot(key);
    /* One the census never saw, so no bucket was ever sized for it */
    if(slot_it == m_slots.end())
        return false;
    auto const& slot = slot_it->second;
    auto&       img  = out.image;

    img.layer        = slot.layer;
    img.array_level  = slot.array_level;
    img.gutter       = slot.gutter;
    img.pixel_offset = slot.pixel_offset;
    img.offset       = slot.offset;
    img.scale        = slot.scale;
    out.mipmaps.base = slot.mip_base;
    out.mipmaps.last = slot.mip_last;
    return true;
}

template bool BitmapCache<halo_version>::place(
    BitmapItem& out, std::tuple<blam::tag_index<>, i16> const& key);
template u32 BitmapCache<halo_version>::bias_of(
    blam::bitm::image_t const& img) const;
template void BitmapCache<halo_version>::calculate_storage();
template void BitmapCache<halo_version>::reserve_storage();
template typename BitmapCache<halo_version>::slot_map_t::iterator
BitmapCache<halo_version>::assign_slot(std::tuple<blam::tag_index<>, i16> const& key);

template<typename V>
BitmapItem BitmapCache<V>::predict_impl(const blam::tagref_t& bitmap, i16 idx)
{
    using namespace typing::pixels;

    auto _ = allocator->debug().scope("BitmapCache");

    using blam::tag_class_t;

    if(idx == -1)
        return {};

    if(!bitmap.valid() || bitmap.tag_class != tag_class_t::bitm)
        Throw(std::runtime_error("non-bitm tag passed to BitmapCache"));

    auto shader_name = bitmap.to_name().to_string(magic);
    auto it          = index.template resource<blam::bitm::header_t>(bitmap);

    if(!it.has_value())
        return {};

    auto [bitm_tag, bitm_ptr, curr_magic] = *it;

    auto const& bitm = *bitm_ptr;

    BitmapItem out;
    out.header = &bitm;
    out.tag    = bitm_tag;
    out.magic  = curr_magic;

    if(idx < -1)
    {
        auto const kind = static_cast<TexturePack::kind_t>(-1 - idx);
        out.image.pack  = textures ? textures->atlas_image(kind, shader_name) : nullptr;
        if(!out.image.pack)
            return {};
        out.image.mip    = &out.image.pack->image;
        out.image.fmt    = upload_fmt(*out.image.mip);
        out.image.bucket = create_hash(out.image.fmt, out.image.mip->type);
        if(!place(out, std::make_tuple(bitmap.tag_id, idx)))
            return {};
        commit_bitmap<gfx::compat::texture_2da_t>(out);
        return out;
    }

    if(auto image_ = bitm.images.data(curr_magic); image_.has_value())
    {
        auto& im = image_.value();
        if(static_cast<u16>(idx) >= im.size())
            return {};

        auto const& image = im[idx];

        auto& img = out.image;
        img.mip   = &image;
        img.layer = 0;

        PixDesc fmt = upload_fmt(image);
        img.bucket  = create_hash(fmt, img.mip->type);
        img.fmt     = fmt;

        if(!place(out, std::make_tuple(bitmap.tag_id, idx)))
        {
            cWarning("No storage slot reserved for bitmap {}", shader_name);
            return {};
        }

        switch(im[0].type)
        {
#if GLEAM_MAX_VERSION >= 0x301 || GLEAM_MAX_VERSION_ES >= 0x300
        case blam::bitm::type_t::tex_3d: {
            if(!allocator->feature_info().texture.texture_3d)
                return {};
            cDebug(
                "3D texture: {}/{}",
                magic_enum::enum_name(fmt.pixfmt),
                magic_enum::enum_name(fmt.cmpflg));
            commit_bitmap<gfx::texture_3d_t>(out);
            break;
        }
#endif
        case blam::bitm::type_t::tex_2d: {
            commit_bitmap<gfx::compat::texture_2da_t>(out);
            break;
        }
        case blam::bitm::type_t::tex_cube: {
            commit_bitmap<gfx::compat::texture_cube_array_t>(out);
            break;
        }
        default:
            cDebug(
                "unimplemented texture type: {0}",
                magic_enum::enum_name(im[0].type));
            return {};
        }
    } else
        return {};

    return out;
}

template BitmapItem BitmapCache<halo_version>::predict_impl(
    const blam::tagref_t& bitmap, i16 idx);
