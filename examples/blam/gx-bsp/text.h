#pragma once

/* Halo font glyphs packed into one GX texture at load, for HUD text */

#include <blam/volta/blam_font.h>
#include <coffee/graphics/apis/gexxo/rhi.h>

#include <gccore.h>
#include <malloc.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <string_view>

namespace gx_text {

using libc_types::f32;
using libc_types::i16;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;

struct glyph_t
{
    glm::vec4 uv{0.f};
    glm::vec2 size{0.f};   // texels
    glm::vec2 origin{0.f}; // the pen's point in the glyph
    f32       advance{0.f};
};

class font_t
{
  public:
    static constexpr u16 atlas_width = 256;

    /* The printable ASCII glyphs of a font tag */
    template<typename V>
    bool build(blam::map_container<V> const& c, blam::tag_index<> id)
    {
        auto const* t = blam::tag_at(c, id);
        if(!t || !t->matches(blam::tag_class_t::font))
            return false;
        auto f = t->template data<blam::font>(c.magic);
        if(f.has_error())
            return false;
        auto const& font = *f.value();
        ascend           = blam::from_le(font.ascend_height);
        line = ascend + blam::from_le(font.descend_height) +
               blam::from_le(font.leadin_height);

        // Shelf packing with a gutter, so filtering doesn't bleed
        struct placed_t
        {
            char16_t    ch;
            u16         x, y, w, h;
            char const* px;
        };
        auto chars = font.characters.data(c.magic);
        if(chars.has_error())
            return false;
        std::vector<placed_t> placed;
        u16 x = 1, y = 1, row = 0;
        for(auto const& info : chars.value())
        {
            // Swapped here: the tag's own lookup compares them as stored
            char16_t const ch = blam::from_le(info.character);
            if(ch < 32 || ch >= 127 || m_glyphs.contains(ch))
                continue;
            u16 const w = static_cast<u16>(std::max<i16>(blam::from_le(info.bitmap_width), 0));
            u16 const h = static_cast<u16>(std::max<i16>(blam::from_le(info.bitmap_height), 0));
            decltype(font.pixels) const ref(
                blam::to_le<u32>(static_cast<u32>(w) * h),
                blam::to_le<u32>(
                    blam::from_le(font.pixels_offset) + blam::from_le(info.pixel_offset)));
            auto pixels = ref.data(c.magic);
            if(pixels.has_error() || pixels.value().size() < static_cast<size_t>(w) * h)
                continue;
            if(x + w + 1 > atlas_width)
            {
                x = 1;
                y = static_cast<u16>(y + row + 1);
                row = 0;
            }
            placed.push_back({ch, x, y, w, h, pixels.value().data()});
            m_glyphs[ch] = {
                .size    = {w, h},
                .origin  = {blam::from_le(info.origin.x), blam::from_le(info.origin.y)},
                .advance = static_cast<f32>(blam::from_le(info.character_width)),
            };
            x   = static_cast<u16>(x + w + 1);
            row = std::max(row, h);
        }
        if(placed.empty())
            return false;
        u16 height = 4;
        while(height < y + row + 1)
            height = static_cast<u16>(height * 2);

        // IA8, white with the glyph's coverage as alpha, in GX's 4x4 tiles
        u32 const bytes = static_cast<u32>(atlas_width) * height * 2;
        m_pixels        = static_cast<u8*>(memalign(32, bytes));
        if(!m_pixels)
            return false;
        std::fill(m_pixels, m_pixels + bytes, 0);
        auto texel = [this](u16 tx, u16 ty) {
            u32 const tiles_x = atlas_width / 4;
            u32 const tile    = (ty / 4) * tiles_x + tx / 4;
            return m_pixels + tile * 32 + ((ty % 4) * 4 + tx % 4) * 2;
        };
        for(auto const& p : placed)
        {
            for(u16 gy = 0; gy < p.h; gy++)
                for(u16 gx = 0; gx < p.w; gx++)
                {
                    size_t const i = static_cast<size_t>(gy) * p.w + gx;
                    u8* const    t = texel(p.x + gx, p.y + gy);
                    t[0] = static_cast<u8>(p.px[i]); // alpha
                    t[1] = 0xFF;                     // intensity
                }
            m_glyphs[p.ch].uv = {
                static_cast<f32>(p.x) / atlas_width,
                static_cast<f32>(p.y) / height,
                static_cast<f32>(p.x + p.w) / atlas_width,
                static_cast<f32>(p.y + p.h) / height};
        }
        DCFlushRange(m_pixels, bytes);
        texture = std::make_shared<gexxo::texture_t>(
            gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
        texture->m_storage = m_pixels; // freed with it
        texture->init_raw(m_pixels, atlas_width, height, GX_TF_IA8);
        return true;
    }

    glyph_t const* glyph(char16_t ch) const
    {
        auto it = m_glyphs.find(ch);
        return it == m_glyphs.end() ? nullptr : &it->second;
    }

    f32 measure(std::u16string_view text) const
    {
        f32 out = 0.f;
        for(auto ch : text)
            if(auto const* g = glyph(ch))
                out += g->advance;
        return out;
    }

    std::shared_ptr<gexxo::texture_t> texture;
    f32                               ascend{0.f}, line{0.f};

  private:
    std::map<char16_t, glyph_t> m_glyphs;
    u8*                         m_pixels{nullptr};
};

} // namespace gx_text
