#include "dsp_sounds.h"

#include <gaf/dsp_sound.h>

#include <dspadpcm.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>
#include <thread>

namespace dsp_sounds {

namespace {

constexpr u32 xbox_block   = 36; // a channel's
constexpr u32 xbox_samples = 65;
constexpr u32 highest_rate = 32000; // what the DSP mixes at

using pcm_t = std::vector<i16>;

i16 clip(f64 v)
{
    return static_cast<i16>(std::clamp<long>(std::lround(v), -32768, 32767));
}

void decode_xbox(gsl::span<u8 const> in, u32 channels, u32 channel, pcm_t& out)
{
    static constexpr i16 steps[89] = {
        7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
        31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
        130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
        544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
        2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
        9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static constexpr i32 adjust[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

    size_t const block = xbox_block * channels;
    for(size_t at = 0; at + block <= in.size(); at += block)
    {
        u8 const* const head      = &in[at + channel * 4];
        i32             predictor = static_cast<i16>(head[0] | head[1] << 8);
        i32             index     = std::min<i32>(head[2], 88);
        out.push_back(static_cast<i16>(predictor));
        for(u32 word = 0; word < 8; word++)
        {
            u8 const* const data = &in[at + (channels * (1 + word) + channel) * 4];
            for(u32 i = 0; i < 8; i++)
            {
                u32 const code = (data[i / 2] >> (i & 1 ? 4 : 0)) & 0xF;
                i32 const step = steps[index];
                i32       diff = step >> 3;
                diff += code & 1 ? step >> 2 : 0;
                diff += code & 2 ? step >> 1 : 0;
                diff += code & 4 ? step : 0;
                predictor = std::clamp(code & 8 ? predictor - diff : predictor + diff, -32768, 32767);
                index     = std::clamp(index + adjust[code & 7], 0, 88);
                out.push_back(static_cast<i16>(predictor));
            }
        }
    }
}

/* Windowed sinc; past its ends the sound holds still */
pcm_t resample(pcm_t const& in, u32 from, u32 to, size_t count)
{
    constexpr i64 taps = 24;

    pcm_t     out(count);
    f64 const cut = std::min(1., static_cast<f64>(to) / from);
    for(size_t i = 0; i < count; i++)
    {
        f64 const at = static_cast<f64>(i) * from / to;
        i64 const n  = static_cast<i64>(at);
        f64       sum = 0., weight = 0.;
        for(i64 k = n - taps + 1; k <= n + taps; k++)
        {
            f64 const x = at - static_cast<f64>(k), a = std::numbers::pi * x * cut;
            f64 const w =
                (std::abs(a) < 1e-9 ? 1. : std::sin(a) / a) * (.5 + .5 * std::cos(std::numbers::pi * x / (taps + .5)));
            weight += w;
            sum += w * in[static_cast<size_t>(std::clamp<i64>(k, 0, static_cast<i64>(in.size()) - 1))];
        }
        out[i] = clip(sum / weight);
    }
    return out;
}

struct error_t
{
    f64 signal{0.}, noise{0.};
};

/* Every sample of `pcm` into the pieces of `out` */
error_t encode(gsl::span<i16 const> pcm, gsl::span<u8> out, u32 channels, u32 channel, u32 rate, i16 (&history)[2])
{
    using namespace gaf::dsp;

    error_t error;
    size_t  done = 0;
    u32 const size = static_cast<u32>(out.size());
    for(u32 at = 0; auto piece = piece_at(size, channels, at); at += piece->bytes)
    {
        size_t const count = std::min<size_t>(piece->frames * frame_samples, pcm.size() - done);
        auto const   part  = pcm.subspan(done, count);
        u8*          to    = &out[at + channel * piece->channel];

        i16 coefficients[8][2] = {};
        if(!part.empty())
        {
            // It reads whole frames
            pcm_t padded(part.begin(), part.end());
            padded.resize((count + frame_samples - 1) / frame_samples * frame_samples);
            DSPCorrelateCoefs(padded.data(), static_cast<int>(padded.size()), coefficients[0]);
        }

        piece_header_t header{
            .history = {std::byteswap(history[1]), std::byteswap(history[0])},
            .rate    = std::byteswap(static_cast<u16>(rate)),
            .samples = std::byteswap(static_cast<u16>(count)),
        };
        for(u32 i = 0; i < 16; i++)
            header.coefficients[i] = std::byteswap(coefficients[i / 2][i % 2]);
        std::memset(to, 0, piece->channel);
        std::memcpy(to, &header, sizeof(header));
        to += sizeof(header);

        for(size_t i = 0; i < count; i += frame_samples, to += frame_bytes)
        {
            i16          frame[2 + frame_samples] = {history[0], history[1]};
            size_t const n                        = std::min<size_t>(frame_samples, count - i);
            std::copy_n(&part[i], n, &frame[2]);
            DSPEncodeFrame(frame, frame_samples, to, coefficients);
            for(size_t s = 0; s < n; s++)
            {
                f64 const x = part[i + s], d = x - frame[2 + s];
                error.signal += x * x;
                error.noise += d * d;
            }
            // Where the next begins, a short last frame included
            history[0] = frame[n];
            history[1] = frame[n + 1];
        }
        done += count;
    }
    return error;
}

struct result_t
{
    u32 rate;
    f64 db;
};

result_t transcode_piece(gsl::span<u8 const> in, gsl::span<u8> out, piece_t const& piece)
{
    std::vector<size_t> starts{0};
    u32                 rate = std::min(piece.rate, highest_rate);
    for(auto const& chunk : piece.chunks)
    {
        size_t const samples = chunk.size / (xbox_block * piece.channels) * xbox_samples;
        starts.push_back(starts.back() + samples);
        // One less, for where a seam rounds to
        u32 const room = std::max(gaf::dsp::capacity(chunk.size, piece.channels), 2u) - 1;
        rate           = std::min(rate, static_cast<u32>(static_cast<u64>(room) * piece.rate / std::max<size_t>(samples, 1)));
    }

    auto const seam = [&](size_t i) { return static_cast<size_t>(static_cast<u64>(starts[i]) * rate / piece.rate); };

    error_t error;
    for(u32 channel = 0; channel < piece.channels; channel++)
    {
        pcm_t source;
        for(auto const& chunk : piece.chunks)
            decode_xbox(in.subspan(chunk.at, chunk.size), piece.channels, channel, source);
        pcm_t const pcm = resample(source, piece.rate, rate, seam(piece.chunks.size()));

        i16 history[2] = {};
        for(size_t i = 0; i < piece.chunks.size(); i++)
        {
            auto const& chunk = piece.chunks[i];
            auto const  part  = encode(
                gsl::span(pcm).subspan(seam(i), seam(i + 1) - seam(i)), out.subspan(chunk.at, chunk.size), piece.channels,
                channel, rate, history);
            error.signal += part.signal;
            error.noise += part.noise;
        }
    }
    return {rate, 10. * std::log10(std::max(error.signal, 1.) / std::max(error.noise, 1.))};
}

} // namespace

report_t transcode(gsl::span<u8 const> in, gsl::span<u8> out, std::vector<piece_t> const& pieces)
{
    report_t   report{.lowest_rate = highest_rate, .worst_db = 1000.};
    std::mutex lock;
    std::atomic<size_t> next{0};

    std::vector<std::jthread> workers;
    for(u32 i = 0; i < std::max(1u, std::thread::hardware_concurrency() / 2); i++)
        workers.emplace_back([&] {
            for(size_t at; (at = next++) < pieces.size();)
            {
                auto const       result = transcode_piece(in, out, pieces[at]);
                std::scoped_lock _(lock);
                report.pieces++;
                report.lowest_rate = std::min(report.lowest_rate, result.rate);
                report.worst_db    = std::min(report.worst_db, result.db);
                report.mean_db += result.db;
            }
        });
    workers.clear();
    report.mean_db /= std::max(report.pieces, 1u);
    return report;
}

} // namespace dsp_sounds
