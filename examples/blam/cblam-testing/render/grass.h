#pragma once

#include "caching/caching.h"
#include "caching/caching_item.h"

#include <blam/volta/blam_shaders.h>

#include <algorithm>
#include <map>

/* GrassField::blade_t's layers.w, as grass.vert reads them */
enum class grass_look_t : libc_types::u8
{
    none      = 0,
    primary   = 1,
    multiply  = 2,
    add       = 4,
    light_bgr = 8,
};
C_FLAGS(grass_look_t, libc_types::u8);

/* Where blades of grass stand: terrain that blends its base map between two
 * detail maps, one of them named grass or moss. Scattered in square cells as they come
 * near a viewer, each into its slot of one vertex buffer; the vertex shader
 * leaves out the blades the blend has no grass under */
template<typename V>
struct GrassField
{
    using u8   = libc_types::u8;
    using u16  = libc_types::u16;
    using u32  = libc_types::u32;
    using i32  = libc_types::i32;
    using u64  = libc_types::u64;
    using f32  = libc_types::f32;
    using u8x4 = typing::vectors::tvector<u8, 4>;

    static constexpr f32 cell_size   = 2.f;  /*!< wu */
    static constexpr u32 rows        = 44;   /*!< Blades along a cell's side */
    static constexpr u32 slot_blades = rows * rows;
    static constexpr u32 slot_count  = 256;
    static constexpr u32 cells_per_frame = 8;
    static constexpr f32 steepest    = .6f;  /*!< Normal's z where none grows */

    using look_t = grass_look_t;

    struct blade_t
    {
        Vecf3 root;
        u8x4  chance;
        u16   maps[4];
        u16   light[2];
        u8x4  layers;
    };
    static_assert(sizeof(blade_t) == 32);

    struct atlas_t
    {
        Vecf2 atlas_offset, atlas_scale;
        u32   layer;
    };

    struct surface_t
    {
        atlas_t base, detail, light;
        Vecf2   detail_scale;
        look_t  look;
    };

    struct triangle_t
    {
        BSPItem::LightProbe::triangle_t const* source;
        u32                                    surface;
    };

    struct cell_t
    {
        std::vector<triangle_t> triangles;
        Vecf3                   min{std::numeric_limits<f32>::max()};
        Vecf3                   max{std::numeric_limits<f32>::lowest()};
        i32                     slot{-1};
        u32                     count{0};
        u64                     used{0};
    };

    using cell_id = std::pair<i32, i32>;

    std::vector<surface_t>    surfaces;
    std::map<cell_id, cell_t> cells;
    std::vector<cell_t*>      slots; /*!< Whose blades each holds */
    /* One bitmap of each kind, whose buckets the draws sample; surfaces from
     * other buckets grow none */
    generation_idx_t base_bitm, detail_bitm, light_bitm;
    u64              frame{0};

    std::tuple<BSPItem const*, u32, u32> key{};

    void update(BSPCache<V>& bsp_cache, BitmapCache<V>& bitm_cache, ShaderCache<V>& shader_cache)
    {
        BSPItem const* bsp = nullptr;
        for(auto const& [id, item] : bsp_cache.m_cache)
            if(item.valid() && item.section_idx == bsp_cache.active_section)
                bsp = &item;
        frame++;
        auto const next = std::make_tuple(bsp, bsp_cache.generation, bitm_cache.generation);
        if(next == key)
            return;
        key = next;

        surfaces.clear();
        cells.clear();
        slots.assign(slot_count, nullptr);
        base_bitm = detail_bitm = light_bitm = {};
        if(!bsp)
            return;
        for(auto const& probe : bsp->light_probes)
        {
            auto surface = surface_of(probe, bitm_cache, shader_cache);
            if(!surface)
                continue;
            u32 const at = static_cast<u32>(surfaces.size());
            surfaces.push_back(*surface);
            for(auto const& tri : probe.triangles)
                add_triangle(tri, at);
        }
        Coffee::cDebug("Grass: {} terrain surfaces, {} cells", surfaces.size(), cells.size());
    }

    struct near_t
    {
        f32     distance;
        cell_t* cell;
    };

    /* Whether some of a cell, blades leaning out of it included, is on screen */
    static bool on_screen(Matf4 const& camera, cell_t const& cell)
    {
        constexpr f32 lean = .3f;
        Vecf3 const   lo = cell.min - lean, hi = cell.max + lean;
        u32           outside = 0x1F;
        for(u32 i = 0; i < 8; i++)
        {
            Vecf4 const at = camera * Vecf4(i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z, 1.f);
            outside &= (at.x < -at.w ? 1 : 0) | (at.x > at.w ? 2 : 0) | (at.y < -at.w ? 4 : 0) |
                       (at.y > at.w ? 8 : 0) | (at.w <= 0.f ? 16 : 0);
        }
        return outside == 0;
    }

    /* Cells within reach on screen, nearest first; `upload(offset, blades)`
     * fills the buffer for those that have none yet, a few each frame */
    template<typename Upload>
    std::vector<near_t> visible(Vecf3 const& eye, Matf4 const& camera, f32 reach, Upload&& upload)
    {
        std::vector<near_t> out;
        i32 const           x0 = cell_at(eye.x - reach), x1 = cell_at(eye.x + reach);
        i32 const           y0 = cell_at(eye.y - reach), y1 = cell_at(eye.y + reach);
        for(i32 x = x0; x <= x1; x++)
            for(auto it = cells.lower_bound({x, y0}); it != cells.end() && it->first <= cell_id{x, y1}; ++it)
            {
                auto&     cell = it->second;
                f32 const away = glm::distance(glm::clamp(eye, cell.min, cell.max), eye);
                if(away < reach)
                    out.push_back({away, &cell});
            }
        std::sort(out.begin(), out.end(), [](near_t const& a, near_t const& b) { return a.distance < b.distance; });
        for(auto& near : out)
            near.cell->used = frame;

        u32 filled = 0;
        for(auto& near : out)
        {
            if(near.cell->slot >= 0)
                continue;
            if(filled++ == cells_per_frame)
                break;
            /* The slot longest out of sight */
            auto const oldest = std::min_element(slots.begin(), slots.end(), [](cell_t const* a, cell_t const* b) {
                return (a ? a->used + 1 : 0) < (b ? b->used + 1 : 0);
            });
            if(*oldest && (*oldest)->used == frame)
                break;
            if(*oldest)
                (*oldest)->slot = -1;
            *oldest         = near.cell;
            near.cell->slot = static_cast<i32>(oldest - slots.begin());
            scatter(*near.cell);
            near.cell->count = static_cast<u32>(m_blades.size());
            if(!m_blades.empty())
                upload(static_cast<u32>(near.cell->slot) * slot_blades, m_blades);
        }
        std::erase_if(out, [&camera](near_t const& near) {
            return near.cell->slot < 0 || near.cell->count == 0 || !on_screen(camera, *near.cell);
        });
        return out;
    }

  private:
    std::vector<blade_t>                 m_blades;
    std::vector<std::pair<u32, blade_t>> m_shuffle;

    static i32 cell_at(f32 v)
    {
        return static_cast<i32>(std::floor(v / cell_size));
    }

    static u32 hash(i32 x, i32 y)
    {
        u32 h = static_cast<u32>(x) * 0x8DA6B343u ^ static_cast<u32>(y) * 0xD8163841u;
        h     = (h ^ (h >> 15)) * 0x2C1B3C6Du;
        h     = (h ^ (h >> 12)) * 0x297A2D39u;
        return h ^ (h >> 15);
    }

    std::optional<surface_t> surface_of(
        BSPItem::LightProbe const& probe, BitmapCache<V>& bitm_cache, ShaderCache<V>& shader_cache)
    {
        using blam::shader::shader_env;
        using function_t = decltype(shader_env{}.diffuse.detail_function);

        auto it = shader_cache.find(probe.shader);
        if(it == shader_cache.end() || it->second.tag_class != blam::tag_class_t::senv || !it->second.header)
            return std::nullopt;
        auto const& senv = *static_cast<shader_env const*>(it->second.header);
        if(senv.shader_type != shader_env::env_shader_type::blended)
            return std::nullopt;
        auto const is_grass = [&](auto const& map) {
            auto tag = shader_cache.index.find(map.map);
            if(!map.map.valid() || tag == shader_cache.index.end())
                return false;
            auto const name = (*tag).to_name().to_string(shader_cache.magic);
            return name.find("grass") != std::string_view::npos || name.find("moss") != std::string_view::npos;
        };
        bool const primary = is_grass(senv.diffuse.primary);
        if(primary == is_grass(senv.diffuse.secondary))
            return std::nullopt;

        auto const& detail_map  = primary ? senv.diffuse.primary : senv.diffuse.secondary;
        auto const  detail_bitm = primary ? it->second.senv.primary_bitm : it->second.senv.secondary_bitm;
        surface_t   out{.detail_scale = Vecf2(detail_map.scale), .look = look_t::none};
        auto const* base   = bitm_cache.assign_atlas_data(out.base, it->second.senv.base_bitm);
        auto const* detail = bitm_cache.assign_atlas_data(out.detail, detail_bitm);
        auto const* light  = bitm_cache.assign_atlas_data(out.light, probe.light_bitm);
        if(!base || !detail || !light)
            return std::nullopt;
        auto const same = [&bitm_cache](generation_idx_t& first, generation_idx_t bitm, BitmapItem const& item) {
            if(!first.valid())
                first = bitm;
            auto const& chosen = bitm_cache.find(first)->second.image;
            return chosen.bucket == item.image.bucket;
        };
        for(auto* map : {&out.base, &out.detail, &out.light})
            if((map->layer & 0xFFFFFF) > 0xFF)
                return std::nullopt;
        if(!same(base_bitm, it->second.senv.base_bitm, *base) || !same(this->detail_bitm, detail_bitm, *detail) ||
           !same(light_bitm, probe.light_bitm, *light))
            return std::nullopt;

        out.look = primary ? look_t::primary : look_t::none;
        if(senv.diffuse.detail_function == static_cast<function_t>(1))
            out.look |= look_t::multiply;
        else if(senv.diffuse.detail_function == static_cast<function_t>(2))
            out.look |= look_t::add;
        if(light->image.fmt.pixfmt == typing::pixels::pix_fmt::RGBA8)
            out.look |= look_t::light_bgr;
        return out;
    }

    void add_triangle(BSPItem::LightProbe::triangle_t const& tri, u32 surface)
    {
        auto const& p      = tri.position;
        Vecf3 const normal = glm::cross(p[1] - p[0], p[2] - p[0]);
        if(std::abs(normal.z) <= steepest * glm::length(normal))
            return;
        Vecf3 const lo = glm::min(p[0], glm::min(p[1], p[2]));
        Vecf3 const hi = glm::max(p[0], glm::max(p[1], p[2]));
        for(i32 x = cell_at(lo.x); x <= cell_at(hi.x); x++)
            for(i32 y = cell_at(lo.y); y <= cell_at(hi.y); y++)
            {
                auto&       cell = cells[{x, y}];
                Vecf2 const at(static_cast<f32>(x) * cell_size, static_cast<f32>(y) * cell_size);
                cell.triangles.push_back({&tri, surface});
                cell.min = glm::min(cell.min, glm::max(lo, Vecf3(at, lo.z)));
                cell.max = glm::max(cell.max, glm::min(hi, Vecf3(at + cell_size, hi.z)));
            }
    }

    static u16 unorm16(f32 v)
    {
        return static_cast<u16>(glm::clamp(v, 0.f, 1.f) * 65535.f + .5f);
    }

    /* One blade in each square of a grid over the map, moved about in it */
    void scatter(cell_t const& cell)
    {
        constexpr f32 step = cell_size / static_cast<f32>(rows);
        m_shuffle.clear();
        for(auto const& [source, surface_idx] : cell.triangles)
        {
            auto const& surface = surfaces[surface_idx];
            auto const& p       = source->position;
            Vecf2 const a(p[0]), e0 = Vecf2(p[1]) - a, e1 = Vecf2(p[2]) - a;
            f32 const   den = e0.x * e1.y - e0.y * e1.x;
            if(std::abs(den) < 1e-9f)
                continue;
            Vecf2 const lo = glm::max(glm::min(a, glm::min(Vecf2(p[1]), Vecf2(p[2]))), Vecf2(cell.min));
            Vecf2 const hi = glm::min(glm::max(a, glm::max(Vecf2(p[1]), Vecf2(p[2]))), Vecf2(cell.max));
            i32 const cx = cell_at((cell.min.x + cell.max.x) * .5f) * static_cast<i32>(rows);
            i32 const cy = cell_at((cell.min.y + cell.max.y) * .5f) * static_cast<i32>(rows);
            i32 const last = static_cast<i32>(rows) - 1;
            i32 const x0 = std::max(static_cast<i32>(std::floor(lo.x / step)), cx);
            i32 const x1 = std::min(static_cast<i32>(std::floor(hi.x / step)), cx + last);
            i32 const y0 = std::max(static_cast<i32>(std::floor(lo.y / step)), cy);
            i32 const y1 = std::min(static_cast<i32>(std::floor(hi.y / step)), cy + last);
            for(i32 x = x0; x <= x1; x++)
                for(i32 y = y0; y <= y1; y++)
                {
                    u32 const   h = hash(x, y);
                    Vecf2 const at((static_cast<f32>(x) + static_cast<f32>(h & 0xFF) / 256.f) * step,
                                   (static_cast<f32>(y) + static_cast<f32>(h >> 8 & 0xFF) / 256.f) * step);
                    Vecf2 const d = at - a;
                    f32 const   u = (d.x * e1.y - d.y * e1.x) / den;
                    f32 const   v = (e0.x * d.y - e0.y * d.x) / den;
                    if(u < 0.f || v < 0.f || u + v > 1.f)
                        continue;
                    f32 const   w = 1.f - u - v;
                    Vecf2 const base =
                        glm::fract(source->base_uv[0] * w + source->base_uv[1] * u + source->base_uv[2] * v);
                    Vecf2 const detail = glm::fract(
                        (source->base_uv[0] * w + source->base_uv[1] * u + source->base_uv[2] * v) *
                        surface.detail_scale);
                    Vecf2 const light = source->uv[0] * w + source->uv[1] * u + source->uv[2] * v;
                    auto const  in    = [](atlas_t const& atlas, Vecf2 const& uv) {
                        return atlas.atlas_offset + atlas.atlas_scale * uv;
                    };
                    Vecf2 const b = in(surface.base, base), t = in(surface.detail, detail), l = in(surface.light, light);
                    u32 const   more = hash(static_cast<i32>(h), x);
                    m_shuffle.push_back(
                        {hash(y, static_cast<i32>(more)),
                         blade_t{
                             .root   = p[0] * w + p[1] * u + p[2] * v,
                             .chance = u8x4(
                                 static_cast<u8>(more), static_cast<u8>(more >> 8), static_cast<u8>(more >> 16), 0),
                             .maps   = {unorm16(b.x), unorm16(b.y), unorm16(t.x), unorm16(t.y)},
                             .light  = {unorm16(l.x), unorm16(l.y)},
                             .layers = u8x4(
                                 static_cast<u8>(surface.base.layer),
                                 static_cast<u8>(surface.detail.layer),
                                 static_cast<u8>(surface.light.layer),
                                 static_cast<u8>(surface.look)),
                         }});
                }
        }
        /* In no order, so the first of them are a thinner field */
        std::sort(m_shuffle.begin(), m_shuffle.end(), [](auto const& l, auto const& r) { return l.first < r.first; });
        m_shuffle.resize(std::min<size_t>(m_shuffle.size(), slot_blades));
        m_blades.clear();
        for(auto& [order, blade] : m_shuffle)
        {
            blade.chance[3] = static_cast<u8>(m_blades.size() * 255 / m_shuffle.size());
            m_blades.push_back(blade);
        }
    }
};
