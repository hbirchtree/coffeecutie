#pragma once

/* gaf: audio for the GameCube/Wii, shaped like OAF (oaf/api.h) so code can be
 * written against either. The DSP mixes, out of ARAM.
 *
 * Unlike OpenAL, uploading a span that lies in a vmem mapping keeps a
 * reference instead of a copy: the samples go from the disc or SD card to ARAM
 * as they play. The mapping has to stay mapped while the buffer is in use. */

#include <peripherals/concepts/sound_api.h>

#include <gsl/span>

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace gaf {

using namespace semantic::concepts::sound;
using libc_types::i32;
using libc_types::u8;

namespace detail {
struct buffer_data;
struct source_data;
class mixer;
} // namespace detail

struct formats_t
{
    bool float32{false};
    bool ima4_adpcm{true}; // as dsp_sound.h has it, in the place of Xbox ADPCM
    bool ms_adpcm{false};
};

struct format_t : Format
{
};

struct features_t
{
    struct
    {
        bool block_alignment{true};
        bool spatialize{true};
        bool direct_channels{true};
        bool direct_channels_remix{false};
        bool loopback{false};
    } soft;

    /* Low-pass filters on a source's dry path, but no effect sends */
    bool efx{true};
    u32  efx_sends{0};
};

/* Low-pass, for a source's dry path. Its values are taken when it's set on a
 * source, as OpenAL does */
struct filter_t
{
    void set_lowpass(f32 gain, f32 gain_hf)
    {
        m_gain    = gain;
        m_gain_hf = gain_hf;
    }

    f32 m_gain{1.f}, m_gain_hf{1.f};
};

struct reverb_t
{
    f32 density, diffusion, gain, gain_hf, decay_time, decay_hf_ratio,
        reflections_gain, reflections_delay, late_reverb_gain,
        late_reverb_delay, room_rolloff, hf_reference;
};

/* No effect sends: never allocated */
struct effect_slot_t
{
    void set_reverb(reverb_t const&)
    {
    }

    void set_bass()
    {
    }

    void set_gain(f32)
    {
    }

    static constexpr f32 bass_boost{7.94f};
};

struct buffer_t
{
    explicit buffer_t(detail::mixer& mixer);

    template<typename T>
    void upload(gsl::span<T> const& data, format_t const& fmt)
    {
        upload_bytes(
            {reinterpret_cast<u8 const*>(data.data()), data.size_bytes()}, fmt);
    }

    void upload_bytes(gsl::span<u8 const> data, format_t const& fmt);

    std::shared_ptr<detail::buffer_data> m_data;
    detail::mixer&                       m_mixer;
};

struct source_t
{
    explicit source_t(detail::mixer& mixer);
    ~source_t();

    source_t(source_t const&)            = delete;
    source_t& operator=(source_t const&) = delete;

    template<source_property Prop>
    requires is_bool_property<Prop>
    void set_property(bool prop)
    {
        set(Prop, prop ? 1.f : 0.f);
    }

    template<source_property Prop>
    requires is_scalar_property<Prop>
    void set_property(f32 prop)
    {
        set(Prop, prop);
    }

    template<source_property Prop>
    requires is_vector_property<Prop>
    void set_property(Vecf3 prop)
    {
        set(Prop, prop);
    }

    /* Plays once queued, unless it already is */
    void queue(buffer_t const& buf);
    /* Takes back a buffer that has played */
    void unqueue(buffer_t const& buf);
    /* The oldest `count` played buffers, whichever they are */
    void unqueue_processed(u32 count);
    /* Buffers queued, and how many of them have played */
    std::pair<u32, u32> buffer_queue();

    enum spatialize_t
    {
        always,
        mono_only,
        never,
    };

    void spatialize_as(spatialize_t v);
    /* Bypasses distance and panning, for what is already mixed */
    void set_direct_channels(bool direct);

    void set_direct_filter(filter_t const* filter);

    void set_send(u32, effect_slot_t const*, filter_t const* = nullptr)
    {
    }

    std::shared_ptr<detail::source_data> m_data;
    detail::mixer&                       m_mixer;

  private:
    void set(source_property prop, f32 value);
    void set(source_property prop, Vecf3 const& value);
};

struct listener_t
{
    explicit listener_t(detail::mixer& mixer)
        : m_mixer(mixer)
    {
    }

    template<source_property Prop>
    requires is_scalar_property<Prop> && is_listener_property<Prop>
    void set_property(f32 prop)
    {
        set(Prop, Vecf3{prop});
    }

    template<source_property Prop>
    requires is_vector_property<Prop> && is_listener_property<Prop>
    void set_property(Vecf3 prop)
    {
        set(Prop, prop);
    }

    /* Rows of the world to view rotation; the camera looks down -Z */
    template<source_property Prop>
    requires is_mat_property<Prop> && is_listener_property<Prop>
    void set_property(Matf3 const& rotation)
    {
        set_orientation(
            -Vecf3{rotation[0][2], rotation[1][2], rotation[2][2]},
            Vecf3{rotation[0][1], rotation[1][1], rotation[2][1]});
    }

    detail::mixer& m_mixer;

  private:
    void set(source_property prop, Vecf3 const& value);
    void set_orientation(Vecf3 const& forward, Vecf3 const& up);
};

struct api
{
    using buffer_type   = buffer_t;
    using source_type   = source_t;
    using listener_type = listener_t;

    api();
    ~api();

    /* Starts the DSP and the thread that keeps it in sounds */
    std::optional<std::string> load(DeviceHandle&& device = {});

    std::string device()
    {
        return "GameCube audio interface";
    }

    std::shared_ptr<buffer_t> alloc_buffer()
    {
        return std::make_shared<buffer_t>(*m_mixer);
    }

    std::shared_ptr<source_t> alloc_source()
    {
        return std::make_shared<source_t>(*m_mixer);
    }

    std::shared_ptr<filter_t> alloc_filter()
    {
        return std::make_shared<filter_t>();
    }

    std::shared_ptr<effect_slot_t> alloc_effect_slot()
    {
        return nullptr;
    }

    auto const& features() const
    {
        return m_features;
    }

    auto& listener()
    {
        return m_listener;
    }

    auto const& formats()
    {
        return m_formats;
    }

    /* Inverse distance only, clamped or not */
    enum distance_model_t
    {
        linear,
        inverse,
        exponential,
    };

    /* Up to so much ARAM more to keep sounds in, and none of what it had
     * before: give 0 to have it back for a new map. Stops short of 5 MiB */
    void lend_aram(u32 bytes);

    void set_distance_model(distance_model_t model, bool clamped = false);

    /* The TV's stereo is all there is */
    bool set_output(output_mode_t)
    {
        return false;
    }

  private:
    std::unique_ptr<detail::mixer> m_mixer;
    listener_t                     m_listener;
    formats_t                      m_formats{};
    features_t                     m_features{};
};

} // namespace gaf
