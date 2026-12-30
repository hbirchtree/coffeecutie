#include "gx/hud.h"

#include <blam/volta/blam_ui.h>
#include <coffee/core/CDebug>
#include <utf8cpp/utf8.h>

namespace gx {

void hud_t::load_font(files_t const& files)
{
    m_font.emplace();
    for(blam::tag_t const& tag : blam::tag_index_view(files.container))
    {
        if(!tag.matches(blam::tag_class_t::hudg))
            continue;
        auto const globals = tag.template data<blam::hud_globals>(files.container.magic);
        if(!globals.has_value())
            break;
        auto const& font = files.container.map->map_type == blam::maptype_t::multiplayer
                               ? globals.value()->multi_player_font
                               : globals.value()->single_player_font;
        if(!m_font->build(files.container, font.tag_id))
            cWarning("gx: no HUD font");
        break;
    }
}

void hud_t::draw(
    quads_t& quads, HudScene const& scene, files_t const& files, bitmaps_t& bitmaps, texture_store& textures)
{
    if(!m_font)
        load_font(files);
    for(auto const& panel : scene.backdrops)
    {
        Vecf4 const rect(panel.min.x, panel.max.y, panel.max.x, panel.min.y);
        if(!panel.bitmap)
        {
            quads.use(quads_t::solid, nullptr);
            quads.add_rect(rect, quads_t::pack(Vecf4(Vecf3(panel.color) * panel.color.a, panel.color.a)));
        } else if(auto const& image = textures.get(bitmaps, bitmaps.resolve(*panel.bitmap), GX_CLAMP))
        {
            quads.use(quads_t::alpha, image);
            quads.add_rect(rect, quads_t::pack(Vecf4(1.f)), panel.uv);
        }
    }
    /* One screen, one player */
    if(!scene.views.empty() && scene.views.front().width > 0.f)
        draw_view(quads, scene.views.front(), bitmaps, textures);

    quads.use(quads_t::solid, nullptr);
    if(f32 const bar = scene.letterbox * 2.f; bar > 0.f)
    {
        quads.add_rect({-1.f, 1.f, 1.f, 1.f - bar}, {0, 0, 0, 255});
        quads.add_rect({-1.f, -1.f + bar, 1.f, -1.f}, {0, 0, 0, 255});
    }
    if(auto const& fade = scene.fade; fade.a > 0.f)
        quads.add_rect({-1.f, 1.f, 1.f, -1.f}, quads_t::pack(Vecf4(Vecf3(fade) * fade.a, fade.a)));
    quads.flush({});
}

void hud_t::draw_view(quads_t& quads, HudScene::view_t const& view, bitmaps_t& bitmaps, texture_store& textures)
{
    m_scale        = {2.f / view.width, 2.f / HudScene::height};
    auto over_mask = [&](quads_t::kind_t kind, Vecf4 const& color) {
        for(auto const& mask : view.masks)
        {
            auto const& image = textures.get(bitmaps, bitmaps.resolve(*mask.bitmap, mask.image), GX_CLAMP);
            if(!image)
                continue;
            quads.use(kind, image);
            quads.add_rect(Vecf4(place(mask.min), place(mask.max)), quads_t::pack(color), mask.uv);
        }
    };
    over_mask(quads_t::darken, Vecf4(1.f));
    if(view.tint.a > 0.f && view.tint_in_masks && !view.masks.empty())
        over_mask(quads_t::clear_of, view.tint);
    else if(view.tint.a > 0.f)
    {
        quads.use(quads_t::solid, nullptr);
        quads.add_rect({-1.f, 1.f, 1.f, -1.f}, quads_t::pack(view.tint));
    }
    for(auto const& sprite : view.sprites)
        draw_sprite(quads, sprite, {0.f, 0.f}, bitmaps, textures);
    if(m_font && m_font->texture)
        draw_texts(quads, view, bitmaps, textures);
}

void hud_t::draw_sprite(
    quads_t& quads, HudScene::sprite_t const& sprite, Vecf2 const& at, bitmaps_t& bitmaps, texture_store& textures)
{
    if(!sprite.bitmap)
        return;
    auto const& image = textures.get(bitmaps, bitmaps.resolve(*sprite.bitmap, sprite.image), GX_CLAMP);
    if(!image)
        return;
    bool const metered = sprite.fill >= 0.f;
    quads.use(metered ? quads_t::meter : quads_t::hud, image, sprite.fill, sprite.empty);
    auto const  color = quads_t::pack(sprite.color);
    Vecf2 const lo = at + sprite.min, hi = at + sprite.max;
    if(sprite.rotation == 0.f)
    {
        quads.add_rect(Vecf4(place(lo), place(hi)), color, sprite.uv);
        return;
    }
    Vecf2 const centre = (lo + hi) * .5f, half = (hi - lo) * .5f;
    f32 const   c = std::cos(sprite.rotation), s = std::sin(sprite.rotation);
    for(auto const& corner : {Vecf2(-1, -1), Vecf2(1, -1), Vecf2(1, 1), Vecf2(-1, -1), Vecf2(1, 1), Vecf2(-1, 1)})
    {
        Vecf2 const d = corner * half;
        quads.add_vertex(
            Vecf3(place(centre + Vecf2(d.x * c - d.y * s, d.x * s + d.y * c)), 0.f), color,
            {corner.x < 0.f ? sprite.uv.x : sprite.uv.z, corner.y < 0.f ? sprite.uv.y : sprite.uv.w});
    }
}

void hud_t::add_glyphs(quads_t& quads, std::u16string_view text, Vecf2 pen, Vecf4 const& color)
{
    quads.use(quads_t::text, m_font->texture);
    auto const packed = quads_t::pack(color);
    for(auto ch : text)
    {
        auto const* g = m_font->glyph(ch);
        if(!g)
            continue;
        if(g->size.x > 0.f && g->size.y > 0.f)
        {
            Vecf2 const at = pen - g->origin;
            quads.add_rect(Vecf4(place(at), place(at + g->size)), packed, g->uv);
        }
        pen.x += g->advance;
    }
}

/* Runs flow left to right, '\n' back to the left edge a line down; icons hang
 * from the top of their line */
void hud_t::draw_texts(quads_t& quads, HudScene::view_t const& view, bitmaps_t& bitmaps, texture_store& textures)
{
    m_lines.clear();
    f32 bottom = 0.f; /* Of the text before */
    for(auto const& text : view.texts)
    {
        Vecf2 pen = text.at + Vecf2(0.f, m_font->ascend);
        if(text.below)
            pen.y = std::max(pen.y, bottom + m_font->ascend);
        for(auto const& run : text.runs)
        {
            std::u16string_view rest = run.text;
            while(!rest.empty())
            {
                auto const end  = rest.find(u'\n');
                auto const line = rest.substr(0, end);
                if(!line.empty())
                    m_lines.push_back({line, pen, text.color});
                pen.x += m_font->measure(line);
                if(end == std::u16string_view::npos)
                    break;
                pen = Vecf2(text.at.x, pen.y + m_font->line);
                rest.remove_prefix(end + 1);
            }
            if(run.icon)
                draw_sprite(quads, *run.icon, {pen.x, pen.y - m_font->ascend}, bitmaps, textures);
            pen.x += run.advance;
        }
        bottom = pen.y - m_font->ascend + m_font->line;
    }
    for(auto const& line : m_lines)
        add_glyphs(quads, line.text, line.pen, line.color);

    for(auto const& line : view.typeset)
    {
        std::u16string whole;
        for(auto const& run : line.runs)
            whole += utf8::utf8to16(utf8::replace_invalid(run.text));
        if(whole.empty())
            continue;
        f32 const back = line.centred ? m_font->measure(whole) * .5f : 0.f;
        add_glyphs(quads, whole, line.at - Vecf2(back, 0.f), line.runs.front().color);
    }
}

} // namespace gx
