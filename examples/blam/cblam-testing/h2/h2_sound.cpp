#include "h2_sound.h"

#if defined(FEATURE_ENABLE_OAF)
#include <oaf/api.h>
#if defined(OAF_WMA_DECODER_ENABLED)
#include <oaf/wma/wma_decode.h>
#endif
#endif

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/CDebug>

#include "../world/looping_music.h"
#include "audio/sound_cache.h"
#include "selected_version.h"

namespace h2 {

#if defined(FEATURE_ENABLE_OAF)
static std::shared_ptr<oaf::buffer_t> upload(oaf::api& api, H2Sound const& sound)
{
    if(sound.blocks.empty())
        return nullptr;
    if(sound.wma)
    {
#if defined(OAF_WMA_DECODER_ENABLED)
        auto                        buffer = api.alloc_buffer();
        oaf::decode::wma::decoder   wma;
        if(!wma.decode(gsl::span<const char>(sound.blocks), *buffer))
        {
            cWarning("H2: sound {}: WMA decode failed", sound.name);
            return nullptr;
        }
        return buffer;
#else
        cWarning("H2: sound {}: WMA, no decoder in this build", sound.name);
        return nullptr;
#endif
    }
    oaf::format_t fmt;
    fmt.format    = oaf::Format::ima_adpcm;
    fmt.frequency = sound.rate;
    fmt.channels  = sound.channels;
    auto buffer   = api.alloc_buffer();
    buffer->upload(gsl::span<const char>(sound.blocks), fmt);
    return buffer;
}
#endif

using H2SoundManifest = compo::SubsystemManifest<
    compo::empty_list_t,
    compo::type_list_t<const H2SoundBank>,
    compo::empty_list_t>;

/* Plays the sound bank: for now the background music, as a source that
 * runs the intro once and then loops */
struct DimeterSoundSystem
    : compo::RestrictedSubsystem<DimeterSoundSystem, H2SoundManifest>
{
    using Proxy = compo::proxy_of<H2SoundManifest>;
    using type  = DimeterSoundSystem;

#if defined(FEATURE_ENABLE_OAF)
    DimeterSoundSystem(oaf::api* api)
        : m_audio(api)
    {
        priority = 3100;
    }
#else
    DimeterSoundSystem(void*)
    {
        priority = 3100;
    }
#endif

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        auto const& bank = p.template subsystem<H2SoundBank>();
        if(bank.generation != m_generation)
        {
            m_generation = bank.generation;
            stop_music();
            if(bank.loaded)
                play_music(bank.music);
        }
        update_music();
    }

  private:
    void play_music(H2LoopingSound const& music)
    {
#if defined(FEATURE_ENABLE_OAF)
        auto* api = m_audio;
        if(!api || music.loop.blocks.empty())
            return;
        if(!music.loop.wma && !api->formats().ima4_adpcm)
        {
            cWarning("H2: sound: music needs IMA4 buffers, none here");
            return;
        }
        auto intro = upload(*api, music.in);
        auto loop  = upload(*api, music.loop);
        if(!loop || !m_music.play(*api, music.gain, std::move(intro), {std::move(loop)}))
            return;
        cDebug(
            "H2: sound: {} playing, intro {} + loop {} bytes, {} Hz {}ch",
            music.name,
            music.in.blocks.size(),
            music.loop.blocks.size(),
            music.loop.rate,
            music.loop.channels);
#else
        (void)music;
#endif
    }

    void update_music()
    {
#if defined(FEATURE_ENABLE_OAF)
        m_music.update();
#endif
    }

    void stop_music()
    {
#if defined(FEATURE_ENABLE_OAF)
        m_music.stop();
#endif
    }

    u32 m_generation{0};
#if defined(FEATURE_ENABLE_OAF)
    oaf::api* m_audio{nullptr};
    world::LoopingMusic m_music;
#endif
};

bool register_sound(compo::EntityContainer& e, H2Sound const& sound, u64 key)
{
#if defined(FEATURE_ENABLE_OAF)
    auto& cache = e.subsystem_cast<SoundCache<halo_version>>();
    if(!cache.api || (!sound.wma && !cache.api->formats().ima4_adpcm))
        return false;
    auto buffer = upload(*cache.api, sound);
    if(!buffer)
        return false;
    SoundItem::pitch_range_t range{.count = 1};
    range.permutations.push_back({.buffer = std::move(buffer)});
    SoundItem::track_t track;
    track.buffers[SoundItem::main].push_back(std::move(range));
    /* Its playback distances are not decoded: audible across a room, gone
     * across the level */
    track.props[SoundItem::main] = {.min_distance = 1.f, .max_distance = 20.f};
    SoundItem item{.name = sound.name};
    item.tracks.push_back(std::move(track));
    return cache.add_external(key, std::move(item)).valid();
#else
    (void)e, (void)sound, (void)key;
    return false;
#endif
}

void alloc_h2_sound(compo::EntityContainer& e, void* api)
{
#if defined(FEATURE_ENABLE_OAF)
    e.register_subsystem_inplace<DimeterSoundSystem>(static_cast<oaf::api*>(api));
#else
    e.register_subsystem_inplace<DimeterSoundSystem>(api);
#endif
}

} // namespace h2
