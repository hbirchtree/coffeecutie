#pragma once

#include "gx/quads.h"
#include "loading/blam_files.h"
#include "ui/hud.h"

#include "../../gx-bsp/text.h"

#include <optional>

namespace gx {

/* The HudScene over the finished view, as UIRenderer lays it out */
struct hud_t
{
    using bitmaps_t = BitmapCache<halo_version>;
    using files_t   = BlamFiles<halo_version>;

    void draw(
        quads_t& quads, HudScene const& scene, files_t const& files, bitmaps_t& bitmaps, texture_store& textures);

    void clear()
    {
        m_font.reset();
    }

  private:
    void draw_view(quads_t& quads, HudScene::view_t const& view, bitmaps_t& bitmaps, texture_store& textures);
    void draw_sprite(
        quads_t& quads, HudScene::sprite_t const& sprite, Vecf2 const& at, bitmaps_t& bitmaps,
        texture_store& textures);
    void draw_texts(quads_t& quads, HudScene::view_t const& view, bitmaps_t& bitmaps, texture_store& textures);
    void add_glyphs(quads_t& quads, std::u16string_view text, Vecf2 pen, Vecf4 const& color);
    void load_font(files_t const& files);

    /* Out of the view's 480 lines, into clip space */
    Vecf2 place(Vecf2 const& p) const
    {
        return {p.x * m_scale.x - 1.f, 1.f - p.y * m_scale.y};
    }

    struct glyphs_t
    {
        std::u16string_view text;
        Vecf2               pen;
        Vecf4               color;
    };

    std::optional<gx_text::font_t> m_font;
    std::vector<glyphs_t>          m_lines;
    Vecf2                          m_scale{1.f};
};

} // namespace gx
