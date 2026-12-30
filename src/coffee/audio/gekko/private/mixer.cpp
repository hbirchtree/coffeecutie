#include <gaf/api.h>

#include <platforms/gekko/paged_mmap.h>

#include <glm/glm.hpp>

#include <ogc/audio.h>
#include <ogc/cache.h>
#include <ogc/lwp.h>
#include <ogc/mutex.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace gaf {

using libc_types::i16;
using libc_types::u16;
namespace vmem = platform::file::gekko::vmem;

namespace detail {

constexpr u32 kOutputRate = 32000;
constexpr u32 kFrames     = 320; // 10 ms
constexpr u32 kBlockBytes = kFrames * 4;
constexpr u32 kBlocks     = 8;
constexpr u32 kVoices     = 16; // mixed at once; the rest play on unheard
constexpr i32 kHeadroom   = 96; // 8.8: game sounds tend to peak at full scale

constexpr u32 kAdpcmBlock   = 36; // a channel's, Xbox ADPCM
constexpr u32 kAdpcmSamples = 65;
constexpr u32 kPcmSamples   = 64; // PCM goes through in blocks too
constexpr u32 kMaxSamples   = kAdpcmSamples;

// Streamed buffers past this size get a voice's own read buffers, so they
// don't push shorter sounds out of the page cache
constexpr u32 kPrivateFrom = 32 * 1024;
constexpr u32 kRings       = 4;
constexpr u32 kRingParts   = 3; // as a piece ends in tiny chunks
constexpr u32 kPartBytes   = kAdpcmBlock * 2 * 336; // large, for the seeks
constexpr u32 kReadAhead   = 8192;
constexpr f32 kRingUrgent  = .5f; // seconds left before a ring jumps ahead

/* The published IMA ADPCM step. Blocks lead with a header per channel; the
 * channels' nibbles alternate by the 32-bit word, low nibble first */
void decode_adpcm(u8 const* block, u32 channels, u32 channel, i16* out)
{
    static constexpr i16 steps[89] = {
        7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
        19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
        50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
        130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
        337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
        876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
        2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
        5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static constexpr i32 adjust[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

    u8 const* header    = block + channel * 4;
    i32       predictor = static_cast<i16>(header[0] | (header[1] << 8));
    i32       index     = std::clamp<i32>(header[2], 0, 88);
    *out++              = static_cast<i16>(predictor);
    u8 const* words     = block + channels * 4;
    for(u32 word = 0; word < 8; word++)
    {
        u8 const* bytes = words + (word * channels + channel) * 4;
        for(u32 n = 0; n < 8; n++)
        {
            u32 const nibble = (bytes[n / 2] >> ((n & 1) * 4)) & 0xF;
            i32 const step   = steps[index];
            i32       diff   = step >> 3;
            if(nibble & 1)
                diff += step >> 2;
            if(nibble & 2)
                diff += step >> 1;
            if(nibble & 4)
                diff += step;
            predictor += nibble & 8 ? -diff : diff;
            predictor = std::clamp(predictor, -32768, 32767);
            index     = std::clamp(index + adjust[nibble & 7], 0, 88);
            *out++    = static_cast<i16>(predictor);
        }
    }
}

struct buffer_data
{
    format_t        format{};
    std::vector<u8> owned;
    vmem::mapping   map{}; // when it streams out of a mapping
    u32             at{0}, size{0};

    bool adpcm() const
    {
        return format.format == Format::ima_adpcm;
    }

    u32 channels() const
    {
        return std::clamp<u32>(format.channels, 1, 2);
    }

    u32 block_bytes() const
    {
        return adpcm() ? kAdpcmBlock * channels()
                       : kPcmSamples * 2 * channels();
    }

    u32 block_samples() const
    {
        return adpcm() ? kAdpcmSamples : kPcmSamples;
    }

    bool streamed() const
    {
        return map.base != nullptr;
    }

    u8 const* bytes() const
    {
        return streamed() ? map.base + at : owned.data();
    }
};

/* A voice's own read buffers, for a long streamed buffer */
struct ring_t
{
    struct part_t
    {
        std::shared_ptr<buffer_data> buffer;
        u32                          at{0}, len{0}, skip{0};
        bool                         asked{false}, ready{false};
        // Not only this thread polls
        volatile vmem::read_state_t  state{vmem::read_state_t::idle};
    };

    part_t       part[kRingParts];
    u32          reading{0}, used{0};
    u32          plan_at{0}; // where the next part starts
    source_data* owner{nullptr};

    u8 store[kRingParts][kPartBytes + 64] ATTRIBUTE_ALIGN(32);
};

struct source_data
{
    // Set through the API
    bool  alive{true};
    f32   gain{1.f}, pitch{1.f};
    f32   reference{1.f}, max_distance{std::numeric_limits<f32>::max()};
    f32   rolloff{1.5f}; // as oaf's sources start out
    bool  looping{false}, relative{false};
    Vecf3 position{0.f};
    source_t::spatialize_t spatialize{source_t::mono_only};
    bool                   direct{false};
    f32                    filter_gain{1.f}, filter_hf{1.f};

    std::vector<std::shared_ptr<buffer_data>> queue;
    u32                                       current{0}; // before it: played
    bool                                      playing{false};

    // Playback
    u32  cursor{0}; // bytes into the current buffer
    u32  pos{0};    // 16.16 into pcm
    bool started{false};
    bool fresh{false};   // queued anew since it last played
    bool waiting{false}; // for its next block to come off the disc
    bool heard{false};   // else it only keeps its place, nothing is read
    i16  pcm[2][kMaxSamples + 1]{};
    i32  lowpassed[2]{0, 0};
    i32  volume[2]{0, 0};
    i32  lowpass{256};
    u32  step{0};
    i32  ring{-1};
    u32  plan_index{0}; // in queue, where its ring reads next
};

class mixer
{
  public:
    mixer()
    {
        LWP_MutexInit(&m_lock, false);
        LWP_InitQueue(&m_wake);
        for(auto& r : m_rings)
            r = std::make_unique<ring_t>();
    }

    void start()
    {
        s_self = this;
        std::memset(m_blocks, 0, sizeof(m_blocks));
        std::memset(m_silence, 0, sizeof(m_silence));
        DCFlushRange(m_blocks, sizeof(m_blocks));
        DCFlushRange(m_silence, sizeof(m_silence));
        AUDIO_Init(nullptr);
        AUDIO_SetDSPSampleRate(AI_SAMPLERATE_32KHZ);
        AUDIO_RegisterDMACallback(&mixer::on_dma);
        AUDIO_InitDMA(reinterpret_cast<u32>(m_blocks[0]), kBlockBytes);
        AUDIO_StartDMA();
        LWP_CreateThread(
            &m_thread, &mixer::run, this, m_stack, sizeof(m_stack), 80);
    }

    struct lock_t
    {
        explicit lock_t(mixer& m)
            : m_mixer(m)
        {
            LWP_MutexLock(m_mixer.m_lock);
        }

        ~lock_t()
        {
            LWP_MutexUnlock(m_mixer.m_lock);
        }

        mixer& m_mixer;
    };

    void add(std::shared_ptr<source_data> const& source)
    {
        m_sources.push_back(source);
    }

    // Listener, guarded like the sources
    Vecf3 ear{0.f}, forward{0.f, 0.f, -1.f}, up{0.f, 1.f, 0.f};
    f32   listener_gain{1.f};
    bool  clamped{true};

  private:
    static inline mixer* s_self = nullptr;

    /* In the interrupt: hand over the next block, wake the thread */
    static void on_dma()
    {
        auto&     m    = *s_self;
        u32 const next = m.m_playing + 1;
        if(next == m.m_filled)
            AUDIO_InitDMA(reinterpret_cast<u32>(m.m_silence), kBlockBytes);
        else
        {
            m.m_playing = next;
            AUDIO_InitDMA(
                reinterpret_cast<u32>(m.m_blocks[next % kBlocks]), kBlockBytes);
        }
        LWP_ThreadSignal(m.m_wake);
    }

    static void* run(void* self)
    {
        auto& m = *static_cast<mixer*>(self);
        for(;;)
        {
            m.service();
            LWP_ThreadSleep(m.m_wake);
        }
        return nullptr;
    }

    /* Mix what the DMA has room for, then start a read if one's needed */
    void service()
    {
        vmem::poll();
        {
            lock_t _(*this);
            for(auto& r : m_rings)
                for(auto& p : r->part)
                    if(p.asked && p.state != vmem::read_state_t::reading)
                    {
                        p.asked = false;
                        p.ready = p.state == vmem::read_state_t::done;
                    }
        }
        read_t read;
        {
            lock_t _(*this);
            for(auto& r : m_rings)
                if(r->owner && (!r->owner->alive || !r->owner->playing))
                    release(*r);
            std::erase_if(m_sources, [](auto const& s) { return !s->alive; });
            while(m_filled - m_playing < kBlocks - 2)
            {
                i16* block = m_blocks[m_filled % kBlocks];
                mix(block);
                DCFlushRange(block, kBlockBytes);
                m_filled = m_filled + 1;
            }
            read = choose_read();
        }
        // Outside the lock: an SD card is read there and then
        if(read.into)
        {
            if(!vmem::read(
                   read.map, read.at, read.len, read.into, *read.skip,
                   read.state))
            {
                lock_t _(*this);
                for(auto& r : m_rings)
                    for(u32 i = 0; i < kRingParts; i++)
                        if(r->store[i] == read.into)
                            r->part[i].asked = false;
            }
        } else if(read.map.base)
            vmem::request(read.map, read.at);
    }

    /* Volume and filter from where a source is, as OpenAL's inverse
     * distance model */
    void place(source_data& s, buffer_data const& buf)
    {
        f32        gain = s.gain * s.filter_gain * listener_gain;
        f32        pan  = 0.f;
        bool const spatial =
            !s.direct && s.spatialize != source_t::never &&
            !(s.spatialize == source_t::mono_only && buf.channels() > 1);
        if(spatial)
        {
            Vecf3 const right    = glm::normalize(glm::cross(forward, up));
            Vecf3 const at       = s.relative ? ear + right * s.position.x +
                                              up * s.position.y -
                                              forward * s.position.z
                                              : s.position;
            Vecf3 const to       = at - ear;
            f32 const   distance = glm::length(to);
            f32         d        = std::max(distance, s.reference);
            if(clamped)
                d = std::min(d, s.max_distance);
            gain *=
                s.reference /
                std::max(s.reference + s.rolloff * (d - s.reference), 1e-6f);
            if(distance > 1e-3f && buf.channels() == 1)
                pan = std::clamp(glm::dot(to / distance, right), -1.f, 1.f);
        }
        s.volume[0] =
            static_cast<i32>(gain * (1.f - std::max(pan, 0.f) * .7f) * 256.f);
        s.volume[1] =
            static_cast<i32>(gain * (1.f + std::min(pan, 0.f) * .7f) * 256.f);
        s.lowpass =
            static_cast<i32>(std::clamp(s.filter_hf, .02f, 1.f) * 256.f);
    }

    enum class block_t
    {
        decoded,
        waiting,
        over,
    };

    buffer_data* current(source_data& s)
    {
        return s.current < s.queue.size() ? s.queue[s.current].get() : nullptr;
    }

    /* On to the next buffer; false when the queue has played */
    bool next_buffer(source_data& s)
    {
        s.current++;
        s.cursor = 0;
        // Its ring was still at the last one: that place means nothing here
        if(s.ring >= 0 && s.plan_index < s.current)
        {
            s.plan_index              = s.current;
            m_rings[s.ring]->plan_at = 0;
        }
        if(s.current < s.queue.size())
            return true;
        if(s.looping && !s.queue.empty())
        {
            s.current = 0;
            return true;
        }
        return false;
    }

    /* A long buffer takes a ring, kept on through what is queued after it */
    bool uses_ring(source_data const& s, buffer_data const& buf) const
    {
        return buf.streamed() && (s.ring >= 0 || buf.size >= kPrivateFrom);
    }

    /* The next block into pcm, or just skipped for a voice nobody hears */
    block_t next_block(source_data& s)
    {
        buffer_data* buf = current(s);
        while(buf && s.cursor + buf->block_bytes() > buf->size)
        {
            if(!next_buffer(s))
                return block_t::over;
            buf = current(s);
        }
        if(!buf)
            return block_t::over;

        u32 const block = buf->block_bytes();
        u8 const* at    = nullptr;
        if(std::exchange(s.fresh, false) && s.ring >= 0)
            release(*m_rings[s.ring]); // planned for what played before
        if(!s.heard)
        {
            if(s.ring >= 0)
                release(*m_rings[s.ring]);
            s.waiting = false;
            s.cursor += block;
            return block_t::decoded;
        }
        if(uses_ring(s, *buf))
        {
            if(s.ring < 0)
                claim_ring(s);
            if(s.ring >= 0)
                at = ring_block(*m_rings[s.ring], *buf, s.cursor, block);
            else if(!vmem::first_missing(buf->map, buf->at + s.cursor, block))
                at = buf->bytes() + s.cursor;
        } else
        {
            if(!buf->streamed() ||
               !vmem::first_missing(buf->map, buf->at + s.cursor, block))
                at = buf->bytes() + s.cursor;
        }
        s.waiting = !at;
        if(!at)
            return block_t::waiting;
        for(u32 c = 0; c < buf->channels(); c++)
        {
            u32 const n = buf->block_samples();
            s.pcm[c][0] = s.pcm[c][n];
            if(buf->adpcm())
                decode_adpcm(at, buf->channels(), c, &s.pcm[c][1]);
            else
            {
                auto const* samples = reinterpret_cast<i16 const*>(at);
                for(u32 i = 0; i < n; i++)
                    s.pcm[c][1 + i] = samples[i * buf->channels() + c];
            }
        }
        s.cursor += block;
        return block_t::decoded;
    }

    void mix(i16* out)
    {
        static std::vector<source_data*> playing;
        playing.clear();
        for(auto& s : m_sources)
            if(s->playing)
                if(auto* buf = current(*s))
                {
                    place(*s, *buf);
                    playing.push_back(s.get());
                }
        // The loudest are heard; the others carry on unheard
        std::sort(playing.begin(), playing.end(), [](auto* a, auto* b) {
            return a->volume[0] + a->volume[1] > b->volume[0] + b->volume[1];
        });

        std::memset(m_mix, 0, sizeof(m_mix));
        for(size_t i = 0; i < playing.size(); i++)
        {
            auto& s = *playing[i];
            s.heard = i < kVoices && s.volume[0] + s.volume[1] > 0;
            mix_source(s);
        }
        for(u32 i = 0; i < kFrames * 2; i++)
            out[i] = static_cast<i16>(
                std::clamp((m_mix[i] * kHeadroom) >> 8, -32768, 32767));
    }

    void mix_source(source_data& s)
    {
        for(u32 f = 0; f < kFrames; f++)
        {
            buffer_data* buf = current(s);
            if(!buf)
            {
                s.playing = false;
                return;
            }
            u32 const n = buf->block_samples();
            if(!s.started || s.pos >= n << 16)
            {
                auto const got = next_block(s);
                if(got == block_t::over)
                {
                    s.playing = false;
                    return;
                }
                if(got == block_t::waiting)
                    return;
                buf       = current(s);
                s.pos     = s.started ? s.pos - (n << 16) : 0;
                s.started = true;
                s.step    = static_cast<u32>(
                    buf->format.frequency * s.pitch / kOutputRate * 65536.f);
            }
            if(s.heard)
            {
                u32 const i    = s.pos >> 16;
                i32 const frac = static_cast<i32>((s.pos & 0xFFFF) >> 1);
                auto      at   = [&](u32 c) {
                    i32 const a = s.pcm[c][i], b = s.pcm[c][i + 1];
                    i32 const sample = a + (((b - a) * frac) >> 15);
                    s.lowpassed[c] +=
                        ((sample - s.lowpassed[c]) * s.lowpass) >> 8;
                    return s.lowpassed[c];
                };
                i32 const left  = at(0);
                i32 const right = buf->channels() > 1 ? at(1) : left;
                // The DMA takes right before left
                m_mix[f * 2 + 1] += (left * s.volume[0]) >> 8;
                m_mix[f * 2] += (right * s.volume[1]) >> 8;
            }
            s.pos += s.step;
        }
    }

    /* ---- Long streamed buffers: a voice's own read buffers ---- */

    void claim_ring(source_data& s)
    {
        for(u32 i = 0; i < kRings; i++)
        {
            auto& r    = *m_rings[i];
            bool  busy = r.owner != nullptr;
            for(auto const& p : r.part)
                busy = busy || p.asked;
            if(busy)
                continue;
            for(auto& p : r.part)
                p = {};
            r.reading    = 0;
            r.used       = 0;
            r.owner      = &s;
            r.plan_at    = s.cursor;
            s.plan_index = s.current;
            s.ring       = static_cast<i32>(i);
            return;
        }
    }

    void release(ring_t& r)
    {
        if(r.owner)
            r.owner->ring = -1;
        r.owner = nullptr;
        for(auto& p : r.part)
            if(!p.asked)
                p = {};
    }

    /* The block at cursor, from the part being read; a spent part goes back
     * to be refilled */
    u8 const* ring_block(
        ring_t& r, buffer_data const& buf, u32 cursor, u32 block)
    {
        auto* p = &r.part[r.reading];
        if(p->ready && r.used + block > p->len)
        {
            *p        = {};
            r.reading = (r.reading + 1) % kRingParts;
            r.used    = 0;
            p         = &r.part[r.reading];
        }
        if(!p->ready || p->buffer.get() != &buf || p->at + r.used != cursor)
            return nullptr;
        u8 const* at = r.store[r.reading] + p->skip + r.used;
        r.used += block;
        return at;
    }

    /* The next stretch to read: on through the buffer, then the queue */
    bool plan(ring_t& r, ring_t::part_t& p)
    {
        auto& s = *r.owner;
        for(u32 guard = 0; guard < 4; guard++)
        {
            if(s.plan_index >= s.queue.size())
            {
                // Waits at the end for more to be queued
                if(!s.looping || s.queue.empty())
                    return false;
                s.plan_index = 0;
            }
            auto const& buf = s.queue[s.plan_index];
            if(!buf->streamed())
                return false;
            u32 const block = buf->block_bytes();
            if(r.plan_at + block <= buf->size)
            {
                u32 const len = std::min(
                    kPartBytes, (buf->size - r.plan_at) / block * block);
                p.buffer = buf;
                p.at     = r.plan_at;
                p.len    = len;
                r.plan_at += len;
                return true;
            }
            s.plan_index++;
            r.plan_at = 0;
        }
        return false;
    }

    f32 ring_left(ring_t const& r) const
    {
        f32 seconds = 0.f;
        for(u32 n = 0; n < kRingParts; n++)
        {
            auto const& p = r.part[(r.reading + n) % kRingParts];
            if(!p.ready)
                break;
            auto const& buf = *p.buffer;
            seconds += static_cast<f32>(
                           (p.len - (n ? 0 : r.used)) / buf.block_bytes() *
                           buf.block_samples()) /
                       static_cast<f32>(std::max<u32>(buf.format.frequency, 1));
        }
        return seconds;
    }

    struct read_t
    {
        vmem::mapping map{};
        u32           at{0}, len{0};
        u8*           into{nullptr}; // a ring part, else the page cache
        u32*          skip{nullptr};
        volatile vmem::read_state_t* state{nullptr};
    };

    std::optional<read_t> ring_read(ring_t& r)
    {
        for(u32 n = 0; n < kRingParts; n++)
        {
            u32 const i = (r.reading + n) % kRingParts;
            auto&     p = r.part[i];
            if(p.ready || p.asked)
                continue;
            if(!p.buffer && !plan(r, p))
                return std::nullopt;
            p.asked = true;
            return read_t{
                p.buffer->map, p.buffer->at + p.at, p.len, r.store[i],
                &p.skip, &p.state};
        }
        return std::nullopt;
    }

    /* The first page a source needs within `span` bytes not yet in */
    std::optional<read_t> page_read(source_data& s, u32 span)
    {
        u32 index = s.current, cursor = s.cursor;
        for(u32 guard = 0; guard < 2 && index < s.queue.size(); guard++)
        {
            auto const& buf = *s.queue[index];
            if(!buf.streamed())
                return std::nullopt;
            u32 const here =
                std::min(buf.size - std::min(cursor, buf.size), span);
            if(auto gap = vmem::first_missing(buf.map, buf.at + cursor, here))
                return read_t{buf.map, *gap};
            if(here >= span)
                return std::nullopt;
            span -= here;
            index++;
            cursor = 0;
        }
        return std::nullopt;
    }

    /* One read at a time: voices run dry first, then long buffers about to,
     * then reading ahead, then long buffers with time to spare */
    read_t choose_read()
    {
        if(vmem::reading())
            return {};
        for(auto& s : m_sources)
            if(s->playing && s->heard && s->waiting && s->ring < 0)
                if(auto r = page_read(*s, kAdpcmBlock * 2))
                    return *r;
        for(auto& r : m_rings)
            if(r->owner && ring_left(*r) < kRingUrgent)
                if(auto read = ring_read(*r))
                    return *read;
        if(vmem::drive_wanted())
            return {};
        for(auto& s : m_sources)
            if(s->playing && s->heard && s->ring < 0)
                if(auto r = page_read(*s, kReadAhead))
                    return *r;
        for(auto& r : m_rings)
            if(r->owner)
                if(auto read = ring_read(*r))
                    return *read;
        return {};
    }

    std::vector<std::shared_ptr<source_data>>   m_sources;
    std::array<std::unique_ptr<ring_t>, kRings> m_rings;

    i32 m_mix[kFrames * 2];
    i16 m_blocks[kBlocks][kFrames * 2] ATTRIBUTE_ALIGN(32);
    i16 m_silence[kFrames * 2] ATTRIBUTE_ALIGN(32);

    u32 volatile m_playing{0};
    u32 volatile m_filled{1};

    mutex_t m_lock{};
    lwpq_t  m_wake{};
    lwp_t   m_thread{};
    u8      m_stack[32 * 1024] ATTRIBUTE_ALIGN(8);
};

} // namespace detail

/* ---- buffer_t ---- */

buffer_t::buffer_t(detail::mixer& mixer)
    : m_data(std::make_shared<detail::buffer_data>())
    , m_mixer(mixer)
{
}

void buffer_t::upload_bytes(gsl::span<u8 const> data, format_t const& fmt)
{
    detail::buffer_data next;
    next.format = fmt;
    if(fmt.format == Format::f32)
    {
        // Converted, so a copy anyway
        auto const*  in = reinterpret_cast<f32 const*>(data.data());
        size_t const n  = data.size() / sizeof(f32);
        next.owned.resize(n * 2);
        auto* out = reinterpret_cast<i16*>(next.owned.data());
        for(size_t i = 0; i < n; i++)
            out[i] = static_cast<i16>(std::clamp(in[i], -1.f, 1.f) * 32767.f);
        next.format.format = Format::pcm;
        next.format.bits   = 16;
        next.size          = static_cast<u32>(next.owned.size());
    } else if(auto in = vmem::mapping_of(data.data()))
    {
        // Out of a mapped file: streamed as it plays
        next.map  = in->first;
        next.at   = in->second;
        next.size = static_cast<u32>(data.size());
    } else
    {
        next.owned.assign(data.begin(), data.end());
        next.size = static_cast<u32>(next.owned.size());
    }
    detail::mixer::lock_t _(m_mixer);
    *m_data = std::move(next);
}

/* ---- source_t ---- */

source_t::source_t(detail::mixer& mixer)
    : m_data(std::make_shared<detail::source_data>())
    , m_mixer(mixer)
{
    detail::mixer::lock_t _(m_mixer);
    m_mixer.add(m_data);
}

source_t::~source_t()
{
    detail::mixer::lock_t _(m_mixer);
    m_data->alive   = false;
    m_data->playing = false;
}

void source_t::set(source_property prop, f32 value)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    switch(prop)
    {
    case source_property::gain:
        s.gain = value;
        break;
    case source_property::pitch:
        s.pitch = std::max(value, .01f);
        break;
    case source_property::max_distance:
        s.max_distance = value;
        break;
    case source_property::rolloff_factor:
        s.rolloff = value;
        break;
    case source_property::reference_distance:
        s.reference = std::max(value, 1e-3f);
        break;
    case source_property::looping:
        s.looping = value != 0.f;
        break;
    case source_property::relative:
        s.relative = value != 0.f;
        break;
    case source_property::spatialized:
        s.spatialize = value == 0.f   ? source_t::never
                       : value == 1.f ? source_t::always
                                      : source_t::mono_only;
        break;
    default:
        break;
    }
}

void source_t::set(source_property prop, Vecf3 const& value)
{
    detail::mixer::lock_t _(m_mixer);
    if(prop == source_property::position)
        m_data->position = value;
}

void source_t::queue(buffer_t const& buf)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    s.queue.push_back(buf.m_data);
    if(s.playing)
        return;
    // Played through or new: on from the buffer just queued
    s.current = static_cast<u32>(s.queue.size() - 1);
    s.cursor  = 0;
    s.started = false;
    s.fresh   = true;
    s.playing = true;
}

void source_t::unqueue(buffer_t const& buf)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    // Only what has played, from the front, as OpenAL allows
    if(s.current == 0 || s.queue.empty() || s.queue.front() != buf.m_data)
        return;
    s.queue.erase(s.queue.begin());
    s.current--;
    if(s.plan_index > 0)
        s.plan_index--;
}

void source_t::unqueue_processed(u32 count)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    // One that has played through has played them all
    u32 const played = s.playing ? s.current : static_cast<u32>(s.queue.size());
    count            = std::min(count, played);
    s.queue.erase(s.queue.begin(), s.queue.begin() + count);
    s.current -= std::min(s.current, count);
    s.plan_index -= std::min(s.plan_index, count);
}

std::pair<u32, u32> source_t::buffer_queue()
{
    detail::mixer::lock_t _(m_mixer);
    auto const&           s      = *m_data;
    u32 const             queued = static_cast<u32>(s.queue.size());
    return {queued, s.playing ? s.current : queued};
}

void source_t::spatialize_as(spatialize_t v)
{
    detail::mixer::lock_t _(m_mixer);
    m_data->spatialize = v;
}

void source_t::set_direct_channels(bool direct)
{
    detail::mixer::lock_t _(m_mixer);
    m_data->direct = direct;
}

void source_t::set_direct_filter(filter_t const* filter)
{
    detail::mixer::lock_t _(m_mixer);
    m_data->filter_gain = filter ? filter->m_gain : 1.f;
    m_data->filter_hf   = filter ? filter->m_gain_hf : 1.f;
}

/* ---- listener_t ---- */

void listener_t::set(source_property prop, Vecf3 const& value)
{
    detail::mixer::lock_t _(m_mixer);
    if(prop == source_property::position)
        m_mixer.ear = value;
    else if(prop == source_property::gain)
        m_mixer.listener_gain = value.x;
}

void listener_t::set_orientation(Vecf3 const& forward, Vecf3 const& up)
{
    detail::mixer::lock_t _(m_mixer);
    m_mixer.forward = glm::normalize(forward);
    m_mixer.up      = glm::normalize(up);
}

/* ---- api ---- */

api::api()
    : m_mixer(std::make_unique<detail::mixer>())
    , m_listener(*m_mixer)
{
}

api::~api() = default;

std::optional<std::string> api::load(DeviceHandle&&)
{
    m_mixer->start();
    return std::nullopt;
}

void api::set_distance_model(distance_model_t, bool clamped)
{
    detail::mixer::lock_t _(*m_mixer);
    m_mixer->clamped = clamped;
}

} // namespace gaf
