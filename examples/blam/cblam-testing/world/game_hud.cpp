#include "game_hud.h"

#include "caching/caching.h"
#include "selected_version.h"

#include <cstring>

namespace world {

using libc_types::f32;
using libc_types::i32;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf4;

static std::shared_ptr<HudImages::image_t> image_of(blam::bitm::format_t format, u32 width, u32 height)
{
    auto out           = std::make_shared<HudImages::image_t>();
    out->image.isize.x = static_cast<decltype(out->image.isize.x)>(width);
    out->image.isize.y = static_cast<decltype(out->image.isize.y)>(height);
    out->image.depth   = 1;
    out->image.type    = blam::bitm::type_t::tex_2d;
    out->image.format  = format;
    out->image.mipmaps = 0;
    return out;
}

/* The cache uploads multiples of 4 only */
static u32 padded(u32 size)
{
    return (size + 3) & ~3u;
}

std::shared_ptr<HudImages::image_t const> HudImages::of_texels(std::vector<u8> const& rgba, u32 width, u32 height)
{
    size_t const row = size_t(width) * 4;
    if(!width || !height || rgba.size() < row * height)
        return nullptr;
    auto            out = image_of(blam::bitm::format_t::ARGB8, padded(width), padded(height));
    size_t const    to  = size_t(padded(width)) * 4;
    std::vector<u8> texels(to * padded(height));
    for(u32 y = 0; y < height; y++)
    {
        u8* const at = texels.data() + y * to;
        std::memcpy(at, rgba.data() + y * row, row);
        for(size_t x = 0; x < row; x += 4)
            std::swap(at[x], at[x + 2]);
    }
    out->levels.push_back(std::move(texels));
    return out;
}

std::shared_ptr<HudImages::image_t const> HudImages::of_blocks(
    blam::bitm::format_t format, std::vector<u8> blocks, u32 width, u32 height)
{
    auto out = image_of(format, padded(width), padded(height));
    out->levels.push_back(std::move(blocks));
    return out;
}

std::shared_ptr<blam::hud::digits_t const> HudImages::add_digits(
    f32 height, std::function<std::optional<glyph_t>(char)> const& glyph)
{
    /* Apart, so that filtering keeps to each */
    constexpr u32                      gap = 2;
    std::array<glyph_t, 10>            glyphs;
    u32                                width = 0, rows = 0;
    for(size_t i = 0; i < glyphs.size(); i++)
    {
        auto one = glyph(static_cast<char>('0' + i));
        if(!one)
            return nullptr;
        glyphs[i] = std::move(*one);
        width += glyphs[i].width + gap;
        rows = std::max(rows, glyphs[i].height);
    }
    auto            out = std::make_shared<blam::hud::digits_t>();
    std::vector<u8> texels(size_t(width) * rows * 4);
    Vecf2 const     size(padded(width), padded(rows));
    u32             x = 0;
    out->height       = height;
    for(size_t i = 0; i < glyphs.size(); i++)
    {
        auto const& from = glyphs[i];
        for(u32 y = 0; y < from.height; y++)
            std::memcpy(
                texels.data() + (size_t(y) * width + x) * 4,
                from.rgba.data() + size_t(y) * from.width * 4,
                size_t(from.width) * 4);
        out->digits[i] = {
            .image =
                {
                    .index = static_cast<i32>(images.size()),
                    .uv    = Vecf4(x, 0.f, x + from.width, from.height) / Vecf4(size, size),
                    .size  = Vecf2(from.width, from.height),
                },
            .bearing = from.bearing,
            .advance = from.advance,
        };
        x += from.width + gap;
    }
    auto image = of_texels(texels, width, rows);
    if(!image)
        return nullptr;
    images.push_back(std::move(image));
    return out;
}

void publish_hud(compo::EntityContainer& e, HudImages images)
{
    e.subsystem_cast<GameHud>().images =
        e.subsystem_cast<BitmapCache<halo_version>>().adopt(std::move(images.images));
}

} // namespace world
