#include "gx/menu.h"

#include <coffee/core/CDebug>

#include <malloc.h>

namespace gx {

/* A font's glyphs where FontCache placed them, their coverage in GX's 8x8 tiles of I4 */
texture_ptr const& menu_t::font(fonts_t& fonts, u32 id)
{
    auto [it, fresh] = m_fonts.try_emplace(id);
    auto& out        = it->second;
    auto  item_it    = fonts.find_id(id);
    if(!fresh || item_it == fonts.end())
        return out;
    FontItem const& item  = item_it->second;
    u32 const       bytes = item.atlas_size * item.atlas_size / 2;
    auto*           into  = static_cast<u8*>(memalign(32, bytes));
    if(!into)
    {
        cWarning("gx: no room for a {}x{} font", item.atlas_size, item.atlas_size);
        return out;
    }
    std::fill(into, into + bytes, 0);
    for(auto const& ch : fonts.characters_of(item))
    {
        auto const glyph = item.glyph_map.find(ch.character);
        if(glyph == item.glyph_map.end() || !glyph->second.drawable())
            continue;
        auto const& g      = glyph->second;
        u32 const   size   = static_cast<u32>(ch.bitmap_width) * ch.bitmap_height;
        auto const  pixels = item.font->pixel_data(ch.pixel_offset, size).data(item.magic);
        if(pixels.has_error() || pixels.value().size() < size || ch.bitmap_width != g.bitmap_width)
            continue;
        auto const* from = reinterpret_cast<u8 const*>(pixels.value().data());
        for(u32 row = 0; row < static_cast<u32>(g.bitmap_height); row++)
            for(u32 col = 0; col < static_cast<u32>(g.bitmap_width); col++)
            {
                u32 const x = g.atlas_x + col, y = g.atlas_y + row;
                u8&       texel = into[((y / 8) * (item.atlas_size / 8) + x / 8) * 32 + (y % 8) * 4 + (x % 8) / 2];
                texel |= (*from++ & 0xF0) >> (x % 2 ? 4 : 0);
            }
    }
    DCFlushRange(into, bytes);
    out            = std::make_shared<gexxo::texture_t>(gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
    out->m_storage = into; /* Freed with it */
    out->init_raw(into, static_cast<u16>(item.atlas_size), static_cast<u16>(item.atlas_size), GX_TF_I4);
    return out;
}

void menu_t::draw(quads_t& quads, UIQuads const& menu, bitmaps_t& bitmaps, fonts_t& fonts, texture_store& textures)
{
    /* Laid out from the map before this one */
    if(menu.generation != bitmaps.generation)
        return;
    for(auto const& range : menu.ranges)
        for(u32 at = range.offset; at + 6 <= range.offset + range.count; at += 6)
        {
            auto const& quad   = menu.quads.at(at / 6);
            u32 const   source = quad.texture_source.x, id = source & 0xFFFFFF;
            Vecf4       color  = quad.color;
            if(quad.extra[0] & UIQuads::solid)
            {
                quads.use(quads_t::solid, nullptr);
                color = Vecf4(Vecf3(color) * color.a, color.a);
            } else if(source >> 24 == UIQuads::font_source)
            {
                auto const& texture = font(fonts, id);
                if(!texture)
                    continue;
                quads.use(quads_t::coverage, texture);
            } else
            {
                auto const& texture = textures.get(bitmaps, generation_idx_t{id, bitmaps.generation}, GX_CLAMP);
                if(!texture)
                    continue;
                quads.use(quads_t::alpha, texture);
                if(!(quad.extra[0] & UIQuads::use_alpha))
                    color.a = 1.f;
            }
            auto const packed = quads_t::pack(color);
            auto const& uv    = quad.tex_scale_offset;
            for(u32 i = at; i < at + 6; i++)
            {
                auto const& v = menu.vertices.at(i);
                quads.add_vertex(
                    Vecf3(Vecf2(range.matrix * Vecf3(v.position, 1.f)), 0.f), packed,
                    Vecf2(uv.z, uv.w) + v.tex_coord * Vecf2(uv.x, uv.y));
            }
        }
    quads.flush({});
}

} // namespace gx
