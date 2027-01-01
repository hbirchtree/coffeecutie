#pragma once

#include "../volta/blam_structures.h"

#include <cstdlib>
#include <optional>
#include <vector>

namespace blam {

/*!
 * \brief A Halo 2 or 3 font's glyph, run-length coded 4-bit ARGB (after
 * Lord Zedd's FontPackager), as RGBA8: white with the coverage in alpha for
 * the usual one, tinted where the font says so. None if the data runs out.
 */
inline std::optional<std::vector<u8>> decode_glyph(Span<const u8> data, u32 width, u32 height)
{
    std::vector<u8> out(static_cast<size_t>(width) * height * 4, 0);
    size_t const    size  = data.size();
    size_t     pixel = 0;
    size_t     total = static_cast<size_t>(width) * height;
    u16        base  = 0xFFF; /* rgb, 4 bits each */
    auto       put   = [&](u32 count, u16 argb) {
        for(u32 i = 0; i < count && pixel < total; i++, pixel++)
        {
            u8* p = out.data() + pixel * 4;
            p[0] = static_cast<u8>(((argb >> 8) & 0xF) * 17);
            p[1] = static_cast<u8>(((argb >> 4) & 0xF) * 17);
            p[2] = static_cast<u8>((argb & 0xF) * 17);
            p[3] = static_cast<u8>(((argb >> 12) & 0xF) * 17);
        }
    };
    for(size_t i = 0; i < size && pixel < total; i++)
    {
        u8 code  = data[i];
        u8 flags = code >> 6;
        u8 value = code & 0x3F;
        if(flags < 2)
        {
            if(code == 0)
            {
                /* Literal ARGB pixel, which also sets the colour */
                if(i + 2 >= size)
                    return std::nullopt;
                u16 argb = static_cast<u16>((data[i + 1] << 8) | data[i + 2]);
                i += 2;
                put(1, argb);
                base = argb & 0xFFF;
            } else
                /* A run of the colour: transparent, or opaque */
                put(value, static_cast<u16>(base | (flags ? 0xF000 : 0)));
            continue;
        }
        /* Two 3-bit alphas, or one plus a short run */
        u16 hi = (code >> 3) & 7;
        hi     = static_cast<u16>((hi << 1) | (hi & 1));
        put(1, static_cast<u16>((hi << 12) | base));
        u16 lo = code & 7;
        if(flags != 2)
        {
            lo = static_cast<u16>((lo << 1) | (lo & 1));
            put(1, static_cast<u16>((lo << 12) | base));
        } else if(lo != 0)
        {
            u16 argb  = (lo & 4) ? base : static_cast<u16>(base | 0xF000);
            u32 count = static_cast<u32>(std::abs(5 - static_cast<int>(lo & 3)));
            put(count, argb);
        }
    }
    return out;
}

} // namespace blam
