#pragma once

/* Sounds as the DSP plays them, written by MapBigEndian in the place of the
 * Xbox ADPCM they were made from: a row of pieces, each playable on its own
 * once it is in ARAM. A stereo piece has its left half, then its right.
 * Big-endian. */

#include <peripherals/libc/types.h>

#include <algorithm>
#include <array>
#include <optional>

namespace gaf::dsp {

using namespace libc_types;

constexpr u32 piece_bytes   = 24 * 1024;
constexpr u32 frame_bytes   = 8;
constexpr u32 frame_samples = 14;

/* Before each channel's frames in a piece */
struct piece_header_t
{
    std::array<i16, 16> coefficients;
    std::array<i16, 2>  history; // the last sample before it, the one before
    u16                 rate;
    u16                 samples;
};
static_assert(sizeof(piece_header_t) == 40);

struct piece_t
{
    u32 at;      // of the piece in the sound
    u32 bytes;   // of the piece
    u32 channel; // bytes from one channel to the next
    u32 frames;  // room for these a channel
};

/* The piece at `at` in a sound of `size` bytes; none past the last */
constexpr std::optional<piece_t> piece_at(u32 size, u32 channels, u32 at)
{
    if(at >= size)
        return std::nullopt;
    // The last two alike: a very short one would be over before the next is in
    u32 const left    = size - at;
    u32 const bytes   = left <= piece_bytes       ? left
                        : left < piece_bytes * 2 ? (left / 2 + 31) / 32 * 32
                                                 : piece_bytes;
    u32 const channel = bytes / channels / frame_bytes * frame_bytes;
    if(channel < sizeof(piece_header_t) + frame_bytes)
        return std::nullopt;
    return piece_t{
        at, bytes, channel,
        (channel - static_cast<u32>(sizeof(piece_header_t))) / frame_bytes};
}

/* Samples a channel that fit in a sound of `size` bytes */
constexpr u32 capacity(u32 size, u32 channels)
{
    u32 samples = 0;
    for(u32 at = 0; auto p = piece_at(size, channels, at); at += p->bytes)
        samples += p->frames * frame_samples;
    return samples;
}

} // namespace gaf::dsp
