#include "gx/effects.h"

#include <blam/volta/blam_effects.h>
#include <malloc.h>
#include <ogc/cache.h>

namespace gx {
namespace {

using blend_t = EffectScene::blend_t;
using kind_t  = quads_t::kind_t;

constexpr f32 decal_lift = .004f; /*!< Of the way to the eye, so decals clear the wall they are on */

kind_t kind_of(blend_t blend)
{
    switch(blend)
    {
    case blend_t::multiply:
    case blend_t::component_min:
        return quads_t::multiply;
    case blend_t::double_multiply:
        return quads_t::double_multiply;
    case blend_t::add:
    case blend_t::component_max:
        return quads_t::add;
    default:
        return quads_t::alpha;
    }
}

/* Darkening first, brightening last, as EffectDrawer groups them */
u32 group_of(blend_t blend)
{
    switch(kind_of(blend))
    {
    case quads_t::multiply:
    case quads_t::double_multiply:
        return 1;
    case quads_t::add:
        return 2;
    default:
        return 0;
    }
}

Vecf2 within(Vecf4 const& rect, Vecf2 const& at)
{
    return {glm::mix(rect.x, rect.z, at.x), glm::mix(rect.y, rect.w, at.y)};
}

constexpr std::array<std::array<f32, 2>, 6> corners{{{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}}};

/* White, fading out from the middle: IA8 stored as MapTranscode does */
texture_ptr make_glow()
{
    constexpr u32 size = 32;
    auto*         out  = static_cast<u8*>(memalign(32, size * size * 2));
    if(!out)
        return nullptr;
    auto* at = out;
    for(u32 ty = 0; ty < size; ty += 4)
        for(u32 tx = 0; tx < size; tx += 4)
            for(u32 i = 0; i < 16; i++)
            {
                Vecf2 const p = (Vecf2(tx + i % 4, ty + i / 4) + .5f) / f32(size) * 2.f - 1.f;
                f32 const   a = std::clamp(1.f - glm::length(p), 0.f, 1.f);
                *at++         = 255;
                *at++         = static_cast<u8>(a * a * 255.f);
            }
    DCFlushRange(out, size * size * 2);
    auto made = std::make_shared<gexxo::texture_t>(gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
    made->m_storage = out;
    made->init_raw(out, size, size, GX_TF_IA8);
    return made;
}

} // namespace

effects_t::image_t const& effects_t::image(
    bitmaps_t& bitmaps, blam::tagref_t const* bitmap, i16 sequence, i16 frame)
{
    auto [it, added] = m_images.try_emplace(std::tuple{bitmap, sequence, frame});
    image_t& out     = it->second;
    if(!added)
        return out;
    if(!bitmap || !bitmap->valid())
    {
        out.glow = true;
        return out;
    }
    auto const first = bitmaps.resolve(*bitmap, 0);
    if(!first.valid())
        return out;
    auto const& found = bitmaps.find(first)->second;
    if(!found.header)
        return out;
    auto const& magic = found.magic;
    auto const  images = found.header->images.data(magic);
    /* A negative sequence names the image directly */
    i16 index = sequence < 0 ? frame : 0;
    if(auto sequences = found.header->sequences.data(magic);
       sequences.has_value() && sequence >= 0 && static_cast<size_t>(sequence) < sequences.value().size())
    {
        auto const& seq     = sequences.value()[static_cast<size_t>(sequence)];
        auto        sprites = seq.sprites.data(magic);
        if(sprites.has_value() && !sprites.value().empty())
        {
            auto const& sprite = sprites.value()[static_cast<size_t>(frame) % sprites.value().size()];
            index              = sprite.bitmap_index;
            out.rect           = Vecf4(sprite.left, sprite.top, sprite.right, sprite.bottom);
            Vecf2 const extent(sprite.right - sprite.left, sprite.bottom - sprite.top);
            if(extent.x > 0.f && extent.y > 0.f)
                out.pivot = glm::clamp(Vecf2(sprite.registration_point) / extent, Vecf2(0.f), Vecf2(1.f));
            if(images.has_value() && static_cast<size_t>(index) < images.value().size())
            {
                auto const& size = images.value()[static_cast<size_t>(index)].isize;
                if(extent.y * size.y > 0.f)
                    out.aspect = (extent.x * size.x) / (extent.y * size.y);
            }
        } else if(seq.bitmap_count > 0)
            index = static_cast<i16>(seq.first_bitmap + static_cast<u32>(frame) % seq.bitmap_count);
    }
    out.bitmap = bitmaps.resolve(*bitmap, index);
    return out;
}

texture_ptr const& effects_t::texture(bitmaps_t& bitmaps, texture_store& textures, image_t const& image, u8 wrap)
{
    if(!image.glow)
        return textures.get(bitmaps, image.bitmap, wrap);
    if(!m_glow)
        m_glow = make_glow();
    return m_glow;
}

void effects_t::build(
    quads_t& quads, EffectScene const& scene, bitmaps_t& bitmaps, texture_store& textures, viewer_t const& viewer,
    bool first_person)
{
    auto const mine = [&](EffectScene::audience_t const& a) {
        return a.sees(viewer.seat) && a.only_seat.has_value() == first_person;
    };
    Vecf3 const cam_right(viewer.view[0][0], viewer.view[1][0], viewer.view[2][0]);
    Vecf3 const cam_up(viewer.view[0][1], viewer.view[1][1], viewer.view[2][1]);
    Vecf3 const cam_back(viewer.view[0][2], viewer.view[1][2], viewer.view[2][2]);

    /* Triangles lying in the world: decals, a flag's cloth */
    auto flat = [&](auto const& m, i16 frame, f32 lift) {
        image_t const&     img = image(bitmaps, m.bitmap, 0, frame);
        texture_ptr const& tex = texture(bitmaps, textures, img, GX_CLAMP);
        if(!tex)
            return;
        quads.use(kind_of(m.blend), tex);
        auto const color = quads_t::pack(m.color);
        for(size_t i = 0; i < m.positions.size(); i++)
            quads.add_vertex(glm::mix(m.positions[i], viewer.eye, lift), color, within(img.rect, {m.uv[i].x, 1.f - m.uv[i].y}));
    };
    if(!first_person)
        for(u32 group = 0; group < 3; group++)
            for(auto const* d : scene.decals)
                if(group_of(d->blend) == group)
                    flat(*d, d->frame, decal_lift);

    /* Back to front, so alpha blending layers right */
    m_sprites.clear();
    for(auto const& s : scene.sprites)
    {
        Vecf3 const d     = s.position - viewer.eye;
        f32 const   depth = glm::dot(d, d);
        if(!mine(s.audience) || s.radius <= 0.f || s.color.a <= 0.f || !std::isfinite(depth) ||
           glm::dot(d, cam_back) > s.radius * 2.f)
            continue;
        m_sprites.emplace_back(depth, &s);
    }
    std::sort(m_sprites.begin(), m_sprites.end(), [](auto const& a, auto const& b) { return a.first > b.first; });

    auto sprite = [&](EffectScene::sprite_t const& s) {
        image_t const&     img = image(bitmaps, s.bitmap, s.sequence, s.frame);
        texture_ptr const& tex = texture(bitmaps, textures, img, GX_CLAMP);
        if(!tex)
            return;
        quads.use(kind_of(s.blend), tex);
        f32 const   aspect  = std::max(img.aspect, .01f);
        Vecf2 const size    = 2.f * s.radius * Vecf2(std::min(aspect, 1.f), std::min(1.f / aspect, 1.f));
        f32 const   stretch = glm::length(s.axis);
        f32 const   c = std::cos(s.rotation), n = std::sin(s.rotation);
        Vecf3       x = cam_right * c + cam_up * n, y = cam_up * c - cam_right * n;
        if(stretch > 1e-4f && s.flat)
        {
            Vecf3 const axis = s.axis / stretch;
            Vecf3 const side = glm::normalize(
                glm::cross(axis, std::abs(axis.z) < .9f ? Vecf3(0.f, 0.f, 1.f) : Vecf3(1.f, 0.f, 0.f)));
            Vecf3 const over = glm::cross(axis, side);
            x                = side * c + over * n;
            y                = over * c - side * n;
        } else if(stretch > 1e-4f)
        {
            x                = s.axis / stretch;
            Vecf3 const side = glm::cross(x, viewer.eye - s.position);
            f32 const   wide = glm::length(side);
            y                = wide > 1e-4f ? side / wide : cam_right;
        }
        auto const color = quads_t::pack(s.color);
        for(auto const& corner : corners)
        {
            Vecf2 const at = (Vecf2(corner[0], corner[1]) + 1.f) * .5f;
            Vecf2 const p  = (at - Vecf2(img.pivot.x, 1.f - img.pivot.y)) * size;
            quads.add_vertex(s.position + x * p.x + y * p.y, color, within(img.rect, {at.x, 1.f - at.y}));
        }
    };

    auto ribbon = [&](EffectScene::ribbon_t const& r) {
        auto const& pts = r.points;
        if(pts.size() < 2)
            return;
        image_t const&     img = image(bitmaps, r.bitmap, r.sequence, 0);
        texture_ptr const& tex = texture(bitmaps, textures, img, GX_REPEAT);
        if(!tex)
            return;
        quads.use(kind_of(r.blend), tex);
        std::array<Vecf3, 2> edge, before{};
        for(size_t i = 0; i < pts.size(); i++)
        {
            Vecf3 const along = pts[std::min(i + 1, pts.size() - 1)].position - pts[i > 0 ? i - 1 : 0].position;
            Vecf3       side  = glm::cross(along, viewer.eye - pts[i].position);
            f32 const   wide  = glm::length(side);
            side              = (wide > 1e-4f ? side / wide : cam_right) * (pts[i].width * .5f);
            edge              = {pts[i].position - side, pts[i].position + side};
            if(i > 0)
            {
                auto const near = quads_t::pack(pts[i - 1].color), far = quads_t::pack(pts[i].color);
                auto       put  = [&](Vecf3 const& p, auto const& color, f32 v, f32 across) {
                    quads.add_vertex(p, color, within(img.rect, {v, across}));
                };
                f32 const v0 = pts[i - 1].v, v1 = pts[i].v;
                put(before[0], near, v0, 0.f);
                put(edge[0], far, v1, 0.f);
                put(edge[1], far, v1, 1.f);
                put(before[0], near, v0, 0.f);
                put(edge[1], far, v1, 1.f);
                put(before[1], near, v0, 1.f);
            }
            before = edge;
        }
    };

    for(u32 group = 0; group < 3; group++)
    {
        for(auto const& [_, s] : m_sprites)
            if(group_of(s->blend) == group)
                sprite(*s);
        for(auto const& r : scene.ribbons)
            if(group_of(r.blend) == group && mine(r.audience))
                ribbon(r);
        for(auto const& m : scene.meshes)
            if(group_of(m.blend) == group && mine(m.audience))
                flat(m, 0, 0.f);
    }
}

void effects_t::build_flares(
    quads_t& quads, EffectScene const& scene, bitmaps_t& bitmaps, texture_store& textures, viewer_t const& viewer)
{
    using reflection_flags = blam::scn::lens_flare::reflection_t::flags_t;
    f32 const   tan_y = std::tan(glm::radians(viewer.fov_y) * .5f);
    Vecf2 const plane(tan_y * viewer.aspect, tan_y); /* Half the view, a unit away */
    for(auto const& flare : scene.flares)
    {
        f32 const seen = viewer.seat < flare.visibility.size() ? flare.visibility[viewer.seat] : 0.f;
        if(seen <= .002f || !flare.tag)
            continue;
        Vecf3 const in_view = viewer.view * Vecf4(flare.position, flare.infinite ? 0.f : 1.f);
        f32 const   depth   = -in_view.z;
        if(depth <= 1e-4f)
            continue;
        Vecf2 const at = Vecf2(in_view) / depth / plane;
        if(std::abs(at.x) > 1.2f || std::abs(at.y) > 1.2f)
            continue;
        auto const reflections = flare.tag->reflections.data(bitmaps.magic);
        if(!reflections.has_value())
            continue;
        for(auto const& r : reflections.value())
        {
            image_t const& img =
                image(bitmaps, &static_cast<blam::tagref_t const&>(flare.tag->bitmap), -1, r.bitmap_index);
            texture_ptr const& tex = texture(bitmaps, textures, img, GX_CLAMP);
            if(!tex)
                continue;
            quads.use(quads_t::add, tex);
            bool const fixed = (r.flags & reflection_flags::radius_not_scaled_by_distance) != reflection_flags::none;
            f32 const  radius = std::max(r.radius.x, r.radius.y);
            /* Fractions of the screen; world radii shrink with depth */
            f32 const half = (flare.screen             ? flare.scale * radius
                              : fixed || flare.infinite ? radius
                                                        : flare.scale * radius / tan_y / depth) *
                             tan_y;
            Vecf3 const tint(r.tint_color.y, r.tint_color.z, r.tint_color.w);
            Vecf3 const rgb = glm::mix(flare.color, tint, r.tint_color.x) *
                              std::max(r.brightness.x, r.brightness.y) * seen;
            Vecf2 const centre = at * (1.f - 2.f * r.position) * plane;
            auto const  color  = quads_t::pack(Vecf4(rgb, 1.f));
            for(auto const& corner : corners)
                quads.add_vertex(
                    Vecf3(centre + Vecf2(corner[0], corner[1]) * half, -1.f), color,
                    within(img.rect, {corner[0] * .5f + .5f, .5f - corner[1] * .5f}));
        }
    }
}

} // namespace gx
