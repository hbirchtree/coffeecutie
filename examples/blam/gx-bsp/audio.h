#pragma once

/* Sound for Xbox maps, played through gaf: permutations are buffers that
 * reference the mapped map and stream off the disc as they play. What stands
 * between a sound and the ear is looked for here, and given to gaf as where
 * the sound seems to be, its gain and a low-pass. */

#include <blam/common/endian.h>
#include <blam/volta/blam_sound.h>
#include <blam/volta/blam_stl.h>

#include <gaf/api.h>
#include <platforms/gekko/paged_mmap.h>

#include <glm/glm.hpp>

#include "sound_paths.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace gx_audio {

using blam::from_le;
using libc_types::f32;
using libc_types::i16;
using libc_types::i32;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;

struct permutation_t
{
    u32 file_off{0}, size{0};
    f32 gain{1.f};
    i16 next{-1}; // follow-on chunk of this piece, relative to the sound
};

struct sound_t
{
    u32       first{0}, count{0}; // in bank_t::permutations
    u32       starts{0};          // the first few begin a piece
    u32       rate{22050};
    u32       channels{1};
    f32       near{1.f}, far{30.f};
    f32       gain{1.f};
    glm::vec2 pitch{1.f};
};

/* A looping sound's tracks and details, as a cluster's background */
struct background_t
{
    struct track_t
    {
        u32 sound;
        f32 gain, fade_in, fade_out;
    };

    struct detail_t
    {
        u32       sound;
        glm::vec2 period, yaw, pitch, distance;
        f32       gain;
    };

    std::vector<track_t>  tracks;
    std::vector<detail_t> details;
};

/* The sounds something can play, read out of the map at load */
class bank_t
{
  public:
    std::vector<sound_t>       sounds;
    std::vector<permutation_t> permutations;
    bool                       enabled{false};

    template<typename V, typename Ref>
    std::optional<u32> sound(blam::map_container<V> const& c, Ref const& ref)
    {
        using blam::sound::sound;
        auto const* t = enabled ? blam::tag_at(c, ref.tag_id) : nullptr;
        if(!t || !t->matches(blam::tag_class_t::snd))
            return std::nullopt;
        if(auto it = m_known.find(ref.tag_id.value()); it != m_known.end())
            return it->second;
        auto tag = t->template data<sound>(c.magic);
        if(tag.has_error())
            return std::nullopt;
        auto const& s = *tag.value();
        if(from_le(s.codec) != sound::xbox_adpcm)
            return std::nullopt;

        blam::tag_index_view<V> index(c);
        index.add_atlas(blam::atlas_type_t::sounds, c.magic);
        auto ranges = index.deref(*t, s.pitch_ranges_);
        if(!ranges.has_value() || ranges.value().empty())
            return std::nullopt;
        auto const& range = ranges.value()[0];
        auto        perms = index.deref(*t, range.permutations_);
        if(!perms.has_value() || perms.value().empty())
            return std::nullopt;

        sound_t out{
            .first  = static_cast<u32>(permutations.size()),
            .count  = static_cast<u32>(perms.value().size()),
            .starts = std::clamp<u32>(
                static_cast<u16>(from_le(range.actual_permutation_count)),
                1,
                static_cast<u32>(perms.value().size())),
            .rate = from_le(s.sample_rate) == sound::_44kHz ? 44100u : 22050u,
            .channels = from_le(s.channels) == sound::stereo ? 2u : 1u,
            .near     = from_le(s.min_distance),
            .far      = from_le(s.max_distance),
            .gain     = from_le(s.gain_modifier),
            .pitch =
                {from_le(s.random_pitch_bounds.x),
                 from_le(s.random_pitch_bounds.y)},
        };
        // Distances of 0 take the sound class's own
        auto const defaults = blam::sound::default_distances(from_le(s.type));
        if(out.near <= 0.f)
            out.near = defaults.x > 0.f ? defaults.x : 1.f;
        if(out.far <= 0.f)
            out.far = defaults.y > 0.f ? defaults.y : out.near * 30.f;
        if(out.gain <= 0.f)
            out.gain = 1.f;
        if(out.pitch.x <= 0.f || out.pitch.y <= 0.f)
            out.pitch = glm::vec2{1.f};
        for(auto const& p : perms.value())
            permutations.push_back({
                .file_off = from_le(p.sample_offset),
                .size     = from_le(p.sample_size),
                .gain     = from_le(p.gain),
                .next     = from_le(p.next_permutation_idx),
            });
        sounds.push_back(out);
        return m_known[ref.tag_id.value()] =
                   static_cast<u32>(sounds.size() - 1);
    }

    /* A looping sound: its tracks' loops, and the details heard around them.
     * Alternate loops wait on scripts, so details only for those are left out
     */
    template<typename V, typename Ref>
    std::optional<background_t> background(
        blam::map_container<V> const& c, Ref const& ref)
    {
        using blam::sound::detail_sound_t;
        using blam::sound::looping_sound;
        auto const* t = enabled ? blam::tag_at(c, ref.tag_id) : nullptr;
        if(!t || !t->matches(blam::tag_class_t::lsnd))
            return std::nullopt;
        auto tag = t->template data<looping_sound>(c.magic);
        if(tag.has_error())
            return std::nullopt;
        background_t out;
        if(auto tracks = tag.value()->tracks.data(c.magic); !tracks.has_error())
            for(auto const& tr : tracks.value())
                if(auto s = sound(c, tr.loop))
                    out.tracks.push_back({
                        .sound    = *s,
                        .gain     = from_le(tr.gain),
                        .fade_in  = from_le(tr.fade_in_duration),
                        .fade_out = from_le(tr.fade_out_duration),
                    });
        if(auto details = tag.value()->detail_sounds.data(c.magic);
           !details.has_error())
            for(auto const& d : details.value())
            {
                if(from_le(d.flags) &
                   detail_sound_t::dont_play_without_alternate)
                    continue;
                auto const s = sound(c, d.sound);
                if(!s)
                    continue;
                auto le2 = [](typing::vector_types::Vecf2 const& v) {
                    return glm::vec2{from_le(v.x), from_le(v.y)};
                };
                out.details.push_back({
                    .sound    = *s,
                    .period   = le2(d.random_period_bounds),
                    .yaw      = le2(d.yaw_bounds),
                    .pitch    = le2(d.pitch_bounds),
                    .distance = le2(d.distance_bounds),
                    .gain     = from_le(d.gain),
                });
            }
        if(out.tracks.empty() && out.details.empty())
            return std::nullopt;
        return out;
    }

  private:
    std::map<u32, u32> m_known; // by tag id
};

class player_t
{
  public:
    explicit player_t(bank_t const& bank)
        : m_bank(bank)
    {
    }

    /* map: the mapped map file, which has to stay mapped while sounds play */
    void begin(platform::file::gekko::vmem::mapping map, paths_t const& paths)
    {
        m_paths = &paths;
        m_api.emplace();
        m_api->load();
        m_api->set_distance_model(gaf::api::inverse, true);
        m_buffers.resize(m_bank.permutations.size());
        for(auto const& s : m_bank.sounds)
            for(u32 i = s.first; i < s.first + s.count; i++)
            {
                auto const& p = m_bank.permutations[i];
                m_buffers[i]  = m_api->alloc_buffer();
                if(p.file_off < map.size && p.size <= map.size - p.file_off)
                    m_buffers[i]->upload(
                        gsl::span<u8 const>(map.base + p.file_off, p.size),
                        format_of(s));
            }
    }

    /* Where the sounds are heard from; `right` is the ear's axis. One voice
     * a frame looks again at the structure around it */
    void listen(glm::vec3 const& at, glm::vec3 const& right, f32 dt)
    {
        if(!m_api)
            return;
        m_ear   = at;
        m_right = right;
        glm::vec3 const up{0.f, 0.f, 1.f};
        glm::vec3 const forward = glm::normalize(glm::cross(up, right));
        auto&           ear     = m_api->listener();
        ear.set_property<gaf::source_property::position>(at);
        ear.set_property<gaf::source_property::orientation>(
            glm::transpose(glm::mat3(right, up, -forward)));

        std::erase_if(m_voices, [](voice_t& v) {
            auto const [queued, played] = v.source->buffer_queue();
            return played >= queued;
        });
        if(!m_voices.empty())
            sense(m_voices[m_sense_next++ % m_voices.size()]);
        f32 const blend = std::min(1.f, dt / kOcclusionSmoothing);
        for(auto& v : m_voices)
        {
            v.occlusion += (v.occlusion_target - v.occlusion) * blend;
            place(v);
        }
        for(auto& t : m_tracks)
        {
            t.fade = std::clamp(t.fade + t.fade_rate * dt, 0.f, 1.f);
            t.source->set_property<gaf::source_property::gain>(t.gain * t.fade);
            feed(t);
        }
        std::erase_if(m_tracks, [](track_t const& t) {
            return t.fade <= 0.f && t.fade_rate <= 0.f;
        });
        play_details(dt);
    }

    /* The cluster's background: the last one's tracks fade out as these fade
     * in. Null keeps what plays */
    void set_background(background_t const* background)
    {
        if(!m_api || !background || background == m_background)
            return;
        for(auto& t : m_tracks)
            if(t.fade_rate >= 0.f)
                t.fade_rate = -1.f / std::max(t.fade_out, .1f);
        m_background = background;
        m_detail_timers.clear();
        for(auto const& d : background->details)
            m_detail_timers.push_back(uniform(d.period));
        for(auto const& track : background->tracks)
            start_track(track);
    }

    /* direct: heard as placed, with nothing in the way looked for */
    void play(
        u32 sound, glm::vec3 const& at, f32 gain = 1.f, bool direct = false)
    {
        if(!m_api || sound >= m_bank.sounds.size())
            return;
        auto const& s = m_bank.sounds[sound];
        // Past a few of the same, the oldest makes way
        u32            same   = 0;
        voice_t const* oldest = nullptr;
        for(auto const& v : m_voices)
            if(v.sound == sound)
            {
                same++;
                if(!oldest || v.started < oldest->started)
                    oldest = &v;
            }
        if(same >= kMaxSameSound)
            m_voices.erase(m_voices.begin() + (oldest - m_voices.data()));
        if(m_voices.size() >= kVoices)
            m_voices.erase(
                std::min_element(
                    m_voices.begin(), m_voices.end(), [](auto& a, auto& b) {
                        return a.started < b.started;
                    }));

        voice_t v{
            .source  = m_api->alloc_source(),
            .sound   = sound,
            .at      = at,
            .gain    = s.gain * gain,
            .direct  = direct,
            .started = ++m_plays,
            .filter  = m_api->alloc_filter(),
        };
        auto& src = *v.source;
        src.set_property<gaf::source_property::reference_distance>(s.near);
        src.set_property<gaf::source_property::max_distance>(s.far);
        src.set_property<gaf::source_property::rolloff_factor>(1.f);
        src.set_property<gaf::source_property::pitch>(uniform(s.pitch));
        u32 const first = s.first + random() % s.starts;
        v.gain *= gain_of(first);
        sense(v);
        v.occlusion = v.occlusion_target;
        place(v);
        queue_piece(src, s, first);
        m_voices.push_back(std::move(v));
    }

  private:
    static constexpr u32 kVoices       = 24; // gaf hears the loudest of them
    static constexpr u32 kMaxSameSound = 3;
    static constexpr u32 kTrackAhead   = 3;   // chunks a track keeps queued
    static constexpr f32 kDefaultFade  = 2.f; // seconds, for tracks without
    static constexpr f32 kOcclusionSmoothing = .3f; // seconds
    // What full occlusion costs, as BlamGraphics' dry path
    static constexpr f32 kOccludedGain = .65f, kOccludedHighs = .85f;

    struct voice_t
    {
        std::shared_ptr<gaf::source_t> source;
        u32                            sound{0};
        glm::vec3                      at{0.f};
        f32                            gain{1.f};
        bool                           direct{false};
        u32                            started{0};
        std::shared_ptr<gaf::filter_t> filter;

        f32       occlusion{0.f}, occlusion_target{0.f};
        bool      routed{false};
        glm::vec3 route_through{0.f};
        f32       route_length{0.f};
    };

    struct track_t
    {
        std::shared_ptr<gaf::source_t> source;
        u32                            sound{0};
        f32                            gain{1.f};
        f32              fade{0.f}, fade_rate{0.f}, fade_out{kDefaultFade};
        std::vector<u32> queued;   // permutations, oldest first
        i32              next{-1}; // to queue next, else a new piece
    };

    static gaf::format_t format_of(sound_t const& s)
    {
        gaf::format_t out;
        out.frequency = s.rate;
        out.channels  = static_cast<u16>(s.channels);
        out.bits      = 4;
        out.format    = gaf::Format::ima_adpcm;
        return out;
    }

    f32 gain_of(u32 permutation) const
    {
        f32 const g = m_bank.permutations[permutation].gain;
        return g > 0.f ? g : 1.f;
    }

    u32 random()
    {
        m_seed ^= m_seed << 13;
        m_seed ^= m_seed >> 17;
        m_seed ^= m_seed << 5;
        return m_seed;
    }

    f32 uniform(glm::vec2 const& bounds)
    {
        return glm::mix(
            bounds.x, bounds.y, static_cast<f32>(random() & 0xFFFF) / 65535.f);
    }

    /* A piece: its first chunk and the ones that follow on */
    void queue_piece(gaf::source_t& src, sound_t const& s, u32 first)
    {
        u32 at = first;
        for(u32 guard = 0; guard < s.count && at < m_buffers.size(); guard++)
        {
            src.queue(*m_buffers[at]);
            i16 const next = m_bank.permutations[at].next;
            if(next < 0 || static_cast<u32>(next) >= s.count)
                break;
            at = s.first + static_cast<u32>(next);
        }
    }

    /* What stands between this voice and the ear */
    void sense(voice_t& v)
    {
        v.occlusion_target = 0.f;
        v.routed           = false;
        if(v.direct || !m_paths || !m_paths->hears_from(m_ear))
            return;
        auto const open = m_paths->open_near(v.at, m_ear);
        if(!open)
            return;
        v.occlusion_target = m_paths->occlusion(m_ear, *open);
        if(v.occlusion_target <= 0.f)
            return;
        if(auto const way = m_paths->route(*open, m_ear))
        {
            v.routed        = true;
            v.route_through = way->through;
            v.route_length  = way->length;
        }
    }

    /* The more it's blocked, the more it comes the way round it can */
    void place(voice_t& v)
    {
        auto const& s        = m_bank.sounds[v.sound];
        glm::vec3   to       = v.at - m_ear;
        f32         distance = glm::length(to);
        if(v.routed && distance > 1e-3f)
        {
            glm::vec3 const by    = v.route_through - m_ear;
            f32 const       reach = glm::length(by);
            if(reach > 1e-3f)
            {
                to = glm::normalize(
                    glm::mix(to / distance, by / reach, v.occlusion));
                distance = glm::mix(distance, v.route_length, v.occlusion);
                to *= distance;
            }
        }
        // Inaudible past its far distance, as Halo's
        f32 const audible = distance < s.far ? 1.f : 0.f;
        auto&     src     = *v.source;
        src.set_property<gaf::source_property::position>(m_ear + to);
        src.set_property<gaf::source_property::gain>(v.gain * audible);
        v.filter->set_lowpass(
            1.f - kOccludedGain * v.occlusion * v.occlusion,
            1.f - kOccludedHighs * v.occlusion);
        src.set_direct_filter(v.filter.get());
    }

    /* Each detail at its own random period, around the listener; yaw from
     * where they face */
    void play_details(f32 dt)
    {
        if(!m_background)
            return;
        glm::vec3 const up{0.f, 0.f, 1.f};
        glm::vec3 const forward = glm::normalize(glm::cross(up, m_right));
        for(size_t i = 0; i < m_detail_timers.size(); i++)
        {
            if((m_detail_timers[i] -= dt) > 0.f)
                continue;
            auto const& d       = m_background->details[i];
            m_detail_timers[i]  = std::max(uniform(d.period), .5f);
            f32 const       yaw = uniform(d.yaw), pitch = uniform(d.pitch);
            glm::vec3 const offset =
                uniform(d.distance) *
                (forward * (std::cos(pitch) * std::cos(yaw)) +
                 m_right * (std::cos(pitch) * std::sin(yaw)) +
                 up * std::sin(pitch));
            play(d.sound, m_ear + offset, d.gain, true);
        }
    }

    void start_track(background_t::track_t const& track)
    {
        auto const& s = m_bank.sounds[track.sound];
        track_t     t{
                .source = m_api->alloc_source(),
                .sound  = track.sound,
                .gain   = s.gain * (track.gain > 0.f ? track.gain : 1.f),
                .fade_rate =
                1.f / (track.fade_in > 0.f ? track.fade_in : kDefaultFade),
                .fade_out = track.fade_out > 0.f ? track.fade_out : kDefaultFade,
        };
        t.source->set_direct_channels(true);
        t.source->set_property<gaf::source_property::gain>(0.f);
        feed(t);
        m_tracks.push_back(std::move(t));
    }

    /* Takes back the chunks played and queues on: through a piece, then
     * another to start, as loops go on */
    void feed(track_t& t)
    {
        auto const& s         = m_bank.sounds[t.sound];
        auto [queued, played] = t.source->buffer_queue();
        for(; played > 0 && !t.queued.empty(); played--, queued--)
        {
            t.source->unqueue(*m_buffers[t.queued.front()]);
            t.queued.erase(t.queued.begin());
        }
        while(t.queued.size() < kTrackAhead)
        {
            u32 const at = t.next >= 0 ? s.first + static_cast<u32>(t.next)
                                       : s.first + random() % s.starts;
            if(at >= m_buffers.size())
                return;
            i16 const next = m_bank.permutations[at].next;
            t.next = next >= 0 && static_cast<u32>(next) < s.count ? next : -1;
            t.source->queue(*m_buffers[at]);
            t.queued.push_back(at);
        }
    }

    bank_t const&  m_bank;
    paths_t const* m_paths{nullptr};

    std::optional<gaf::api>                     m_api;
    std::vector<std::shared_ptr<gaf::buffer_t>> m_buffers; // by permutation
    std::vector<voice_t>                        m_voices;
    std::vector<track_t>                        m_tracks;
    u32                                         m_sense_next{0};

    background_t const* m_background{nullptr};
    std::vector<f32>    m_detail_timers;
    glm::vec3           m_ear{0.f}, m_right{0.f, -1.f, 0.f};
    u32                 m_seed{0x2F6E2B1u};
    u32                 m_plays{0};
};

} // namespace gx_audio
