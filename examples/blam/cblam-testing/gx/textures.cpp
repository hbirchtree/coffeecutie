#include "gx/textures.h"

#include <coffee/core/CDebug>
#include <malloc.h>
#include <ogc/cache.h>

namespace gx {
namespace {

using blam::bitm::format_t;

constexpr u32 budget      = 5 * 1024 * 1024;
constexpr u32 max_side    = 256; /*!< Larger levels are left in the map */
constexpr u32 retry_after = 120; /*!< Frames */

struct gx_format_t
{
    u8  format;
    u32 tile_w, tile_h, tile_bytes;
};

std::optional<gx_format_t> gx_format(format_t fmt)
{
    switch(fmt)
    {
    case format_t::BC1_GX_TILED:
        return gx_format_t{GX_TF_CMPR, 8, 8, 32};
    case format_t::RGB565_GX_TILED:
        return gx_format_t{GX_TF_RGB565, 4, 4, 32};
    case format_t::RGB5A3_GX_TILED:
        return gx_format_t{GX_TF_RGB5A3, 4, 4, 32};
    case format_t::IA8_GX_TILED:
        return gx_format_t{GX_TF_IA8, 4, 4, 32};
    case format_t::I8_GX_TILED:
        return gx_format_t{GX_TF_I8, 8, 4, 32};
    default:
        return std::nullopt;
    }
}

u32 level_bytes(gx_format_t const& f, u32 w, u32 h)
{
    return ((w + f.tile_w - 1) / f.tile_w) * ((h + f.tile_h - 1) / f.tile_h) * f.tile_bytes;
}

} // namespace

bool texture_store::make_room(u32 bytes)
{
    while(m_bytes + bytes > budget)
    {
        /* The GP may still be reading what the last frame drew with */
        auto oldest = m_entries.end();
        for(auto it = m_entries.begin(); it != m_entries.end(); ++it)
            if(it->second.texture && it->second.used + 2 < m_frame &&
               (oldest == m_entries.end() || it->second.used < oldest->second.used))
                oldest = it;
        if(oldest == m_entries.end())
            return false;
        m_bytes -= oldest->second.bytes;
        m_entries.erase(oldest);
    }
    return true;
}

void texture_store::load(bitmaps_t& bitmaps, BitmapItem const& item, u8 wrap, entry_t& out)
{
    out.retry_at    = ~0u;
    auto const& img = *item.image.mip;
    auto const  fmt = gx_format(blam::from_le(img.format));
    if(!fmt || img.isize.x <= 0 || img.isize.y <= 0)
    {
        cWarning("gx: no GX texels in {}, format {}", item.tag->to_name().to_string(bitmaps.magic),
                 static_cast<u32>(blam::from_le(img.format)));
        return;
    }
    /* RGB5A3 is stored from half the image's size down */
    u32 const halved = fmt->format == GX_TF_RGB5A3 ? 1 : 0;
    u32       w      = std::max<u32>(img.isize.x >> halved, 1);
    u32       h      = std::max<u32>(img.isize.y >> halved, 1);
    u32       lod    = blam::from_le(img.mipmaps);
    u32       skip   = 0;
    for(; lod && std::max(w, h) > max_side; lod--)
    {
        skip += level_bytes(*fmt, w, h);
        w = std::max(w / 2, 1u);
        h = std::max(h / 2, 1u);
    }
    u32 const total = blam::from_le(img.size);
    if(skip >= total)
        return;
    u32 const bytes = (total - skip + 31) & ~31u;
    out.retry_at    = m_frame + retry_after;
    if(!make_room(bytes))
        return;
    auto texels = blam::reference<u8>{img.size, img.offset}.data(bitmaps.bitm_magic);
    if(texels.has_error())
        return;
    void* tiled = memalign(32, bytes);
    if(!tiled)
        return;
    std::memcpy(tiled, texels.value().data() + skip, total - skip);
    DCFlushRange(tiled, bytes);
    /* Transcoded Xbox levels under one 8x8 CMPR tile come out wrong */
    while(lod && std::min(w >> lod, h >> lod) < 8)
        lod--;
    out.texture = std::make_shared<gexxo::texture_t>(
        gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
    out.texture->m_storage = tiled;
    out.texture->init_raw(tiled, w, h, fmt->format, wrap, wrap, static_cast<u8>(lod));
    out.bytes = bytes;
    m_bytes += bytes;
}

texture_ptr const& texture_store::get(bitmaps_t& bitmaps, BitmapItem const& item, u8 wrap)
{
    static texture_ptr const none;
    if(!item.image.mip)
        return none;
    auto const key = std::make_pair(item.image.mip, wrap);
    auto       it  = m_entries.find(key);
    if(it == m_entries.end() || (!it->second.texture && m_frame >= it->second.retry_at))
    {
        entry_t made;
        load(bitmaps, item, wrap, made);
        it = m_entries.insert_or_assign(key, std::move(made)).first;
    }
    it->second.used = m_frame;
    return it->second.texture;
}

texture_ptr const& texture_store::get(bitmaps_t& bitmaps, generation_idx_t id, u8 wrap)
{
    static texture_ptr const none;
    if(!id.valid() || id.gen != bitmaps.generation)
        return none;
    auto it = bitmaps.find(id);
    return it == bitmaps.end() ? none : get(bitmaps, it->second, wrap);
}

void texture_store::clear()
{
    m_entries.clear();
    m_bytes = 0;
}

} // namespace gx
