#include <gaf/api.h>
#include <gaf/dsp_sound.h>

#include <platforms/gekko/paged_mmap.h>

#include <ansndlib.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace gaf {

namespace vmem = platform::file::gekko::vmem;

namespace detail {

constexpr u32 kVoices   = 24; // of the DSP's 32, for time to low-pass and page
constexpr u32 kSlots    = 64;  // in ARAM, a piece of a sound each
constexpr u32 kLentMax  = 208; // more of them, where a map leaves room
constexpr u32 kAhead    = 2;  // pieces to have ready past the one that plays
constexpr u32 kPieces   = 8;  // a voice's list of them
constexpr f32 kHeadroom = .375f; // game sounds tend to peak at full scale
constexpr f32 kUrgent   = .5f; // seconds left before reads go ahead of the game's

struct buffer_data
{
    format_t        format{};
    std::vector<u8> owned;
    vmem::mapping   map{}; // when it streams out of a mapping
    u32             at{0}, size{0};
    u32             id{0};

    u32 channels() const
    {
        return std::clamp<u32>(format.channels, 1, 2);
    }

    /* Of the Xbox ADPCM whose place it has: 65 samples in 36 bytes */
    f32 seconds() const
    {
        return static_cast<f32>(size / (36 * channels()) * 65) /
               static_cast<f32>(std::max<u32>(format.frequency, 1));
    }
};

/* A piece of a sound in ARAM */
struct slot_t
{
    u32                                index{0};
    u32                                buffer{0}, at{0}; // which, 0 is none
    u32                                used{0};
    u32                                pins{0};
    bool                               ready{false};
    std::array<dsp::piece_header_t, 2> header;
    std::array<u8, 2>                  scale; // of each channel's first frame
    u32                                channel{0};
};

/* A sound on one of the DSP's voices, or two for stereo */
struct voice_t
{
    struct piece_t
    {
        u32 slot, index;    // of the buffer in the source's queue
        f32 before, length; // seconds, of the buffer up to it, and its own
        u32 frame;          // to start from
    };

    source_data*                 owner{nullptr};
    u32                          channels{0};
    std::array<s32, 2>           id{-1, -1};
    std::array<piece_t, kPieces> pieces;
    // Ever growing; the interrupt moves `given`, once a channel
    u32 volatile                 pushed{0}, given[2]{0, 0};
    u32                          playing{0}, unpinned{0};
    bool                         started{false};
    u8 volatile                  over{0}; // a bit a channel
    f32                          time{0.f}; // into the piece that plays
    f32                          pitch{0.f};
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
    f32      time{0.f};             // into the current buffer
    u32      next{0}, next_at{0};   // the piece to get after those the voice has
    f32      next_time{0.f};        // seconds into its buffer
    f32      skip{0.f};             // into that piece
    voice_t* voice{nullptr};
    f32      volume[2]{0.f, 0.f};
    f32      lowpass{0.f};

    void seek(u32 index, f32 to)
    {
        current   = index;
        time      = to;
        next      = index;
        next_at   = 0;
        next_time = 0.f;
        skip      = to;
    }
};

class mixer
{
  public:
    mixer()
    {
        LWP_MutexInit(&m_lock, false);
        LWP_InitQueue(&m_wake);
    }

    void start()
    {
        m_aram = vmem::aram_take(kSlots * dsp::piece_bytes);
        if(!m_aram ||
           ansnd_initialize_samplerate(ANSND_OUTPUT_SAMPLERATE_32KHZ) != ANSND_ERROR_OK)
            return;
        s_self = this;
        for(u32 i = 0; i < kSlots; i++)
            m_slots[i].index = i;
        for(auto& id : m_ids)
            id = ansnd_allocate_voice();
        m_free_ids = kVoices;
        ansnd_register_audio_callback(
            [](void*, u32, void* self) {
                LWP_ThreadSignal(static_cast<mixer*>(self)->m_wake);
            },
            this);
        m_last = gettime();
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

    /* The first `count` of a source's queue, all played */
    void forget(source_data& s, u32 count)
    {
        s.queue.erase(s.queue.begin(), s.queue.begin() + count);
        s.current -= std::min(s.current, count);
        s.next -= std::min(s.next, count);
        if(auto* v = s.voice)
            for(u32 i = v->playing; i < v->pushed; i++)
            {
                auto& p = v->pieces[i % kPieces];
                p.index -= std::min(p.index, count);
            }
    }

    void lend_aram(u32 bytes)
    {
        u32 const count = std::min(bytes / dsp::piece_bytes, kLentMax);
        if(!m_aram)
            return;
        for(;; LWP_YieldThread())
        {
            lock_t _(*this);
            // Nothing may play from it, or be on its way there
            if(m_loading && m_loading->index >= kSlots)
            {
                vmem::poll();
                if(m_state == vmem::read_state_t::reading)
                    continue;
                empty(*std::exchange(m_loading, nullptr));
            }
            for(auto& s : m_sources)
                if(s->voice)
                {
                    release(*s->voice);
                    s->seek(s->current, s->time);
                }
            if(!m_lent.empty())
                vmem::aram_give_back(m_lent_aram, m_lent.size() * dsp::piece_bytes);
            m_lent.clear();
            m_lent.shrink_to_fit();
            if(count == 0 || !(m_lent_aram = vmem::aram_take(count * dsp::piece_bytes)))
                return;
            m_lent.resize(count);
            for(u32 i = 0; i < count; i++)
                m_lent[i].index = kSlots + i;
            return;
        }
    }

    // Listener, guarded like the sources
    Vecf3 ear{0.f}, forward{0.f, 0.f, -1.f}, up{0.f, 1.f, 0.f};
    f32   listener_gain{1.f};
    bool  clamped{true};

  private:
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

    /* A sound that lacks a piece, and how long until that is heard */
    struct want_t
    {
        source_data* source{nullptr};
        f32          left{std::numeric_limits<f32>::max()};
    };

    void service()
    {
        vmem::poll();
        std::shared_ptr<buffer_data> read;
        u32                          at = 0, size = 0;
        {
            lock_t _(*this);
            finish_load();

            u64 const now = gettime();
            f32 const dt  = static_cast<f32>(ticks_to_microsecs(now - m_last)) * 1e-6f;
            m_last        = now;

            for(auto& s : m_sources)
                if(s->voice && (!s->alive || !s->playing))
                    release(*s->voice);
            std::erase_if(m_sources, [](auto const& s) { return !s->alive; });

            want_t const want = play(dt);
            if(want.source && !m_loading &&
               !(want.left > kUrgent && vmem::drive_wanted()))
            {
                auto const& buf = want.source->queue[want.source->next];
                if(auto* slot = take_slot())
                {
                    auto const piece = *dsp::piece_at(
                        buf->size, buf->channels(), want.source->next_at);
                    slot->buffer = buf->id;
                    slot->at     = piece.at;
                    read         = buf;
                    at           = piece.at;
                    size         = piece.bytes;
                    m_loading    = slot;
                    m_load       = piece;
                    m_load_channels = buf->channels();
                }
            }
        }
        if(!read)
            return;
        // Outside the lock: an SD card is read there and then
        bool asked = true;
        if(read->map.base)
            asked = vmem::read(read->map, read->at + at, size, m_staging, m_skip, &m_state);
        else
        {
            std::memcpy(m_staging, &read->owned[at], size);
            m_skip  = 0;
            m_state = vmem::read_state_t::done;
        }
        if(!asked) // the drive is busy
        {
            lock_t _(*this);
            if(auto* slot = std::exchange(m_loading, nullptr))
                empty(*slot);
        }
    }

    /* ---- Pieces in ARAM ---- */

    u32 aram_of(slot_t const& slot) const
    {
        return slot.index < kSlots
                   ? m_aram + slot.index * dsp::piece_bytes
                   : m_lent_aram + (slot.index - kSlots) * dsp::piece_bytes;
    }

    slot_t& slot_at(u32 index)
    {
        return index < kSlots ? m_slots[index] : m_lent[index - kSlots];
    }

    /* What it holds goes, its place stays */
    static void empty(slot_t& slot)
    {
        slot = {.index = slot.index};
    }

    slot_t* find_slot(buffer_data const& buf, u32 at)
    {
        for(u32 i = 0; i < kSlots + m_lent.size(); i++)
            if(auto& s = slot_at(i); s.buffer == buf.id && s.at == at)
                return &s;
        return nullptr;
    }

    /* The one unheard for longest */
    slot_t* take_slot()
    {
        slot_t* best = nullptr;
        for(u32 i = 0; i < kSlots + m_lent.size(); i++)
            if(auto& s = slot_at(i); !s.pins && (!best || s.used < best->used))
                best = &s;
        if(best)
            empty(*best);
        return best;
    }

    /* What was read goes on to ARAM */
    void finish_load()
    {
        if(!m_loading || m_state == vmem::read_state_t::reading)
            return;
        auto& slot = *std::exchange(m_loading, nullptr);
        if(m_state != vmem::read_state_t::done)
        {
            empty(slot);
            return;
        }
        if(m_skip)
            std::memmove(m_staging, m_staging + m_skip, m_load.bytes);
        for(u32 c = 0; c < m_load_channels; c++)
        {
            u8 const* const from = m_staging + c * m_load.channel;
            std::memcpy(&slot.header[c], from, sizeof(slot.header[c]));
            slot.scale[c] = from[sizeof(slot.header[c])];
        }
        u32 const size = (m_load.bytes + 31) & ~31u;
        DCFlushRange(m_staging, size);
        vmem::aram_copy(AR_MRAMTOARAM, m_staging, aram_of(slot), size);
        slot.channel = m_load.channel;
        slot.used    = ++m_clock;
        slot.ready   = true;
    }

    /* A frame's predictor and scale, for a start inside a piece */
    u8 scale_at(slot_t const& slot, u32 channel, u32 frame)
    {
        if(frame == 0)
            return slot.scale[channel];
        u32 const at = aram_of(slot) + data_of(slot, channel) + frame * dsp::frame_bytes;
        DCInvalidateRange(m_line, sizeof(m_line));
        vmem::aram_copy(AR_ARAMTOMRAM, m_line, at & ~31u, sizeof(m_line));
        return m_line[at & 31u];
    }

    static u32 data_of(slot_t const& slot, u32 channel)
    {
        return channel * slot.channel + static_cast<u32>(sizeof(dsp::piece_header_t));
    }

    /* ---- Voices ---- */

    /* In the interrupt: the next piece, when the DSP has room for one */
    template<u32 Channel>
    static void next_piece(void* self, ansnd_adpcm_data_buffer_t* out)
    {
        auto&     v = *static_cast<voice_t*>(self);
        u32 const n = v.given[Channel];
        if(n >= v.pushed)
            return;
        auto const& slot      = s_self->slot_at(v.pieces[n % kPieces].slot);
        auto const& header    = slot.header[Channel];
        out->data_ptr         = s_self->aram_of(slot) + data_of(slot, Channel);
        out->sample_count     = header.samples;
        out->predictor_scale  = slot.scale[Channel];
        out->sample_history_1 = header.history[0];
        out->sample_history_2 = header.history[1];
        std::copy(
            header.coefficients.begin(), header.coefficients.end(),
            out->decode_coefficients);
        v.given[Channel] = n + 1;
    }

    template<u32 Channel>
    static void voice_state(void* self, s32 state)
    {
        auto& v = *static_cast<voice_t*>(self);
        if(state == ANSND_VOICE_STATE_FINISHED)
            v.over = v.over | 1 << Channel;
    }

    voice_t* claim(source_data& s, u32 channels)
    {
        if(m_free_ids < channels)
            return nullptr;
        for(auto& v : m_voices)
        {
            if(v.owner)
                continue;
            v.owner    = &s;
            v.channels = channels;
            v.pushed   = v.given[0] = v.given[1] = 0;
            v.playing  = v.unpinned = 0;
            v.started  = false;
            v.over     = 0;
            v.time     = 0.f;
            for(u32 c = 0; c < channels; c++)
                v.id[c] = m_ids[--m_free_ids];
            s.voice = &v;
            return &v;
        }
        return nullptr;
    }

    void unpin(voice_t& v, u32 until)
    {
        for(; v.unpinned < until; v.unpinned++)
            slot_at(v.pieces[v.unpinned % kPieces].slot).pins--;
    }

    void release(voice_t& v)
    {
        for(u32 c = 0; c < v.channels; c++)
        {
            if(v.started)
                ansnd_stop_voice(v.id[c]);
            m_ids[m_free_ids++] = v.id[c];
        }
        unpin(v, v.pushed);
        v.owner->voice = nullptr;
        v.owner        = nullptr;
    }

    /* From the first piece it hasn't been given */
    void start(voice_t& v, source_data const& s)
    {
        u32 const   n     = v.given[0];
        auto const& piece = v.pieces[n % kPieces];
        auto const& slot  = slot_at(piece.slot);

        std::array<ansnd_adpcm_voice_config_t, 2> configs{};
        for(u32 c = 0; c < v.channels; c++)
        {
            auto const& header         = slot.header[c];
            auto&       config         = configs[c];
            config.samplerate          = header.rate;
            config.pitch               = pitch_of(s, header.rate);
            config.left_volume         = v.channels > 1 && c == 1 ? 0.f : s.volume[0];
            config.right_volume        = v.channels > 1 && c == 0 ? 0.f : s.volume[1];
            config.data_ptr            = aram_of(slot) + data_of(slot, c);
            config.sample_count        = header.samples;
            config.start_offset        = piece.frame * dsp::frame_samples;
            config.initial_predictor_scale = scale_at(slot, c, piece.frame);
            if(piece.frame == 0)
            {
                config.initial_sample_history_1 = header.history[0];
                config.initial_sample_history_2 = header.history[1];
            }
            std::copy(
                header.coefficients.begin(), header.coefficients.end(),
                config.decode_coefficients);
            config.voice_callback  = c ? voice_state<1> : voice_state<0>;
            config.stream_callback = c ? next_piece<1> : next_piece<0>;
            config.user_pointer    = &v;
        }

        // Both channels in the same go
        PPCIrqState const irqs = PPCIrqLockByMsr();
        bool              ok   = true;
        v.over                 = 0;
        v.given[0] = v.given[1] = n + 1;
        for(u32 c = 0; c < v.channels; c++)
            ok = ansnd_configure_adpcm_voice(v.id[c], &configs[c]) == ANSND_ERROR_OK &&
                 ansnd_set_voice_lowpass(v.id[c], s.lowpass) == ANSND_ERROR_OK &&
                 ansnd_start_voice(v.id[c]) == ANSND_ERROR_OK && ok;
        if(!ok)
            v.given[0] = v.given[1] = n;
        PPCIrqUnlockByMsr(irqs);

        v.started = ok;
        v.playing = n;
        v.time    = static_cast<f32>(piece.frame * dsp::frame_samples) /
                 static_cast<f32>(std::max<u16>(slot.header[0].rate, 1));
        v.pitch   = s.pitch;
    }

    static f32 pitch_of(source_data const& s, u32 rate)
    {
        // What the DSP can take, short of its limit
        return std::clamp(s.pitch, .01f, 3.9f * 32000.f / static_cast<f32>(std::max(rate, 1u)));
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
        gain *= kHeadroom;
        s.volume[0] = std::clamp(gain * (1.f - std::max(pan, 0.f) * .7f), 0.f, 1.f);
        s.volume[1] = std::clamp(gain * (1.f + std::min(pan, 0.f) * .7f), 0.f, 1.f);
        s.lowpass   = s.filter_hf < 1.f ? std::max(s.filter_hf, .02f) : 0.f;
    }

    /* On to the next buffer; false when the queue has played */
    static bool next_buffer(source_data const& s, u32& index)
    {
        if(++index < s.queue.size())
            return true;
        index = 0;
        return s.looping && !s.queue.empty();
    }

    /* A source nobody hears keeps its place */
    void pass(source_data& s, f32 dt)
    {
        f32 time  = s.time + dt * s.pitch;
        u32 index = s.current;
        for(u32 guard = 0; guard < 8; guard++)
        {
            f32 const length = s.queue[index]->seconds();
            if(time < length)
                break;
            time -= length;
            if(!next_buffer(s, index))
            {
                s.playing = false;
                return;
            }
        }
        s.seek(index, time);
    }

    /* Every piece that is in ARAM onto the voice's list. True if it waits for
     * one that isn't */
    bool fill(source_data& s, voice_t& v)
    {
        for(u32 guard = 0; guard < 16; guard++)
        {
            if(v.pushed - v.playing > kAhead || v.pushed - v.unpinned >= kPieces)
                return false;
            if(s.next >= s.queue.size())
            {
                if(!s.looping || s.queue.empty())
                    return false;
                s.next    = 0;
                s.next_at = 0;
            }
            auto const& buf   = *s.queue[s.next];
            auto const  piece = dsp::piece_at(buf.size, buf.channels(), s.next_at);
            if(!piece || buf.channels() != v.channels)
            {
                // Another kind of buffer waits for this voice to end
                if(piece && v.pushed)
                    return false;
                s.next++;
                s.next_at   = 0;
                s.next_time = 0.f;
                continue;
            }
            auto* slot = find_slot(buf, s.next_at);
            if(!slot || !slot->ready)
                return true;

            auto const& header = slot->header[0];
            f32 const   rate   = static_cast<f32>(std::max<u16>(header.rate, 1));
            f32 const   length = static_cast<f32>(header.samples) / rate;
            u32 const   frame  = static_cast<u32>(std::max(s.skip, 0.f) * rate) / dsp::frame_samples;
            if(header.samples > 0 && frame * dsp::frame_samples < header.samples)
            {
                v.pieces[v.pushed % kPieces] = {
                    .slot   = slot->index,
                    .index  = s.next,
                    .before = s.next_time,
                    .length = length,
                    .frame  = frame,
                };
                slot->pins++;
                slot->used = ++m_clock;
                s.skip     = 0.f;
                v.pushed   = v.pushed + 1;
            } else
                s.skip = std::max(s.skip - length, 0.f);
            s.next_at += piece->bytes;
            s.next_time += length;
        }
        return false;
    }

    /* Which piece the DSP is at: by the clock, within what it has asked for */
    void follow(source_data& s, voice_t& v, f32 dt)
    {
        u32 const given = v.given[0];
        v.time += dt * s.pitch;
        while(v.playing + 1 < given && v.time >= v.pieces[v.playing % kPieces].length)
            v.time -= v.pieces[v.playing++ % kPieces].length;
        // One plays, one is next and one waits in the library
        if(v.playing + 3 < given)
        {
            v.playing = given - 3;
            v.time    = 0.f;
        }
        if(given > 3)
            unpin(v, given - 3);
        auto const& piece = v.pieces[v.playing % kPieces];
        s.current         = piece.index;
        s.time            = piece.before + std::min(v.time, piece.length);
    }

    /* A source that is heard. How long until it lacks a piece, if it does */
    std::optional<f32> hear(source_data& s, f32 dt)
    {
        auto& v = *s.voice;
        if(v.started)
            follow(s, v, dt);
        if(v.started && v.over == (1u << v.channels) - 1)
        {
            // All it was given; more may have come too late
            v.started = false;
            unpin(v, v.given[0]);
            v.playing = v.given[0];
        }
        bool const waits = fill(s, v);
        if(!v.started)
        {
            if(v.given[0] < v.pushed)
                start(v, s);
            else if(!waits)
            {
                // Through, or another kind of buffer is next
                release(v);
                if(s.next < s.queue.size())
                    s.seek(s.next, 0.f);
                else
                    s.playing = false;
                return std::nullopt;
            }
        } else
            for(u32 c = 0; c < v.channels; c++)
            {
                ansnd_set_voice_volume(
                    v.id[c], v.channels > 1 && c == 1 ? 0.f : s.volume[0],
                    v.channels > 1 && c == 0 ? 0.f : s.volume[1]);
                ansnd_set_voice_lowpass(v.id[c], s.lowpass);
                if(v.pitch != s.pitch)
                    ansnd_set_voice_pitch(
                        v.id[c], pitch_of(s, slot_at(v.pieces[v.playing % kPieces].slot).header[c].rate));
            }
        v.pitch = s.pitch;
        if(!waits)
            return std::nullopt;
        f32 left = -v.time;
        for(u32 i = v.playing; i < v.pushed; i++)
            left += v.pieces[i % kPieces].length;
        return v.started ? std::max(left, 0.f) / std::max(s.pitch, .01f) : 0.f;
    }

    want_t play(f32 dt)
    {
        m_playing.clear();
        for(auto& s : m_sources)
        {
            if(!s->playing)
                continue;
            if(s->current >= s->queue.size())
            {
                s->playing = false;
                if(s->voice)
                    release(*s->voice);
                continue;
            }
            place(*s, *s->queue[s->current]);
            m_playing.push_back(s.get());
        }
        // The loudest are heard; the others carry on unheard
        std::sort(m_playing.begin(), m_playing.end(), [](auto* a, auto* b) {
            return a->volume[0] + a->volume[1] > b->volume[0] + b->volume[1];
        });
        u32 used = 0, heard = 0;
        for(; heard < m_playing.size(); heard++)
        {
            auto& s = *m_playing[heard];
            used += s.queue[s.current]->channels();
            if(used > kVoices || s.volume[0] + s.volume[1] <= 0.f)
                break;
        }
        for(u32 i = heard; i < m_playing.size(); i++)
        {
            auto& s = *m_playing[i];
            if(s.voice)
            {
                release(*s.voice);
                s.seek(s.current, s.time);
            }
            pass(s, dt);
        }
        want_t want;
        for(u32 i = 0; i < heard; i++)
        {
            auto& s = *m_playing[i];
            if(!s.voice && !claim(s, s.queue[s.current]->channels()))
                continue;
            if(auto const left = hear(s, dt); left && *left < want.left)
                want = {&s, *left};
        }
        return want;
    }

    static inline mixer* s_self = nullptr;

    std::vector<std::shared_ptr<source_data>> m_sources;
    std::vector<source_data*>                 m_playing;
    std::array<voice_t, kVoices>              m_voices;
    std::array<s32, kVoices>                  m_ids{};
    u32                                       m_free_ids{0};
    u64                                       m_last{0};

    std::array<slot_t, kSlots> m_slots;
    std::vector<slot_t>        m_lent;
    u32                        m_aram{0}, m_lent_aram{0};
    u32                        m_clock{0};

    // The one read at a time
    slot_t*                     m_loading{nullptr};
    dsp::piece_t                m_load{};
    u32                         m_load_channels{1};
    u32                         m_skip{0};
    volatile vmem::read_state_t m_state{vmem::read_state_t::idle};
    u8 m_staging[dsp::piece_bytes + 64] ATTRIBUTE_ALIGN(32);
    u8 m_line[32] ATTRIBUTE_ALIGN(32);

    mutex_t m_lock{};
    lwpq_t  m_wake{};
    lwp_t   m_thread{};
    u8      m_stack[16 * 1024] ATTRIBUTE_ALIGN(8);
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
    static u32          s_ids = 0;
    detail::buffer_data next;
    next.format = fmt;
    next.id     = ++s_ids;
    // Nothing else is played
    if(fmt.format != Format::ima_adpcm)
        data = {};
    if(auto in = vmem::mapping_of(data.data()))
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
    s.playing = true;
    s.seek(static_cast<u32>(s.queue.size() - 1), 0.f);
}

void source_t::unqueue(buffer_t const& buf)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    // Only what has played, from the front, as OpenAL allows
    if(s.current == 0 || s.queue.empty() || s.queue.front() != buf.m_data)
        return;
    m_mixer.forget(s, 1);
}

void source_t::unqueue_processed(u32 count)
{
    detail::mixer::lock_t _(m_mixer);
    auto&                 s = *m_data;
    // One that has played through has played them all
    u32 const played = s.playing ? s.current : static_cast<u32>(s.queue.size());
    count            = std::min(count, played);
    m_mixer.forget(s, count);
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

void api::lend_aram(u32 bytes)
{
    m_mixer->lend_aram(bytes);
}

void api::set_distance_model(distance_model_t, bool clamped)
{
    detail::mixer::lock_t _(*m_mixer);
    m_mixer->clamped = clamped;
}

} // namespace gaf
