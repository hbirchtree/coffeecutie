#include "gx/pack.h"

#include <array>
#include <cstring>
#include <utility>

namespace gx {
namespace {

using libc_types::i32;
using libc_types::u16;

struct texel_t
{
    i32 r, g, b;
};

/* Four by four texels, and which of them are clear, or matter to nobody */
struct block_t
{
    std::array<texel_t, 16> texels;
    u32                     clear{0}, unused{0};
};

/* What a lightmap is filled with where no surface has its light */
constexpr bool is_filler(u32 c)
{
    return c == 0xF800 || c == 0xFFE0;
}

texel_t from_565(u32 c)
{
    u32 const r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    return {static_cast<i32>((r << 3) | (r >> 2)), static_cast<i32>((g << 2) | (g >> 4)),
            static_cast<i32>((b << 3) | (b >> 2))};
}

u32 to_565(texel_t const& c)
{
    return static_cast<u32>(((c.r * 31 + 127) / 255) << 11 | ((c.g * 63 + 127) / 255) << 5 | ((c.b * 31 + 127) / 255));
}

u32 read_u16(u8 const* at)
{
    return static_cast<u32>(at[0] << 8 | at[1]);
}

i32 dot(texel_t const& a, texel_t const& b)
{
    return a.r * b.r + a.g * b.g + a.b * b.b;
}

texel_t less(texel_t const& a, texel_t const& b)
{
    return {a.r - b.r, a.g - b.g, a.b - b.b};
}

/* Its darkest and brightest texels are the ends, the others the nearest of the
 * steps between. Clear ones need the kind with one step and a clear index */
void write_block(block_t const& in, u8* out)
{
    constexpr texel_t luma{2, 5, 1};
    i32               low = 0x7fffffff, high = -1;
    texel_t           dark{}, bright{};
    for(u32 i = 0; i < 16; i++)
    {
        if(((in.clear | in.unused) >> i) & 1)
            continue;
        i32 const l = dot(in.texels[i], luma);
        if(l < low)
            low = l, dark = in.texels[i];
        if(l > high)
            high = l, bright = in.texels[i];
    }
    u32 c0 = to_565(bright), c1 = to_565(dark);
    if((c0 < c1) != (in.clear != 0))
        std::swap(c0, c1);
    texel_t const from = from_565(c0), way = less(from_565(c1), from);
    i32 const     length = dot(way, way);
    u32           bits   = 0;
    for(u32 i = 0; i < 16; i++)
    {
        u32 index = 0;
        if((in.clear >> i) & 1)
            index = 3;
        else if(length && !((in.unused >> i) & 1))
        {
            i32 const along = dot(less(in.texels[i], from), way);
            if(in.clear)
                index = along * 4 < length ? 0 : along * 4 > length * 3 ? 1 : 2;
            else
                index = along * 6 < length ? 0 : along * 2 < length ? 2 : along * 6 < length * 5 ? 3 : 1;
        }
        bits = bits << 2 | index;
    }
    u8 const bytes[8] = {
        static_cast<u8>(c0 >> 8),    static_cast<u8>(c0),         static_cast<u8>(c1 >> 8),   static_cast<u8>(c1),
        static_cast<u8>(bits >> 24), static_cast<u8>(bits >> 16), static_cast<u8>(bits >> 8), static_cast<u8>(bits)};
    std::memcpy(out, bytes, sizeof(bytes));
}

/* A CMPR block's texels averaged by twos into a quarter of `out` */
void read_halved(u8 const* in, block_t& out, u32 quarter)
{
    u32 const              c0 = read_u16(in), c1 = read_u16(in + 2);
    texel_t const          a = from_565(c0), b = from_565(c1);
    std::array<texel_t, 4> colors{a, b, {}, {}};
    bool const             clears = c0 <= c1;
    if(clears)
        colors[2] = {(a.r + b.r) / 2, (a.g + b.g) / 2, (a.b + b.b) / 2};
    else
    {
        colors[2] = {(a.r * 5 + b.r * 3) / 8, (a.g * 5 + b.g * 3) / 8, (a.b * 5 + b.b * 3) / 8};
        colors[3] = {(a.r * 3 + b.r * 5) / 8, (a.g * 3 + b.g * 5) / 8, (a.b * 3 + b.b * 5) / 8};
    }
    for(u32 y = 0; y < 2; y++)
        for(u32 x = 0; x < 2; x++)
        {
            texel_t sum{};
            i32     solid = 0;
            for(u32 sy = 0; sy < 2; sy++)
                for(u32 sx = 0; sx < 2; sx++)
                {
                    u32 const index = in[4 + y * 2 + sy] >> (6 - (x * 2 + sx) * 2) & 3;
                    if(clears && index == 3)
                        continue;
                    sum = {sum.r + colors[index].r, sum.g + colors[index].g, sum.b + colors[index].b};
                    solid++;
                }
            u32 const at = (quarter / 2 * 2 + y) * 4 + quarter % 2 * 2 + x;
            if(solid < 2)
                out.clear |= 1u << at;
            else
                out.texels[at] = {sum.r / solid, sum.g / solid, sum.b / solid};
        }
}

} // namespace

void pack_lightmap(u8* texels, u32 w, u32 h)
{
    constexpr u32 tile = 32;
    u32 const     row  = w / 4 * tile;
    u8*           out  = texels;
    for(u32 y = 0; y < h / 4; y += 2)
        for(u32 x = 0; x < w / 4; x += 2)
        {
            /* All four are read before the first is written over */
            std::array<block_t, 4> blocks;
            for(u32 i = 0; i < 4; i++)
            {
                u8 const* from = texels + (y + i / 2) * row + (x + i % 2) * tile;
                for(u32 t = 0; t < 16; t++, from += 2)
                {
                    u32 const color     = read_u16(from);
                    blocks[i].texels[t] = from_565(color);
                    blocks[i].unused |= is_filler(color) << t;
                }
            }
            for(auto const& block : blocks)
            {
                write_block(block, out);
                out += 8;
            }
        }
}

void halve_cmpr(u8* texels, u32 w, u32 h)
{
    constexpr u32 tile = 32;
    u32 const     row  = w / 8 * tile;
    u8*           out  = texels;
    for(u32 y = 0; y < h / 8; y += 2)
        for(u32 x = 0; x < w / 8; x += 2)
        {
            /* A tile becomes a block, its blocks that one's quarters */
            std::array<block_t, 4> blocks{};
            for(u32 i = 0; i < 4; i++)
                for(u32 quarter = 0; quarter < 4; quarter++)
                    read_halved(
                        texels + (y + i / 2) * row + (x + i % 2) * tile + quarter * 8, blocks[i], quarter);
            for(auto const& block : blocks)
            {
                write_block(block, out);
                out += 8;
            }
        }
}

} // namespace gx
