#pragma once

#include <peripherals/libc/types.h>

#include <gsl/span>

#include <vector>

/* Xbox ADPCM to what the GameCube's DSP decodes, in the same place. That takes
 * a little more room at the same rate, so the rate comes down to fit. */
namespace dsp_sounds {

using namespace libc_types;

/* Chunks that play one after the other, without a seam */
struct piece_t
{
    struct chunk_t
    {
        u32 at, size; // in the map
    };

    std::vector<chunk_t> chunks;
    u32                  rate{22050}, channels{1};
};

struct report_t
{
    u32 pieces{0};
    u32 lowest_rate{0};
    f64 worst_db{0.}, mean_db{0.}; // the encoder's noise, by piece
};

report_t transcode(gsl::span<u8 const> in, gsl::span<u8> out, std::vector<piece_t> const& pieces);

} // namespace dsp_sounds
