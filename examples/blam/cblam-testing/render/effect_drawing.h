#pragma once

#include <array>

#include "caching/bitmap_cache.h"
#include "render/effects.h"
#include "render/materials.h"
#include "graphics_api.h"
#include "caching/shader_compiler.h"

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

/* Turns the EffectScene into camera-facing quads, sampled from the bitmap
 * atlas, and draws them grouped by blend mode */
template<typename V>
struct EffectDrawer
{
    using Vecf2 = typing::vector_types::Vecf2;
    using Vecf3 = typing::vector_types::Vecf3;
    using Vecf4 = typing::vector_types::Vecf4;
    using Matf3 = typing::vector_types::Matf3;
    using Matf4 = typing::vector_types::Matf4;
    using f32   = libc_types::f32;
    using i16   = libc_types::i16;
    using u32   = libc_types::u32;
    using blend_t = EffectScene::blend_t;

    struct vertex_t
    {
        Vecf3 position;
        Vecf3 axis;
        Vecf4 corner; /* x, y in [-1, 1], z radius, w rotation */
        Vecf2 tex;
        Vecf4 color;
        Vecf4 atlas;  /* scale xy, offset zw */
        Vecf4 source; /* format, layer, kind */
        Vecf4 shape;  /* pivot xy, aspect, lies flat across axis */
    };

    struct batch_t
    {
        u32 offset{0};
        u32 count{0};
        f32 mode{0.f}; /* what the shader does with the color */
        gfx::blend_state blend{};
        EffectScene::audience_t audience{};
    };

    struct image_t
    {
        Vecf4 rect{0.f, 0.f, 1.f, 1.f}; /* left, top, right, bottom */
        Vecf4 atlas{1.f, 1.f, 0.f, 0.f};
        f32   format{0.f};
        f32   layer{0.f};
        f32   opaque{0.f}; /* 1: the alpha byte is padding */
        Vecf2 pivot{.5f, .5f}; /* registration point within the frame */
        f32   aspect{1.f};     /* width over height, in texels */
        bool  ok{true};
    };

    std::shared_ptr<gfx::program_t>      program;
    std::shared_ptr<gfx::buffer_t>       buffer;
    std::shared_ptr<gfx::vertex_array_t> array;
    bool                                 failed{false};
    bool                                 warned_nonfinite{false};

    std::vector<vertex_t> vertices;
    std::vector<batch_t>  batches;
    std::vector<batch_t>  flare_batches; /* one per viewer, additive */
    libc_types::f32       flare_gain{1.f}; /* HDR brightening of the flares */
    libc_types::f32       effect_gain{1.f}; /* and of additive particles, which emit light */
    /* The frame's fog, and whether the eye's cluster is indoors, as the
     * world shaders pick between the indoor and outdoor atmosphere */
    materials::world_data const* world{nullptr};
    bool                         interior{false};

    struct viewer_t
    {
        Matf4 matrix;
        u32   seat{0};
        f32   focal{1.f}; /* 1 / tan(half the vertical fov) */
        f32   aspect{1.f};
    };

    std::map<std::tuple<blam::tagref_t const*, i16, i16>, image_t> images;

    static constexpr u32     rgb5a1_code = 15;
    std::optional<PixDesc>   rgb5a1_fmt;
    std::map<u32, Vecf2>     rgb5a1_texels; /* by layer, for the ES2 decode */
    std::array<std::optional<PixDesc>, 16> formats; /* by format code */
    u32 image_generation{~0u};

    bool load(gfx::api& api)
    {
        using namespace std::string_view_literals;
        if(program)
            return true;
        if(failed || std::get<0>(api.api_version()) < 3)
            return false;
        create_shaders(
            api,
            std::array<shader_pair_t, 1>{{
                {
                    .vertex_file   = "effects"sv,
                    .fragment_file = "effects"sv,
                    .shader        = program,
                },
            }});
        if(!program)
        {
            failed = true;
            return false;
        }
        alloc_vertices(api);
        return true;
    }

    /* ES2: GLSL 100 shaders that sample one texture per draw */
    bool load_legacy(gfx::api& api)
    {
        using namespace Coffee::resource_literals;
        if(program)
            return true;
        if(failed)
            return false;
        program = api.alloc_program();
        program->add(
            gfx::program_t::stage_t::Vertex,
            api.alloc_shader("shaders/effects_legacy.vert"_rsc.data()));
        program->add(
            gfx::program_t::stage_t::Fragment,
            api.alloc_shader("shaders/effects_legacy.frag"_rsc.data()));
        if(auto res = program->compile(); res.has_error())
        {
            Coffee::cWarning(
                "Failed to compile effect shader: {}",
                std::get<0>(res.error()));
            program.reset();
            failed = true;
            return false;
        }
        alloc_vertices(api);
        return true;
    }

    void alloc_vertices(gfx::api& api)
    {
        /* A ring: the frame writes a buffer no draw in flight still reads,
         * whatever the driver makes of a discard */
        for(auto& b : buffers)
        {
            b = api.alloc_buffer(
                gfx::buffers::vertex,
                semantic::RSCA::WriteOnly | semantic::RSCA::Streaming);
            b->alloc();
        }
        buffer = buffers[0];
        array  = api.alloc_vertex_array();
        array->alloc();
        array->add(gfx::vertex_attribute::from_member(&vertex_t::position));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::axis).at(1));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::corner).at(2));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::tex).at(3));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::color).at(4));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::atlas).at(5));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::source).at(6));
        array->add(gfx::vertex_attribute::from_member(&vertex_t::shape).at(7));
        array->set_buffer(gfx::buffers::vertex, buffer, 0);
        array->set_attribute_names({
            {"position", 0},
            {"axis", 1},
            {"corner", 2},
            {"tex", 3},
            {"color", 4},
            {"atlas", 5},
            {"source", 6},
            {"shape", 7},
        });
    }

    /* A sequence's frame: a sprite on a sheet, or a whole image */
    image_t const& image(
        BitmapCache<V>& cache, blam::tagref_t const* bitmap, i16 sequence, i16 frame)
    {
        auto key = std::tuple{bitmap, sequence, frame};
        if(auto it = images.find(key); it != images.end())
            return it->second;
        image_t& out = images[key];
        if(!bitmap || !bitmap->valid())
            return out;
        out.ok     = false;
        auto first = cache.resolve(*bitmap, 0);
        if(!first.valid())
            return out;
        auto const& found  = cache.find(first)->second;
        auto const* header = found.header;
        auto const& magic  = found.magic;
        /* A negative sequence names the image directly */
        i16 index = sequence < 0 ? frame : 0;
        if(auto sequences = header->sequences.data(magic);
           sequences.has_value() && sequence >= 0 &&
           static_cast<size_t>(sequence) < sequences.value().size())
        {
            auto const& seq     = sequences.value()[static_cast<size_t>(sequence)];
            auto        sprites = seq.sprites.data(magic);
            if(sprites.has_value() && !sprites.value().empty())
            {
                auto const& sprite =
                    sprites.value()[static_cast<size_t>(frame) % sprites.value().size()];
                index    = sprite.bitmap_index;
                out.rect = Vecf4(sprite.left, sprite.top, sprite.right, sprite.bottom);
                Vecf2 const extent(sprite.right - sprite.left, sprite.bottom - sprite.top);
                if(extent.x > 0.f && extent.y > 0.f)
                    out.pivot = glm::clamp(
                        sprite.registration_point / extent, Vecf2(0.f), Vecf2(1.f));
                if(auto images = header->images.data(magic);
                   images.has_value() && sprite.bitmap_index < images.value().size())
                {
                    auto const& size = images.value()[sprite.bitmap_index].isize;
                    if(extent.y * size.y > 0.f)
                        out.aspect = (extent.x * size.x) / (extent.y * size.y);
                }
            } else if(seq.bitmap_count > 0)
                index = static_cast<i16>(
                    seq.first_bitmap + static_cast<u32>(frame) % seq.bitmap_count);
        }
        struct
        {
            Vecf2 atlas_offset;
            Vecf2 atlas_scale;
            u32   layer;
        } atlas{};
        auto const* item = cache.assign_atlas_data(atlas, cache.resolve(*bitmap, index));
        if(!item)
            return out;
        /* The deepest level the image filled, packed above the opaque bit */
        out.opaque = (item->image.mip && item->image.mip->format == blam::bitm::format_t::XRGB8
                          ? 1.f
                          : 0.f) +
                     16.f * static_cast<f32>(std::max<u32>(item->image.levels, 1) - 1);
        out.atlas  = Vecf4(atlas.atlas_scale, atlas.atlas_offset);
        out.format = static_cast<f32>(atlas.layer >> 24);
        /* A1R5G5B5 has its own bucket but no code of its own in the atlas */
        if(item->image.fmt.pixfmt == typing::pixels::pix_fmt::RGB5A1)
        {
            out.format  = static_cast<f32>(rgb5a1_code);
            rgb5a1_fmt  = item->image.fmt;
            rgb5a1_texels[atlas.layer & 0xFFFFFF] = item->texel_count();
        }
        out.layer  = static_cast<f32>(atlas.layer & 0xFFFFFF);
        formats[static_cast<u32>(out.format) % formats.size()] =
            item->image.fmt;
        out.ok     = true;
        return out;
    }

    static i32 group_of(blend_t blend)
    {
        switch(blend)
        {
        case blend_t::multiply:
        case blend_t::double_multiply:
        case blend_t::component_min:
            return 1;
        case blend_t::add:
            return 2;
        case blend_t::component_max:
            return 3;
        case blend_t::subtract:
            return -1;
        default:
            return 0;
        }
    }

    /* `seat` builds for that seat alone; otherwise batches carry who sees them */
    /* Fogged by the atmosphere as the world behind it: toward the fog's
     * colour, or for blends that only add or darken, toward no change */
    Vecf4 fogged(Vecf4 color, blend_t blend, Vecf3 const& at) const
    {
        if(!world)
            return color;
        auto const& fog   = world->fog;
        Vecf4 const props = interior ? fog.indoor_color : fog.outdoor_color;
        Vecf2 const range = interior ? Vecf2(fog.distances) : Vecf2(fog.distances.z, fog.distances.w);
        f32 const   reach = (glm::distance(at, eye_position) - range.x) / std::max(range.y, 1.f);
        f32 const   air   = 1.f - std::clamp(std::exp(-reach * props.w), 0.f, 1.f);
        if(air <= 0.f)
            return color;
        switch(blend)
        {
        case blend_t::alpha_blend:
            return Vecf4(glm::mix(Vecf3(color), Vecf3(props), air), color.a);
        case blend_t::multiply:
        case blend_t::double_multiply:
            return Vecf4(Vecf3(color), color.a * (1.f - air));
        default:
            return Vecf4(Vecf3(color) * (1.f - air), color.a);
        }
    }

    Vecf3 eye_position{};

    void build(
        EffectScene const&     scene,
        BitmapCache<V>&        cache,
        Vecf3 const&           eye,
        u32                    generation,
        std::optional<u32>     seat = std::nullopt)
    {
        if(generation != image_generation)
        {
            images.clear();
            image_generation = generation;
        }
        vertices.clear();
        batches.clear();
        eye_position = eye;

        /* Decals first, flat on the world, a batch per blend */
        for(blend_t blend :
            {blend_t::alpha_blend,
             blend_t::multiply,
             blend_t::double_multiply,
             blend_t::add,
             blend_t::component_max})
        {
            batch_t batch{.offset = static_cast<u32>(vertices.size())};
            if(blend == blend_t::multiply || blend == blend_t::double_multiply)
            {
                batch.mode  = blend == blend_t::multiply ? 2.f : 3.f;
                batch.blend = {.multiply = true};
            } else if(blend == blend_t::add)
            {
                batch.mode  = 1.f;
                batch.blend = {.additive = true};
            } else if(blend == blend_t::component_max)
            {
                batch.mode  = 1.f;
                batch.blend = {.maximum = true};
            }
            for(auto const* d : scene.decals)
                if(decal_group(d->blend) == blend)
                    add_decal(cache, *d);
            batch.count = static_cast<u32>(vertices.size()) - batch.offset;
            if(batch.count > 0)
                batches.push_back(batch);
        }

        /* Back to front, so alpha blending layers right. A sprite somewhere
         * undefined can't be drawn, and would leave the sort unordered */
        std::vector<std::pair<f32, EffectScene::sprite_t const*>> depths;
        depths.reserve(scene.sprites.size());
        for(auto const& s : scene.sprites)
        {
            if(seat && !s.audience.sees(*seat))
                continue;
            Vecf3 const d     = s.position - eye;
            f32 const   depth = glm::dot(d, d);
            if(std::isfinite(depth))
                depths.emplace_back(depth, &s);
            else if(!std::exchange(warned_nonfinite, true))
                Coffee::cWarning(
                    "Dropping a sprite at {}, it can't be placed", s.position);
        }
        std::sort(depths.begin(), depths.end(), [](auto const& a, auto const& b) {
            return a.first > b.first;
        });
        std::vector<EffectScene::sprite_t const*> sprites;
        sprites.reserve(depths.size());
        for(auto const& [_, s] : depths)
            sprites.push_back(s);

        std::vector<EffectScene::audience_t> audiences{{}};
        auto const heard = [&](EffectScene::audience_t const& a) {
            if(!seat && std::find(audiences.begin(), audiences.end(), a) == audiences.end())
                audiences.push_back(a);
        };
        for(auto const* s : sprites)
            heard(s->audience);
        for(auto const& r : scene.ribbons)
            heard(r.audience);
        for(auto const& m : scene.meshes)
            heard(m.audience);
        /* What one view holds (first-person models) goes over the world */
        std::stable_partition(audiences.begin(), audiences.end(), [](auto const& a) { return !a.only_seat; });
        /* Cloth layers far to near, as sprites do */
        std::vector<std::pair<f32, EffectScene::mesh_t const*>> meshes;
        for(auto const& m : scene.meshes)
        {
            Vecf3 middle{0.f};
            for(auto const& v : m.positions)
                middle += v;
            if(!m.positions.empty())
                middle /= static_cast<f32>(m.positions.size());
            meshes.emplace_back(glm::distance(middle, eye), &m);
        }
        std::stable_sort(meshes.begin(), meshes.end(), [](auto const& a, auto const& b) {
            return a.first > b.first;
        });
        auto const in = [&](EffectScene::audience_t const& mine,
                            EffectScene::audience_t const& audience) {
            return seat ? mine.sees(*seat) : mine == audience;
        };

        for(i32 group = 0; group < 4; group++)
        for(auto const& audience : audiences)
        {
            batch_t batch{
                .offset   = static_cast<u32>(vertices.size()),
                .audience = audience,
            };
            switch(group)
            {
            case 1:
                batch.mode  = 2.f;
                batch.blend = {.multiply = true};
                break;
            case 2:
                batch.mode  = 1.f;
                batch.blend = {.additive = true};
                break;
            case 3:
                batch.mode  = 1.f;
                batch.blend = {.maximum = true};
                break;
            default:
                break;
            }
            for(auto const* s : sprites)
                if(group_of(s->blend) == group && in(s->audience, audience))
                    add_sprite(cache, *s);
            for(auto const& r : scene.ribbons)
                if(group_of(r.blend) == group && in(r.audience, audience))
                    add_ribbon(cache, r);
            for(auto const& [_, m] : meshes)
                if(group_of(m->blend) == group && in(m->audience, audience))
                    add_mesh(cache, *m);
            batch.count = static_cast<u32>(vertices.size()) - batch.offset;
            if(batch.blend.additive && effect_gain != 1.f)
                for(u32 i = batch.offset; i < batch.offset + batch.count; ++i)
                    vertices[i].color = Vecf4(Vecf3(vertices[i].color) * effect_gain, vertices[i].color.a);
            if(batch.count > 0)
                batches.push_back(batch);
        }
    }

    void add_sprite(BitmapCache<V>& cache, EffectScene::sprite_t const& s)
    {
        image_t const& img = image(cache, s.bitmap, s.sequence, s.frame);
        if(!img.ok || s.radius <= 0.f || s.color.a <= 0.f)
            return;
        static std::array<Vecf2, 6> const corners = {{
            {-1.f, -1.f},
            {1.f, -1.f},
            {1.f, 1.f},
            {-1.f, -1.f},
            {1.f, 1.f},
            {-1.f, 1.f},
        }};
        for(auto const& c : corners)
        {
            Vecf2 const t = (c + 1.f) * .5f;
            vertices.push_back({
                .position = s.position,
                .axis     = s.axis,
                .corner   = Vecf4(c, s.radius, s.rotation),
                .tex      = Vecf2(
                    glm::mix(img.rect.x, img.rect.z, t.x),
                    glm::mix(img.rect.w, img.rect.y, t.y)),
                .color    = fogged(s.color, s.blend, s.position),
                .atlas    = img.atlas,
                .source   = Vecf4(img.format, img.layer, 0.f, img.opaque + (s.nonlinear ? 2.f : 0.f)),
                .shape    = Vecf4(img.pivot, img.aspect, s.flat ? 1.f : 0.f),
            });
        }
    }

    static blend_t decal_group(blend_t blend)
    {
        switch(blend)
        {
        case blend_t::multiply:
        case blend_t::double_multiply:
        case blend_t::add:
        case blend_t::component_max:
            return blend;
        default:
            return blend_t::alpha_blend;
        }
    }

    void add_decal(BitmapCache<V>& cache, EffectScene::decal_t const& d)
    {
        image_t const& img = image(cache, d.bitmap, 0, d.frame);
        if(!img.ok)
            return;
        /* A maximum takes no alpha, so it fades by its colour */
        f32 const fade = d.blend == blend_t::component_max ? d.color.a : 1.f;
        for(size_t i = 0; i < d.positions.size(); i++)
            vertices.push_back({
                .position = d.positions[i],
                .tex      = Vecf2(
                    glm::mix(img.rect.x, img.rect.z, d.uv[i].x),
                    glm::mix(img.rect.w, img.rect.y, d.uv[i].y)),
                .color  = Vecf4(Vecf3(d.color) * fade, d.color.a),
                .atlas  = img.atlas,
                .source = Vecf4(img.format, img.layer, 3.f, img.opaque),
            });
    }

    /* World triangles, drawn as decals are */
    void add_mesh(BitmapCache<V>& cache, EffectScene::mesh_t const& m)
    {
        image_t const& img = image(cache, m.bitmap, 0, 0);
        if(!img.ok)
            return;
        for(size_t i = 0; i < m.positions.size(); i++)
            vertices.push_back({
                .position = m.positions[i],
                .tex      = Vecf2(
                    glm::mix(img.rect.x, img.rect.z, m.uv[i].x),
                    glm::mix(img.rect.w, img.rect.y, m.uv[i].y)),
                .color  = m.color,
                .atlas  = img.atlas,
                .source = Vecf4(
                    img.format, img.layer, 3.f,
                    img.opaque + (m.ignore_alpha && std::fmod(img.opaque, 16.f) < .5f ? 1.f : 0.f)),
            });
    }

    void add_ribbon(BitmapCache<V>& cache, EffectScene::ribbon_t const& r)
    {
        image_t const& img = image(cache, r.bitmap, r.sequence, 0);
        if(!img.ok)
            return;
        /* Repeats within its sprite, which the atlas transform takes in */
        Vecf4 const atlas(
            Vecf2(img.atlas) *
                Vecf2(img.rect.z - img.rect.x, img.rect.w - img.rect.y),
            Vecf2(img.atlas.z, img.atlas.w) +
                Vecf2(img.atlas) * Vecf2(img.rect.x, img.rect.y));
        auto const& pts = r.points;
        auto tangent = [&pts](size_t i) {
            size_t const a = i > 0 ? i - 1 : i;
            size_t const b = i + 1 < pts.size() ? i + 1 : i;
            return pts[b].position - pts[a].position;
        };
        auto vertex = [&](size_t i, f32 side) {
            return vertex_t{
                .position = pts[i].position,
                .axis     = tangent(i),
                .corner   = Vecf4(side, 0.f, pts[i].width * .5f, 0.f),
                .tex      = Vecf2(pts[i].v, side > 0.f ? 1.f : 0.f),
                .color    = pts[i].color,
                .atlas    = atlas,
                .source   = Vecf4(img.format, img.layer, 1.f, img.opaque),
                .shape    = Vecf4(.5f, .5f, 1.f, 0.f),
            };
        };
        for(size_t i = 0; i + 1 < pts.size(); i++)
        {
            vertex_t const a0 = vertex(i, -1.f), a1 = vertex(i, 1.f);
            vertex_t const b0 = vertex(i + 1, -1.f), b1 = vertex(i + 1, 1.f);
            vertices.insert(vertices.end(), {a0, b0, b1, a0, b1, a1});
        }
    }

    /* Reflections strung along the line from the flare through the
     * centre of each viewer's screen */
    void build_flares(
        EffectScene const& scene, BitmapCache<V>& cache, std::vector<viewer_t> const& viewers)
    {
        using reflection_flags = blam::scn::lens_flare::reflection_t::flags_t;
        flare_batches.clear();
        for(auto const& viewer : viewers)
        {
            batch_t batch{
                .offset = static_cast<u32>(vertices.size()),
                .mode   = 1.f,
                .blend  = {.additive = true},
            };
            for(auto const& flare : scene.flares)
            {
                f32 const vis = viewer.seat < 4 ? flare.visibility[viewer.seat] : 0.f;
                if(vis <= .002f)
                    continue;
                Vecf4 const clip =
                    viewer.matrix * Vecf4(flare.position, flare.infinite ? 0.f : 1.f);
                if(clip.w <= 1e-4f)
                    continue;
                Vecf2 const at = Vecf2(clip) / clip.w;
                if(std::abs(at.x) > 1.2f || std::abs(at.y) > 1.2f)
                    continue;
                auto reflections = flare.tag->reflections.data(cache.magic);
                if(!reflections.has_value())
                    continue;
                for(auto const& r : reflections.value())
                {
                    image_t const& img = image(
                        cache,
                        &static_cast<blam::tagref_t const&>(flare.tag->bitmap),
                        -1,
                        r.bitmap_index);
                    if(!img.ok)
                        continue;
                    bool const fixed =
                        (r.flags & reflection_flags::radius_not_scaled_by_distance) !=
                        reflection_flags::none;
                    f32 const radius = std::max(r.radius.x, r.radius.y);
                    /* Screen fractions are NDC half-sizes; world radii shrink with depth */
                    f32 const half = flare.screen ? flare.scale * radius
                                     : fixed || flare.infinite
                                         ? radius
                                         : flare.scale * radius * viewer.focal / clip.w;
                    Vecf3 const tint(r.tint_color.y, r.tint_color.z, r.tint_color.w);
                    Vecf3 const rgb =
                        glm::mix(flare.color, tint, r.tint_color.x) *
                        std::max(r.brightness.x, r.brightness.y) * vis * flare_gain;
                    Vecf2 const centre = at * (1.f - 2.f * r.position);
                    static std::array<Vecf2, 6> const corners = {{
                        {-1.f, -1.f},
                        {1.f, -1.f},
                        {1.f, 1.f},
                        {-1.f, -1.f},
                        {1.f, 1.f},
                        {-1.f, 1.f},
                    }};
                    for(auto const& c : corners)
                    {
                        Vecf2 const t = (c + 1.f) * .5f;
                        vertices.push_back({
                            .position = Vecf3(centre, 0.f),
                            .axis     = Vecf3(1.f / std::max(viewer.aspect, .1f), 0.f, 0.f),
                            .corner   = Vecf4(c, half, 0.f),
                            .tex      = Vecf2(
                                glm::mix(img.rect.x, img.rect.z, t.x),
                                glm::mix(img.rect.w, img.rect.y, t.y)),
                            .color    = Vecf4(rgb, 1.f),
                            .atlas    = img.atlas,
                            .source   = Vecf4(img.format, img.layer, 2.f, img.opaque),
                            .shape    = Vecf4(.5f, .5f, 1.f, 0.f),
                        });
                    }
                }
            }
            batch.count = static_cast<u32>(vertices.size()) - batch.offset;
            flare_batches.push_back(batch);
        }
    }

    struct texture_run_t
    {
        batch_t batch;
        u32     format{0};
        u32     layer{0};
    };

    static std::pair<u32, u32> texture_of(vertex_t const& v)
    {
        return {static_cast<u32>(v.source.x), static_cast<u32>(v.source.y)};
    }

    /* Only alpha blending depends on draw order, so other batches are
     * reordered to share textures */
    void group_by_texture()
    {
        using triangle_t = std::array<vertex_t, 3>;
        std::vector<triangle_t> triangles;
        auto                    group = [&](batch_t const& batch) {
            if(!batch.blend.additive && !batch.blend.multiply &&
               !batch.blend.maximum)
                return;
            auto first = vertices.begin() + batch.offset;
            triangles.resize(batch.count / 3);
            for(size_t i = 0; i < triangles.size(); i++)
                std::copy_n(first + i * 3, 3, triangles[i].begin());
            std::stable_sort(
                triangles.begin(),
                triangles.end(),
                [](auto const& a, auto const& b) {
                    return texture_of(a[0]) < texture_of(b[0]);
                });
            for(size_t i = 0; i < triangles.size(); i++)
                std::copy_n(triangles[i].begin(), 3, first + i * 3);
        };
        for(auto const& batch : batches)
            group(batch);
        for(auto const& batch : flare_batches)
            group(batch);
    }

    /* Splits a batch where its texture changes */
    static void split_by_texture(
        std::vector<vertex_t> const& vertices,
        batch_t const&               batch,
        std::vector<texture_run_t>&  runs)
    {
        for(u32 i = batch.offset; i < batch.offset + batch.count; i += 3)
        {
            auto const [format, layer] = texture_of(vertices[i]);
            if(i == batch.offset || runs.back().format != format ||
               runs.back().layer != layer)
            {
                texture_run_t run{
                    .batch = batch, .format = format, .layer = layer};
                run.batch.offset = i;
                run.batch.count  = 0;
                runs.push_back(run);
            }
            runs.back().batch.count += 3;
        }
    }

    void upload()
    {
        if(vertices.empty())
            return;
        current = (current + 1) % buffers.size();
        buffer  = buffers[current];
        array->set_buffer(gfx::buffers::vertex, buffer, 0);
        auto const bytes = semantic::Bytes::ofContainer(vertices).view;
        if(bytes.size() > capacities[current])
        {
            capacities[current] = bytes.size() * 2;
            buffer->commit(capacities[current]);
        }
        buffer->discard();
        buffer->update(0, bytes);
    }

    std::array<std::shared_ptr<gfx::buffer_t>, 3> buffers;
    std::array<size_t, 3>                         capacities{};
    u32                                           current{0};
};
