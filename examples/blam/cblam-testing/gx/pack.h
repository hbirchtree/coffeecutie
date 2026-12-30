#pragma once

#include <peripherals/libc/types.h>

namespace gx {

using libc_types::u32;
using libc_types::u8;

/* Both work in place, on texels as GX stores them, sides in whole 8x8 tiles;
 * what they leave is CMPR, at 4 bits a texel */

/* A lightmap in RGB565, to the same size at a quarter of the bytes */
void pack_lightmap(u8* texels, u32 w, u32 h);

/* CMPR at half the size, for images with no smaller level stored */
void halve_cmpr(u8* texels, u32 w, u32 h);

} // namespace gx
