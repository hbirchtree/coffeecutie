#include "audio/sounds.h"

#include "blam/volta/blam_tag_index.h"
#include "blam/volta/blam_tag_ref.h"
#include "caching/caching.h"
#include "caching/caching_item.h"
#include "components.h"
#include "data.h"
#include "caching/data_cache.h"
#include "peripherals/concepts/sound_api.h"
#include "peripherals/stl/range.h"
#include "peripherals/stl/type_list.h"
#include "proxy.h"
#include "selected_version.h"
#include "audio/sound_cache.h"
#include "subsystem.h"
#include "types.h"
#include <algorithm>
#include <random>
#include <glm/matrix.hpp>
#include <magic_enum/magic_enum.hpp>

#if defined(FEATURE_ENABLE_OAF)
#if defined(FEATURE_ENABLE_ImGui)
#include "debug_ui/debug_windows.h"
#include <coffee/net/curl_context.h>
#include <coffee/net/net_resource.h>
#include <imgui.h>
#include <oaf/wav/wav_decode.h>
#include <peripherals/stl/string/url_encode.h>
#endif

#include <deque>
#include <mutex>
#include <oaf/api_system.h>
#include <oaf/ogg/ogg_decode.h>
#include <peripherals/stl/enumerate.h>
#include <queue>
#include <ranges>
#include <unordered_map>

#if defined(OAF_IMA_DECODER_ENABLED)
#include <oaf/ima_adpcm/decode.h>
#endif

using Coffee::Logging::cDebug;

template<typename Ver>
using SoundManifest = compo::SubsystemManifest<
    type_list_t<const PlayerCamera, const PlayerInfo, const SoundEffects>,
    type_list_t<
        const LoadingStatus,
        const SoundPreferences,
        SoundCache<Ver>,
        const BSPCache<Ver>>,
    empty_list_t>;

struct sound_unit_t
{
    struct track_t
    {
        struct
        {
            SoundItem::role_t role{};
            u32               pitch{0};
            u32               permutation_group{0};
            u32               permutation{0};
        } active;

        std::deque<std::shared_ptr<oaf::buffer_t>> queued_bufs{};
        std::shared_ptr<oaf::source_t>             source;
        std::shared_ptr<oaf::filter_t>             filter; /* occlusion */
        std::shared_ptr<oaf::filter_t>             send_filter;
        f32 base_gain{1.f}; /* before occlusion, without EFX */
        u16 sound_class{SoundItem::props_t::no_class};
        f32 max_distance{0.f}; /* snd! max distance, 0 = unlimited */
        f32 range_applied{1.f};
    };

    blam::tagref_t          source{};
    u64                     external{0}; /*!< SoundCache::external key, 0 = a tag */
    generation_idx_t        index{};
    std::vector<track_t>    tracks;
    LoopSoundEvent::usage_t usage{LoopSoundEvent::usage_t::general};
    f32                     volume{1.f};
    f32                     gain_scale{1.f}; /* from UpdateSoundEvent */
    f32                     fade_rate{0.f}; /* vol/sec, negative = fade out */
    bool                    fading_in{true};
    bool                    fading_out{false};
    bool                    queued_all{false};
    bool                    finished{false};
    bool                    alternate{false}; /* Loops on its tracks' alternates */

    /* World position, empty for listener-relative sounds */
    std::optional<Vecf3> position{};
    f32                  occlusion{0.f}; /* smoothed, 0 = clear */
    f32                  occlusion_applied{-1.f};
    f32                  occlusion_target{0.f}; /* fraction of rays blocked */
    u32                  traced_at{0};          /* m_trace_no then, 0 never */
    bool                 has_sends{false};

    /* Walk from each portal to the sound, used to move the apparent
     * position towards the openings when the direct path is blocked */
    struct portal_cost_t
    {
        f32   cost{0.f}; /* from the centroid */
        f32   rest{0.f}; /* from next */
        Vecf3 next{};    /* where the walk continues towards the sound */
        Vecf3 normal{};
        blam::bsp::cluster_portal const* next_portal{}; /* null at the sound */
    };

    std::unordered_map<blam::bsp::cluster_portal const*, portal_cost_t>
                       portal_costs{};
    BSPItem const*     route_bsp{nullptr};
    std::optional<u32> cluster{}; /* of the sound, for route_bsp */
    /* Nearest open point, sounds are often placed inside a wall or device */
    std::optional<Vecf3> open_position{};
    Vecf3                route_origin{}; /* sound position the costs are from */
    bool                 costs_found{false}; /* once first blocked */
    /* Smoothed turn and extra distance from the real position */
    Quatf route_turn{1.f, 0.f, 0.f, 0.f};
    f32   route_extra{0.f};
    f32   route_distance{0.f}; /* 0 = direct */
    Vecf3 position_applied{};

    // Not used for audio tracks, more for standalone sounds
    std::optional<compo::time_point> time{};

    /* Seconds until each of the item's details plays again */
    std::vector<f32> detail_timers{};
};

template<typename Ver>
struct SoundSystem
    : compo::RestrictedSubsystem<SoundSystem<Ver>, SoundManifest<Ver>>
    , comp_app::EventBus<SoundEvent>
{
    using services = type_list_t<comp_app::EventBus<SoundEvent>>;
    using type     = SoundSystem;
    using Proxy    = compo::proxy_of<SoundManifest<Ver>>;

    SoundSystem(
        oaf::api&            audio,
        SoundCache<Ver>&     sound_cache,
        LoadingStatus const* loading,
        GameEventBus&        game_bus)
        : snd(audio)
        , sound_cache(sound_cache)
        , index(sound_cache.index)
        , loading(loading)
    {
        this->priority = 2048;
        cluster_events = game_bus.addQueuedEventFunction<ClusterChangedEvent>(
            0, [this](GameEvent&, ClusterChangedEvent* e) {
                on_cluster_changed(e->bsp, e->cluster);
            });
    }

    bool parallel_safe() const override
    {
        return true;
    }

    oaf::api&                  snd;
    SoundCache<Ver>&           sound_cache;
    blam::tag_index_view<Ver>& index;
    LoadingStatus const*       loading;
    stl_types::math::rng       random;

    std::shared_ptr<GameEventBus::queue_type<ClusterChangedEvent>>
        cluster_events;

    /* Cluster reverb, two slots so environment changes crossfade.
     * Declared before the sounds, a slot can't be deleted while in use */
    struct environment_t
    {
        std::shared_ptr<oaf::effect_slot_t> slots[2];
        f32                   gain[2]{0.f, 0.f};
        f32                   target{0.f}; /* of the active slot */
        u32                   active{0};
        blam::tagref_t const* ref{nullptr};
        bool                  initialized{false};
        bool                  enabled{true};
        /* The bass control, every source's third send */
        std::shared_ptr<oaf::effect_slot_t> bass_slot;
    } environment;

    Vecf3 listener_pos{};
    bool  has_listener{false};
    bool  occlusion_enabled{true};
    bool  portal_routing{true};
    bool  occlusion_gain_only{false}; /* the no-EFX path, for tuning */
    bool  occlusion_efx_applied{false};

    /* Ways round are searched for a few sounds a frame */
    static constexpr u32 routes_per_frame = compile_info::low_memory ? 1 : 8;
    /* Frames between a sound's traces to the listener */
    static constexpr u32 trace_every = compile_info::low_memory ? 4 : 1;
    u32                  m_trace_no{0};
    u32                  m_routes_left{0};

    /* Occlusion response, tunable from the Sound panel. Cuts are what is
     * lost when every ray is blocked; curve > 1 keeps partial blocking
     * (around a corner) mild while fully enclosed sounds drop hard */
    struct occlusion_tuning_t
    {
        f32 dry_gain{0.65f};
        f32 dry_hf{0.9f};
        f32 wet_gain{0.7f}; /* reverb send, only near full occlusion */
        f32 gain_only{0.75f};
        f32 curve{2.f};
        /* Neither is in the tags (snde room rolloff applies on top), so
         * both default to off. Air absorption is per meter, ~3m/unit */
        f32 room_rolloff{0.f};
        f32 air_absorption{0.f};
        /* Seconds, for occlusion and the routed position */
        f32 smoothing{0.3f};
        /* Units, how much longer a portal's way may be and still pull */
        f32 portal_spread{2.f};

        bool operator==(occlusion_tuning_t const&) const = default;
    } occlusion_tuning, occlusion_tuning_applied;

    std::map<u64, sound_unit_t> active_sounds;
    std::set<libc_types::u32>   unplayable; /*!< Tags with nothing to play, this map */
    std::map<u64, sound_unit_t> fading_sounds;
    u64                         next_fade_id{0x8000000000000000ULL};

    std::vector<sound_unit_t> singleshot_sounds;

    /* sound_class_set_gain, per snd! class, eased toward the target */
    struct class_gain_t
    {
        f32 now{1.f};
        f32 target{1.f};
        f32 rate{0.f}; /* per second */
    };
    std::array<class_gain_t, 64> class_gains{};

    f32 class_gain(u16 sound_class) const
    {
        return sound_class < class_gains.size() ? class_gains[sound_class].now : 1.f;
    }

    void ease_class_gains(f32 dt)
    {
        u64 changed = 0;
        for(u32 c = 0; c < class_gains.size(); c++)
        {
            auto& g = class_gains[c];
            if(g.now == g.target)
                continue;
            f32 const step = g.rate * dt;
            g.now = std::abs(g.target - g.now) <= step ? g.target : g.now + std::copysign(step, g.target - g.now);
            changed |= u64(1) << c;
        }
        if(!changed)
            return;
        auto refresh = [this, changed](sound_unit_t& unit) {
            for(auto& track : unit.tracks)
                if(track.sound_class < 64 && (changed >> track.sound_class & 1u) && track.source)
                    set_gain(unit, track, track.base_gain);
        };
        for(auto& [id, unit] : active_sounds)
            refresh(unit);
        for(auto& [id, unit] : fading_sounds)
            refresh(unit);
        for(auto& unit : singleshot_sounds)
            refresh(unit);
    }

    std::vector<std::shared_ptr<oaf::buffer_t>> buffers;
    std::vector<std::shared_ptr<oaf::source_t>> sources;

    struct voice_synth_t
    {
        char voice[10]   = {"KR"};
        char backend[10] = {"melo"};
        char phrase[128] = {"Pee pee poo poo"};
    } voice;

    u32 stat_bg_total{0};    /* cluster changes seen                       */
    u32 stat_bg_with_snd{0}; /* ...of which resolved to a non-null sound   */
    u32 stat_started{0};     /* sound_units actually inserted as active   */
    u32 stat_replayed{0};    /* queued events replayed after load         */
    u32 stat_unheard{0};     /* one-shots dropped as out of earshot       */
    /* wu a one-shot may start beyond its reach and still be kept, for a
     * listener coming closer while it plays */
    static constexpr f32 unheard_margin = 2.f;

    BSPItem const* pending_bsp{nullptr};
    u32            pending_cluster{std::numeric_limits<u32>::max()};
    bool           has_pending_cluster{false};

    bool              first_frame{true};
    compo::time_point last_t{};

    struct queued_event_t
    {
        SoundEvent event;
        std::variant<
            std::monostate,
            LoopSoundEvent,
            PlaySoundEvent,
            BackgroundSoundTransitionEvent,
            UpdateSoundEvent,
            ClassGainEvent>
            data{};
    };

    /*! Raised before the sound assets were there, replayed once they are */
    std::vector<queued_event_t> queued_events;

    /*! Raised on another thread, handed over at the next frame hook */
    std::vector<queued_event_t> inbox;
    std::mutex                  inbox_lock;

    /* Push current sound.volume to every OAF source as gain.
     * Called every frame so fades are smooth regardless of buffer queue state.
     */
    void apply_volume(sound_unit_t& sound, SoundItem const& item)
    {
        for(auto i : stl_types::range<size_t>(item.tracks.size()))
        {
            auto const& track = item.tracks.at(i);
            auto&       meta  = sound.tracks.at(i);

            auto props_it = track.props.find(meta.active.role);
            if(props_it == track.props.end())
                continue;
            auto const& props = props_it->second;

            auto bufs_it = track.buffers.find(meta.active.role);
            if(bufs_it == track.buffers.end() ||
               meta.active.pitch >= bufs_it->second.size())
                continue;
            auto const& pitch = bufs_it->second.at(meta.active.pitch);
            if(pitch.permutations.empty() ||
               meta.active.permutation >= pitch.permutations.size())
                continue;

            f32 perm_gain = pitch.permutations[meta.active.permutation].gain;
            set_gain(
                sound,
                meta,
                props.gain_modifier * perm_gain * sound.volume *
                    sound.gain_scale);
        }
    }

    static bool is_music(SoundItem const& item)
    {
        return std::any_of(item.tracks.begin(), item.tracks.end(), [](auto const& track) {
            return std::any_of(track.props.begin(), track.props.end(), [](auto const& kv) {
                return kv.second.music;
            });
        });
    }

    /* What is left queued of a sound plays to its end */
    template<typename Map>
    void play_out(Map& from, u64 id)
    {
        auto it = from.find(id);
        if(it == from.end())
            return;
        it->second.queued_all = true;
        singleshot_sounds.push_back(std::move(it->second));
        from.erase(it);
    }

    /* A looping sound stops as its tag says: fading out, or on to its
     * end piece, else at once */
    void stop(u64 id)
    {
        auto it = active_sounds.find(id);
        if(it == active_sounds.end())
            return;
        auto&            unit = it->second;
        SoundItem const& item = (*sound_cache.find(unit.index)).second;
        using role_t          = SoundItem::role_t;
        using track_flags     = blam::sound::track_t;
        blam::sound::track_t const* first = item.tracks.empty() ? nullptr : item.tracks[0].track;
        if(first && (first->flags & track_flags::fade_out_at_stop) && first->fade_out_duration > 0.f)
        {
            unit.fade_rate  = -unit.volume / first->fade_out_duration;
            unit.fading_in  = false;
            unit.fading_out = true;
        } else
        {
            bool ends = false;
            for(auto i : stl_types::range<size_t>(item.tracks.size()))
            {
                auto const& buffers = item.tracks[i].buffers;
                role_t const end    = unit.alternate && buffers.contains(role_t::alt_end) ? role_t::alt_end
                                                                                       : role_t::end;
                if(!buffers.contains(end))
                    continue;
                auto& meta  = unit.tracks[i].active;
                meta        = {.role = end, .pitch = meta.pitch};
                ends        = true;
            }
            if(!ends)
            {
                active_sounds.erase(it);
                return;
            }
            unit.fade_rate = 0.f;
            unit.fading_in = false;
        }
        fading_sounds[next_fade_id++] = std::move(unit);
        active_sounds.erase(it);
    }

    /* The loop a track plays next: its alternate while the sound is set to
     * it and the track has one */
    static SoundItem::role_t looped(sound_unit_t const& sound, SoundItem::track_t const& track)
    {
        return sound.alternate && track.buffers.contains(SoundItem::role_t::alt_loop)
                   ? SoundItem::role_t::alt_loop
                   : SoundItem::role_t::loop;
    }

    /* Returns true if the sound played to a non-looping end and should be
     * removed.  Applies effective_volume as the OAF source gain multiplier. */
    bool update_sound_tracks(
        sound_unit_t& sound, SoundItem const& item, f32 effective_volume)
    {
        using role_t  = SoundItem::role_t;
        bool any_done = false;
        for(auto i : stl_types::range<size_t>(item.tracks.size()))
        {
            auto const& track = item.tracks.at(i);
            auto&       meta  = sound.tracks.at(i);

            if(meta.source && meta.queued_bufs.size() >= 4)
            {
                auto [queued, processed] = meta.source->buffer_queue();
                if(queued >= 4 && processed == 0)
                    continue;
                /* The source may hold played buffers this track never queued */
                if(processed > 0)
                    meta.source->unqueue_processed(processed);
                for(u32 n = 0; n < processed && !meta.queued_bufs.empty(); n++)
                    meta.queued_bufs.pop_front();
            }

            auto props_it = track.props.find(meta.active.role);
            auto bufs_it  = track.buffers.find(meta.active.role);
            if(props_it == track.props.end() ||
               bufs_it == track.buffers.end())
                continue;
            auto const& props = props_it->second;
            auto const& bufs  = bufs_it->second;

            // TODO: Figure out pitch variation
            // Just use natural for now
            if(meta.active.pitch >= bufs.size())
                continue;
            auto const& pitch = bufs.at(meta.active.pitch);
            if(pitch.permutations.empty() ||
               meta.active.permutation >= pitch.permutations.size())
                continue;
            auto const& current_buf =
                pitch.permutations.at(meta.active.permutation);

            if(!meta.source || !current_buf.buffer)
                continue;

            // TODO: If memory is tight, stream audio here instead of preloading
            // cDebug(
            //     "Queueing sound={} perm=#{}",
            //     tag->to_name().to_string(heap),
            //     meta.active.permutation);
            meta.source->queue(*current_buf.buffer);
            set_gain(
                sound,
                meta,
                props.gain_modifier * current_buf.gain * effective_volume);
            meta.queued_bufs.push_back(current_buf.buffer);

            bool looping         = item.looping;
            bool eos_permutation = current_buf.next == -1;

            if(looping && eos_permutation)
            {
                switch(meta.active.role)
                {
                case role_t::start:
                    meta.active.role        = looped(sound, track);
                    meta.active.permutation = 0;
                    break;
                case role_t::loop:
                    /* Turned to its alternate between rounds of the loop */
                    if(looped(sound, track) == role_t::alt_loop)
                    {
                        meta.active.role        = role_t::alt_loop;
                        meta.active.permutation = 0;
                        break;
                    }
                    // Check first which permutation group it's at
                    // In title theme this has three groups, so switch between them
                    meta.active.permutation_group ++;
                    if(meta.active.permutation_group < pitch.count)
                    {
                        // For now be dumb and simply advance
                        meta.active.permutation = meta.active.permutation_group;
                    } else
                    {
                        meta.active.permutation       = 0;
                        meta.active.permutation_group = 0;
                    }
                    break;
                case role_t::alt_loop:
                    meta.active.role        = looped(sound, track);
                    meta.active.permutation = 0;
                    break;
                case role_t::end:
                case role_t::alt_end:
                    any_done = true;
                    break;
                default:
                    // TODO: Figure out when to play end
                    break;
                }
            } else if(eos_permutation)
            {
                any_done = true;
            } else
            {
                meta.active.permutation = static_cast<u32>(current_buf.next);
            }
        }
        return any_done;
    }

    void update_singleshot_sound(sound_unit_t& sound)
    {
        if(sound.queued_all)
        {
            bool playing = false;
            for(auto& meta : sound.tracks)
            {
                if(!meta.source)
                    continue;
                auto [queued, processed] = meta.source->buffer_queue();
                playing = playing || processed < queued;
            }
            sound.finished = !playing;
            return;
        }
        sound.queued_all = true;

        SoundItem const& item = (*sound_cache.find(sound.index)).second;
        for(auto i : stl_types::range<size_t>(item.tracks.size()))
        {
            auto const& track = item.tracks.at(i);
            auto&       meta  = sound.tracks.at(i);

            auto props_it = track.props.find(meta.active.role);
            auto bufs_it  = track.buffers.find(meta.active.role);
            if(!meta.source || props_it == track.props.end() ||
               bufs_it == track.buffers.end())
                continue;
            auto const& props = props_it->second;
            auto const& bufs  = bufs_it->second;

            if(meta.active.pitch >= bufs.size())
                continue;
            auto const& pitch = bufs.at(meta.active.pitch);
            if(meta.active.permutation >= pitch.permutations.size())
                continue;

            set_gain(
                sound,
                meta,
                props.gain_modifier *
                    pitch.permutations.at(meta.active.permutation).gain * sound.gain_scale);

            /* The whole chain goes in at once, bounded in case it is cyclic */
            u32 perm = meta.active.permutation;
            for(auto _ : stl_types::range<size_t>(pitch.permutations.size()))
            {
                auto const& buf = pitch.permutations.at(perm);
                if(!buf.buffer)
                    break;
                meta.source->queue(*buf.buffer);
                meta.queued_bufs.push_back(buf.buffer);

                i16 next = buf.next;
                if(next < 0 ||
                   static_cast<u32>(next) >= pitch.permutations.size())
                    break;
                perm = static_cast<u32>(next);
            }
        }
    }

    /*! Copy an event's payload so it survives the trip to this thread */
    static queued_event_t capture(SoundEvent const& ev, libc_types::c_ptr data)
    {
        queued_event_t out{.event = ev};

        if(!data)
            return out;

        switch(ev.type)
        {
        case SoundEvent::loop_sound:
            out.data = *reinterpret_cast<LoopSoundEvent const*>(data);
            break;
        case SoundEvent::play_sound:
            out.data = *reinterpret_cast<PlaySoundEvent const*>(data);
            break;
        case SoundEvent::background_sound_transition:
            out.data =
                *reinterpret_cast<BackgroundSoundTransitionEvent const*>(data);
            break;
        case SoundEvent::update_sound:
            out.data = *reinterpret_cast<UpdateSoundEvent const*>(data);
            break;
        case SoundEvent::class_gain:
            out.data = *reinterpret_cast<ClassGainEvent const*>(data);
            break;
        default:
            break;
        }

        return out;
    }

    void deliver(queued_event_t& queued)
    {
        std::visit(
            [this, &queued](auto& payload) {
                using payload_t = std::decay_t<decltype(payload)>;
                if constexpr(std::is_same_v<payload_t, std::monostate>)
                    process(queued.event, nullptr);
                else
                    process(queued.event, &payload);
            },
            queued.data);
    }

    virtual void inject(SoundEvent& ev, libc_types::c_ptr data) final
    {
        std::lock_guard _(inbox_lock);
        inbox.push_back(capture(ev, data));
    }

    void drain_inbox()
    {
        std::vector<queued_event_t> incoming;
        {
            std::lock_guard _(inbox_lock);
            incoming.swap(inbox);
        }

        for(auto& queued : incoming)
            deliver(queued);
    }

    void start_restricted(Proxy& p, compo::time_point const& t)
    {
        init_environment();
        cluster_events->poll();
        drain_inbox();

        SoundPreferences const* sound_pref{};
        p.subsystem(sound_pref);
        snd.listener().template set_property<oaf::listener_property::gain>(
            sound_pref->master_volume);
        m_cut_lines = sound_pref->cut_lines;
        if(m_bass != sound_pref->bass || m_treble != sound_pref->treble)
            set_tone(sound_pref->bass, sound_pref->treble);
        if(m_mix != sound_pref->mix)
        {
            m_mix = sound_pref->mix;
            for(auto& [_, unit] : active_sounds)
                for(auto& track : unit.tracks)
                    if(track.source)
                        set_gain(unit, track, track.base_gain);
        }
        if(std::exchange(m_output, sound_pref->output) != sound_pref->output)
            snd.set_output(sound_pref->output);

        f32 dt = 0.f;
        if(!first_frame)
            dt = std::chrono::duration<f32>(t - last_t).count();
        first_frame = false;
        last_t      = t;

        if(!queued_events.empty() &&
           loading->loaded_sounds == LoadingStatus::loaded)
        {
            stat_replayed += static_cast<u32>(queued_events.size());

            /* Replaying can re-queue, so hand over the list first */
            std::vector<queued_event_t> replay;
            replay.swap(queued_events);

            for(queued_event_t& event : replay)
                deliver(event);
        }

        if(has_pending_cluster && loading->loaded_map == LoadingStatus::loaded &&
           loading->loaded_sounds == LoadingStatus::loaded)
            apply_pending_cluster(p.template subsystem<BSPCache<Ver>>());
        update_environment(dt);
        update_occlusion(p, dt);
        ease_class_gains(dt);

        std::vector<u64> finished;
        for(auto& [id, sound] : active_sounds)
        {
            SoundItem const& item = (*sound_cache.find(sound.index)).second;
            if(sound.fading_in)
            {
                sound.volume =
                    std::min(1.f, sound.volume + sound.fade_rate * dt);
                apply_volume(sound, item);
                if(sound.volume >= 1.f)
                    sound.fading_in = false;
            }
            if(update_sound_tracks(
                   sound, item, sound.volume * sound.gain_scale))
                finished.push_back(id);
        }
        for(auto id : finished)
            play_out(active_sounds, id);
        for(auto& [id, sound] : active_sounds)
            play_details(sound, dt);

        std::vector<u64> fading_finished, fading_ended;
        for(auto& [id, sound] : fading_sounds)
        {
            SoundItem const& item = (*sound_cache.find(sound.index)).second;
            sound.volume = std::max(0.f, sound.volume + sound.fade_rate * dt);
            apply_volume(sound, item);
            bool const ended = update_sound_tracks(sound, item, sound.volume);
            if(sound.volume <= 0.f)
                fading_finished.push_back(id);
            else if(ended)
                fading_ended.push_back(id);
        }
        for(auto id : fading_ended)
            play_out(fading_sounds, id);
        for(auto id : fading_finished)
            fading_sounds.erase(id);

        for(auto& sound : singleshot_sounds)
        {
            update_singleshot_sound(sound);
        }
        auto num_cleared = std::erase_if(singleshot_sounds, [](sound_unit_t const& unit) {
            return unit.finished;
        });

        for(auto const player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto const [info, cam] = player.components();
            if(info.seat_idx != 0)
                continue;
            auto const& cached   = cam.camera_.cached;
            auto&       listener = snd.listener();
            /* Cutscenes are heard from where they are seen */
            listener_pos = cam.cinematic ? cam.drawn_eye : cam.seen_from();
            has_listener = true;
            listener.template set_property<oaf::listener_property::position>(
                listener_pos);
            listener.template set_property<oaf::listener_property::orientation>(
                cam.cinematic ? glm::mat3(view_rotation(cam))
                              : glm::transpose(glm::mat3(
                                    cached.right, cached.up, -cached.forward)));
        }
    }

    /* This map's own reference to a sound. One raised just before a map
     * switch names the old map's tag, its name somewhere in the old data */
    std::optional<blam::tagref_t> current(blam::tagref_t const& ref)
    {
        auto it = index.find(ref.tag_id);
        if(it == index.end() || !(*it).valid() ||
           !((*it).matches(blam::tag_class_t::snd) ||
             (*it).matches(blam::tag_class_t::lsnd)))
            return std::nullopt;
        return (*it).as_ref();
    }

    sound_unit_t make_sound_unit(
        blam::tagref_t const& requested, LoopSoundEvent::usage_t usage)
    {
        auto const found = current(requested);
        if(!found)
            return {};
        blam::tagref_t const& tagref = *found;
        if(unplayable.contains(tagref.tag_id.value()))
            return {};
        auto sound = sound_cache.predict(tagref);
        if(!sound.valid())
        {
            unplayable.insert(tagref.tag_id.value());
            cWarning("Tried to load sound, failed: {}", index.name_of(tagref));
            return {};
        }
        auto unit   = make_unit(sound, usage);
        unit.source = tagref;
        return unit;
    }

    /*! A sound another game's loader registered under `key` */
    sound_unit_t make_external_unit(u64 key, LoopSoundEvent::usage_t usage)
    {
        auto sound = sound_cache.external(key);
        if(!sound.valid())
            return {};
        auto unit     = make_unit(sound, usage);
        unit.external = key;
        return unit;
    }

    sound_unit_t make_unit(generation_idx_t sound, LoopSoundEvent::usage_t usage)
    {
        SoundItem const& item  = (*sound_cache.find(sound)).second;
        auto select_first_role = [](SoundItem::track_t const& track) {
            if(track.buffers.contains(SoundItem::role_t::start))
                return SoundItem::role_t::start;
            /* Plain snd! tags only have a main track */
            if(track.buffers.contains(SoundItem::role_t::main))
                return SoundItem::role_t::main;
            return SoundItem::role_t::loop;
        };
        std::vector<sound_unit_t::track_t> tracks;
        for(auto const& track : item.tracks)
        {
            auto& meta = tracks.emplace_back(
                sound_unit_t::track_t{
                    .active = {.role = select_first_role(track)},
                    .source = snd.alloc_source(),
                });
            /* A one-shot plays one of its permutations, picked at random
             * by their skip fractions (1 = never, how cut lines are kept in
             * the tags); each chains through its own pieces to the end */
            if(!item.looping_sound && !item.looping)
                if(auto bufs = track.buffers.find(meta.active.role);
                   bufs != track.buffers.end() && !bufs->second.empty())
                {
                    auto const& perms = bufs->second.front().permutations;
                    u32 const   count = std::min<u32>(bufs->second.front().count, perms.size());
                    if(count > 1)
                    {
                        std::vector<f32> weights(count, 1.f);
                        if(!m_cut_lines)
                            for(u32 i = 0; i < count; i++)
                                if(perms[i].permutation)
                                    weights[i] = std::clamp(1.f - perms[i].permutation->skip_fraction, 0.f, 1.f);
                        if(std::all_of(weights.begin(), weights.end(), [](f32 w) { return w <= 0.f; }))
                            std::fill(weights.begin(), weights.end(), 1.f);
                        u32 const pick = std::discrete_distribution<u32>(weights.begin(), weights.end())(
                            m_permutation_rng);
                        meta.active.permutation_group = pick;
                        meta.active.permutation       = pick;
                    }
                }
            auto props_it = track.props.find(meta.active.role);
            if(props_it == track.props.end())
                continue;
            auto const& props = props_it->second;
            meta.sound_class  = props.sound_class;
            /* Music is mixed already, panning and HRTF only colour it */
            if(props.music)
                meta.source->set_direct_channels(true);
            f32 const min_distance = props.min_distance;
            f32 const max_distance = props.max_distance;
            if(min_distance <= 0.f)
                continue;
            /* DirectSound 3D: full volume inside min distance, inverse
             * rolloff past it, nothing past max distance */
            meta.source->template set_property<
                oaf::source_property::reference_distance>(min_distance);
            meta.source->template set_property<
                oaf::source_property::rolloff_factor>(1.f);
            meta.max_distance = max_distance;
        }
        sound_unit_t unit{
            .index  = sound,
            .tracks = std::move(tracks),
            .usage  = usage,
        };
        if(m_bass != 0.f || m_treble != 0.f)
            apply_filters(unit);
        return unit;
    }

    std::minstd_rand m_permutation_rng{std::random_device{}()};
    bool m_cut_lines{false}; /*!< SoundPreferences::cut_lines, as of this frame */
    f32  m_bass{0.f}, m_treble{0.f}; /*!< The same for the tone, dB */
    std::array<f32, SoundPreferences::mix_count> m_mix{}; /*!< SoundPreferences::mix, dB */

    /* The player's own weapons play at the listener, others' are placed */
    static SoundPreferences::mix_t mix_of(sound_unit_t const& unit, u16 sound_class)
    {
        using t = blam::sound::sound::type_t;
        using m = SoundPreferences::mix_t;
        switch(sound_class)
        {
        case t::weapon_fire: case t::weapon_ready: case t::weapon_reload: case t::weapon_empty:
        case t::weapon_charge: case t::weapon_overheat: case t::weapon_idle:
            return unit.position ? m::weapons : m::first_person;
        case t::projectile_impact: case t::projectile_detonation: case t::object_impacts:
        case t::particle_impacts: case t::slow_particle_impacts:
            return m::impacts;
        case t::vehicle_collision: case t::vehicle_engine:
            return m::vehicles;
        case t::unit_footsteps:
            return m::footsteps;
        case t::unit_dialog: case t::scripted_dialog_player: case t::scripted_dialog_other:
        case t::scripted_dialog_force_unspatialized:
            return m::dialogue;
        case t::device_door: case t::device_force_field: case t::device_machinery: case t::device_nature:
        case t::device_computers:
            return m::devices;
        case t::ambient_nature: case t::ambient_machinery: case t::ambient_computers:
            return m::ambience;
        case t::music:
            return m::music;
        default:
            return m::other;
        }
    }

    f32 mix_gain(sound_unit_t const& unit, sound_unit_t::track_t const& meta) const
    {
        f32 const db = m_mix[mix_of(unit, meta.sound_class)];
        return db == 0.f ? 1.f : glm::pow(10.f, db / 20.f);
    }
    /* What the device was opened for, see oaf::api::load */
    semantic::concepts::sound::output_mode_t m_output{semantic::concepts::sound::output_mode_t::headphones};

    f32 random_in(Vecf2 bounds)
    {
        if(bounds.y <= bounds.x)
            return bounds.x;
        return std::uniform_real_distribution<f32>(bounds.x, bounds.y)(m_permutation_rng);
    }

    /* A loop's details, each at its own random period, somewhere around the
     * loop, or around the listener for one heard everywhere */
    void play_details(sound_unit_t& sound, f32 dt)
    {
        SoundItem const& item = (*sound_cache.find(sound.index)).second;
        if(item.details.empty() || sound.fading_out)
            return;
        if(sound.detail_timers.size() != item.details.size())
        {
            sound.detail_timers.resize(item.details.size());
            for(auto i : stl_types::range<size_t>(item.details.size()))
                sound.detail_timers[i] = random_in(item.details[i].period);
        }
        for(auto i : stl_types::range<size_t>(item.details.size()))
        {
            auto const& detail = item.details[i];
            if((sound.detail_timers[i] -= dt) > 0.f)
                continue;
            sound.detail_timers[i] = std::max(random_in(detail.period), 0.5f);
            auto unit = make_external_unit(detail.external, LoopSoundEvent::usage_t::general);
            if(!unit.index.valid())
                continue;
            f32 const   yaw = random_in(detail.yaw), pitch = random_in(detail.pitch);
            Vecf3 const offset = random_in(detail.distance) *
                                 Vecf3(std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw),
                                       std::sin(pitch));
            bool const relative = !sound.position;
            /* Listener space faces -Z with +Y up */
            Vecf3 const at = relative ? Vecf3(offset.y, offset.z, -offset.x) : *sound.position + offset;
            unit.gain_scale = detail.gain * sound.volume * sound.gain_scale;
            for(auto& track : unit.tracks)
            {
                track.source->template set_property<oaf::source_property::relative>(relative);
                track.source->template set_property<oaf::source_property::position>(at);
                track.source->spatialize_as(oaf::source_t::always);
            }
            if(!relative)
            {
                unit.position         = at;
                unit.position_applied = at;
                attach_environment(unit);
            }
            singleshot_sounds.push_back(std::move(unit));
        }
    }

    static constexpr u64 background_entity = 0;
    /* Menu music has no cluster, so cluster changes must not replace it */
    static constexpr u64 title_entity = 0x7fffffffffffffffULL;

    static blam::tagref_t const* resolve_bg_sound(
        BSPItem const* bsp, u32 cluster)
    {
        if(!bsp || cluster >= bsp->clusters.size())
            return nullptr;
        i16 bg_idx = bsp->clusters[cluster].cluster->background_sound;
        if(bg_idx >= 0 &&
           static_cast<u32>(bg_idx) < bsp->bg_sound_palette.size() &&
           bsp->bg_sound_palette[bg_idx])
            return &static_cast<blam::tagref_t const&>(
                bsp->bg_sound_palette[bg_idx]->bg_sound);
        return nullptr;
    }

    void transition_background(
        blam::tagref_t const* sound,
        blam::tag_t const* sound_tag = nullptr,
        u64                external  = 0)
    {
        blam::tagref_t tmp{};
        u64            slot = background_entity;
        if(sound_tag)
        {
            // Synthesize a fake tagref_t
            // Hopefully only needed for the title track?
            tmp   = sound_tag->as_ref();
            sound = &tmp;
            slot  = title_entity;
        }
        if(sound)
            cDebug("Background music transition: {}", index.name_of(*sound));
        else if(external)
            cDebug("Background sound transition: {:#x}", external);
        else
            cDebug("Clearing background music");
        auto it = active_sounds.find(slot);
        if(it != active_sounds.end())
        {
            if(sound && it->second.source.tag_id == sound->tag_id)
                return;
            if(external && it->second.external == external)
                return;
            // TODO: If the sound has an end part, play that instead
            it->second.fade_rate          = -1.f / 2.f; /* 2s fade out */
            it->second.fading_out         = true;
            fading_sounds[next_fade_id++] = std::move(it->second);
            active_sounds.erase(it);
        }
        if(sound || external)
        {
            auto unit = sound ? make_sound_unit(*sound, LoopSoundEvent::usage_t::background_track)
                              : make_external_unit(external, LoopSoundEvent::usage_t::background_track);
            unit.fade_rate = 1.f / 2.f;
            unit.fading_in = true;
            unit.volume    = 0.f;
            if(unit.index.valid())
            {
                stat_started++;
                active_sounds[slot] = std::move(unit);
            }
        }
    }

    /* Applied once loaded, from start_restricted */
    void on_cluster_changed(BSPItem const* bsp, u32 cluster)
    {
        pending_bsp         = bsp;
        pending_cluster     = cluster;
        has_pending_cluster = true;
        stat_bg_total++;
    }

    void apply_pending_cluster(BSPCache<Ver> const& cache)
    {
        if(!has_pending_cluster)
            return;
        has_pending_cluster = false;
        /* A change from before a map switch names a BSP that is gone */
        bool const live = std::any_of(
            cache.m_cache.begin(), cache.m_cache.end(), [this](auto const& entry) {
                return &entry.second == pending_bsp && entry.second.valid();
            });
        if(!live)
            return;
        auto* sound         = resolve_bg_sound(pending_bsp, pending_cluster);
        if(sound)
            stat_bg_with_snd++;
        transition_background(sound);
        transition_environment(
            resolve_sound_env(pending_bsp, pending_cluster));
    }

    static blam::tagref_t const* resolve_sound_env(
        BSPItem const* bsp, u32 cluster)
    {
        if(!bsp || cluster >= bsp->clusters.size())
            return nullptr;
        i16 env_idx = bsp->clusters[cluster].cluster->sound_env;
        if(env_idx < 0 ||
           static_cast<u32>(env_idx) >= bsp->sound_env_palette.size() ||
           !bsp->sound_env_palette[env_idx])
            return nullptr;
        return &static_cast<blam::tagref_t const&>(
            bsp->sound_env_palette[env_idx]->environment);
    }

    void init_environment()
    {
        auto& env = environment;
        if(env.initialized)
            return;
        env.initialized = true;
        for(auto& slot : env.slots)
        {
            slot = snd.alloc_effect_slot();
            if(!slot)
                return;
            slot->set_gain(0.f);
        }
    }

    void set_tone(f32 bass, f32 treble)
    {
        m_bass     = bass;
        m_treble   = treble;
        auto& slot = environment.bass_slot;
        if(!slot && bass > 0.f && snd.features().efx_sends >= 3)
            if(slot = snd.alloc_effect_slot(); slot)
                slot->set_bass();
        if(slot)
            slot->set_gain((glm::pow(10.f, bass / 20.f) - 1.f) / oaf::effect_slot_t::bass_boost);
        for(auto* sounds : {&active_sounds, &fading_sounds})
            for(auto& [id, unit] : *sounds)
                apply_filters(unit);
        for(auto& unit : singleshot_sounds)
            apply_filters(unit);
    }

    /* Occlusion and the tone controls on each track's way out. A source
     * takes a filter's values as it is set, so it is set again each time */
    void apply_filters(sound_unit_t& unit)
    {
        if(!snd.features().efx)
            return;
        auto const& tune      = occlusion_tuning;
        f32 const   occlusion = occlusion_uses_efx() ? unit.occlusion : 0.f;
        f32 const   dry       = 1.f - tune.dry_gain * std::pow(occlusion, tune.curve);
        f32 const   hf        = (1.f - tune.dry_hf * occlusion) * glm::pow(10.f, m_treble / 20.f);
        /* The reverb only goes once the sound is properly enclosed */
        f32 const   wet       = std::pow(occlusion, tune.curve * 2.f);
        auto const& bass      = environment.bass_slot;
        for(auto& track : unit.tracks)
        {
            if(!track.filter)
                track.filter = snd.alloc_filter();
            if(!track.filter)
                continue;
            track.filter->set_lowpass(dry, hf);
            track.source->set_direct_filter(track.filter.get());
            if(bass)
                track.source->set_send(2, m_bass > 0.f ? bass.get() : nullptr, track.filter.get());
            if(!unit.has_sends)
                continue;
            if(!track.send_filter)
                track.send_filter = snd.alloc_filter();
            track.send_filter->set_lowpass(
                1.f - tune.wet_gain * wet, 1.f - tune.dry_hf * wet);
            for(u32 i : {0u, 1u})
                track.source->set_send(i, environment.slots[i].get(), track.send_filter.get());
        }
    }

    void transition_environment(blam::tagref_t const* ref)
    {
        auto& env = environment;
        if(!env.slots[0] || !env.slots[1])
            return;
        if(ref == env.ref || (ref && env.ref && ref->tag_id == env.ref->tag_id))
            return;
        env.ref = ref;

        blam::sound::environment const* snde{nullptr};
        if(ref)
            if(auto data = index.template data<blam::sound::environment>(*ref))
                snde = data.value();

        /* The old environment fades out in the other slot */
        env.active ^= 1;
        env.target = snde ? 1.f : 0.f;
        if(snde)
            env.slots[env.active]->set_reverb(oaf::reverb_t{
                .density           = snde->density,
                .diffusion         = snde->diffusion,
                .gain              = snde->room_intensity,
                .gain_hf           = snde->room_intensity_hf,
                .decay_time        = snde->decay_time,
                .decay_hf_ratio    = snde->decay_hf_ratio,
                .reflections_gain  = snde->reflections_intensity,
                .reflections_delay = snde->reflections_delay,
                .late_reverb_gain  = snde->reverb_intensity,
                .late_reverb_delay = snde->reverb_delay,
                .room_rolloff      = snde->room_rolloff,
                .hf_reference      = snde->hf_reference,
            });
        if(ref)
            cDebug("Sound environment: {}", index.name_of(*ref));
        else
            cDebug("Sound environment: none");
    }

    void update_environment(f32 dt)
    {
        auto& env = environment;
        if(!env.slots[0] || !env.slots[1])
            return;
        constexpr f32 fade_rate = 1.f; /* per second */
        for(u32 i : {0u, 1u})
        {
            f32 target =
                (i == env.active && env.enabled) ? env.target : 0.f;
            f32 gain = env.gain[i];
            gain     = gain < target ? std::min(target, gain + fade_rate * dt)
                                     : std::max(target, gain - fade_rate * dt);
            if(gain == env.gain[i])
                continue;
            env.gain[i] = gain;
            env.slots[i]->set_gain(gain);
        }
    }

    bool occlusion_uses_efx() const
    {
        return snd.features().efx && !occlusion_gain_only;
    }

    /* Every gain write goes through here so the gain-only occlusion path
     * is not overwritten by fades and queueing */
    void set_gain(
        sound_unit_t const& unit, sound_unit_t::track_t& meta, f32 gain)
    {
        meta.base_gain     = gain;
        meta.range_applied = range_gain(unit, meta);
        f32 occlusion      = occlusion_uses_efx() ? 0.f : unit.occlusion;
        meta.source->template set_property<oaf::source_property::gain>(
            gain * meta.range_applied * class_gain(meta.sound_class) * mix_gain(unit, meta) *
            (1.f - occlusion_tuning.gain_only *
                       std::pow(occlusion, occlusion_tuning.curve)));
    }

    /* Past every track's max distance nothing of it is heard */
    bool out_of_range(sound_unit_t const& unit, f32 margin = 0.f) const
    {
        if(!unit.position || !has_listener || unit.tracks.empty())
            return false;
        f32 reach = 0.f;
        for(auto const& track : unit.tracks)
        {
            if(track.max_distance <= 0.f)
                return false;
            reach = std::max(reach, track.max_distance);
        }
        return glm::distance(*unit.position, listener_pos) > reach + margin;
    }

    /* Fades out over the last part of max distance instead of cutting */
    f32 range_gain(
        sound_unit_t const& unit, sound_unit_t::track_t const& meta) const
    {
        if(!unit.position || !has_listener || meta.max_distance <= 0.f)
            return 1.f;
        constexpr f32 fade_fraction = 0.2f;
        f32 const distance = glm::distance(unit.position_applied, listener_pos);
        return 1.f - glm::smoothstep(
                         meta.max_distance * (1.f - fade_fraction),
                         meta.max_distance,
                         distance);
    }

    /* The range fade follows the listener, not only gain writes */
    void apply_range(sound_unit_t& unit)
    {
        for(auto& track : unit.tracks)
        {
            f32 const range = range_gain(unit, track);
            if(std::abs(range - track.range_applied) > 0.005f)
                set_gain(unit, track, track.base_gain);
        }
    }

    static BSPItem const* active_bsp(BSPCache<Ver> const& cache)
    {
        for(auto const& [id, candidate] : cache.m_cache)
            if(candidate.valid() &&
               candidate.section_idx == cache.active_section)
                return &candidate;
        return nullptr;
    }

    /* Fraction of a ray fan that is blocked: the direct line, plus offsets
     * around both ends so edges and doorways give partial values */
    static f32 occlusion_fraction(
        BSPItem const& bsp, Vecf3 const& listener, Vecf3 const& source)
    {
        Vecf3 const to_source = source - listener;
        f32 const   distance  = glm::length(to_source);
        if(distance < 0.2f)
            return 0.f;
        Vecf3 const dir   = to_source / distance;
        Vecf3       right = glm::cross(dir, Vecf3{0.f, 0.f, 1.f});
        right = glm::dot(right, right) < 1e-4f ? Vecf3{1.f, 0.f, 0.f}
                                               : glm::normalize(right);
        Vecf3 const up = glm::cross(right, dir);

        constexpr f32 source_spread   = 0.3f; /* ~1m */
        constexpr f32 listener_spread = 0.15f;
        std::array<Vecf3, 4> const offsets{right, -right, up, -up};

        u32  blocked{0};
        u32  total{0};
        /* An end inside solid says nothing about the path between */
        auto open = [&](Vecf3 const& at) { return bsp.find_cluster_tree(at).has_value(); };
        auto cast = [&](Vecf3 const& from, Vecf3 const& to) {
            Vecf3 const span   = to - from;
            f32 const   length = glm::length(span);
            if(length < 0.2f)
                return;
            /* Stop short, sources tend to sit on a floor or in a wall */
            Vecf3 const end = from + span * ((length - 0.1f) / length);
            total++;
            if(bsp.raycast(from, end).has_value())
                blocked++;
        };
        bool const heard_open = open(listener), source_open = open(source);
        if(heard_open && source_open)
            cast(listener, source);
        if(heard_open)
            for(auto const& offset : offsets)
                if(Vecf3 const at = source + offset * source_spread; open(at))
                    cast(listener, at);
        if(source_open)
            for(auto const& offset : offsets)
                if(Vecf3 const at = listener + offset * listener_spread; open(at))
                    cast(at, source);

        return total ? static_cast<f32>(blocked) / static_cast<f32>(total)
                     : 0.f;
    }

    void apply_occlusion(sound_unit_t& unit)
    {
        if(std::abs(unit.occlusion - unit.occlusion_applied) < 0.005f)
            return;
        unit.occlusion_applied = unit.occlusion;
        bool const  efx       = occlusion_uses_efx();
        auto const& tune      = occlusion_tuning;
        apply_filters(unit);
        for(auto& track : unit.tracks)
        {
            if(efx)
            {
                track.source->template set_property<
                    oaf::source_property::room_rolloff_factor>(
                    tune.room_rolloff);
                track.source->template set_property<
                    oaf::source_property::air_absorption_factor>(
                    tune.air_absorption);
            }
            set_gain(unit, track, track.base_gain);
        }
    }

    static Vecf3 portal_normal(BSPItem::Portal const& portal)
    {
        Vecf3       normal{0.f};
        auto const& v = portal.vertices;
        for(size_t i = 0; i < v.size(); i++)
            normal += glm::cross(v[i], v[(i + 1) % v.size()]);
        return glm::length(normal) > 1e-6f ? glm::normalize(normal) : normal;
    }

    /* Where the way from the listener to next goes through the portal */
    static Vecf3 portal_crossing(
        blam::bsp::cluster_portal const&   portal,
        sound_unit_t::portal_cost_t const& entry,
        Vecf3 const&                       from)
    {
        Vecf3 const centroid = portal.centroid;
        Vecf3 const n        = entry.normal;
        if(glm::dot(n, n) < 0.5f)
            return centroid;
        f32 const from_side = glm::dot(from - centroid, n);
        f32 const next_side = glm::dot(entry.next - centroid, n);
        Vecf3     point     = from - n * from_side;
        if(from_side * next_side < 0.f)
            point =
                glm::mix(from, entry.next, from_side / (from_side - next_side));
        /* The bounding disk, a little generous at the polygon's corners */
        Vecf3 radial = point - centroid;
        radial -= n * glm::dot(radial, n);
        f32 const length = glm::length(radial);
        f32 const radius = portal.bound_radius;
        if(length > radius)
            radial *= radius / length;
        return centroid + radial;
    }

    /* Shortest walk from the sound to every portal, between centroids */
    static auto find_portal_costs(
        BSPItem const& bsp, u32 from, Vecf3 const& from_pos)
    {
        using portal_t = blam::bsp::cluster_portal;
        std::unordered_map<portal_t const*, sound_unit_t::portal_cost_t> costs;
        using node_t = std::pair<f32, portal_t const*>;
        std::priority_queue<node_t, std::vector<node_t>, std::greater<>> open;

        auto relax =
            [&](u32 cluster, f32 base, Vecf3 const& at, portal_t const* via) {
                for(auto const& portal : bsp.clusters[cluster].portals)
                {
                    f32 const next =
                        base + glm::distance(at, portal.data->centroid);
                    auto [it, fresh] = costs.try_emplace(portal.data);
                    if(!fresh && next >= it->second.cost)
                        continue;
                    it->second = {next, base, at, portal_normal(portal), via};
                    open.push({next, portal.data});
                }
            };
        if(from >= bsp.clusters.size())
            return costs;
        relax(from, 0.f, from_pos, nullptr);
        while(!open.empty())
        {
            auto [cost, portal] = open.top();
            open.pop();
            if(cost > costs[portal].cost)
                continue;
            for(i32 side : {portal->front_cluster, portal->back_cluster})
                if(side >= 0 && static_cast<size_t>(side) < bsp.clusters.size())
                    relax(
                        static_cast<u32>(side), cost, portal->centroid, portal);
        }
        return costs;
    }

    /* The sound's point if it is in a cluster, else a nearby one that is */
    static std::optional<Vecf3> find_open_position(
        BSPItem const& bsp, Vecf3 const& position)
    {
        if(bsp.find_cluster_tree(position))
            return position;
        std::array<Vecf3, 14> directions{};
        u32                   n{0};
        for(i32 axis = 0; axis < 3; axis++)
            for(f32 sign : {1.f, -1.f})
            {
                Vecf3 d{0.f};
                d[axis]         = sign;
                directions[n++] = d;
            }
        for(f32 x : {1.f, -1.f})
            for(f32 y : {1.f, -1.f})
                for(f32 z : {1.f, -1.f})
                    directions[n++] = glm::normalize(Vecf3{x, y, z});
        for(f32 radius : {0.1f, 0.25f, 0.5f, 1.f})
            for(auto const& d : directions)
                if(bsp.find_cluster_tree(position + d * radius))
                    return position + d * radius;
        return std::nullopt;
    }

    void update_route(sound_unit_t& unit, BSPItem const* bsp)
    {
        /* Moving sounds only rebuild once they have gone some way, further
         * where it is less of what the listener hears */
        if(unit.route_bsp == bsp &&
           glm::distance(unit.route_origin, *unit.position) <
               std::max(1.f, glm::distance(*unit.position, listener_pos) * .2f))
            return;
        /* Until its turn for a new one comes, the old way does */
        if(unit.route_bsp != bsp)
            unit.portal_costs.clear();
        unit.route_bsp    = bsp;
        unit.route_origin = *unit.position;
        unit.open_position =
            bsp ? find_open_position(*bsp, *unit.position) : std::nullopt;
        unit.cluster = unit.open_position
                           ? bsp->find_cluster_tree(*unit.open_position)
                           : std::nullopt;
        unit.costs_found = false;
    }

    /* Way out of the listener's cluster towards the sound. Portals that are
     * nearly as short pull too, so the direction never flips between them */
    std::optional<Vecf3> routed_position(
        sound_unit_t const& unit, BSPItem const& bsp, u32 listener) const
    {
        if(unit.portal_costs.empty() || !unit.cluster ||
           listener == *unit.cluster || listener >= bsp.clusters.size())
            return std::nullopt;
        auto const& portals = bsp.clusters[listener].portals;

        struct candidate_t
        {
            f32   total;
            Vecf3 crossing;
            Vecf3 next;
        };

        /* Each portal on the way is crossed where the line towards the
         * next one goes, so both sides of a portal agree on the length */
        auto candidate =
            [&](BSPItem::Portal const& portal) -> std::optional<candidate_t> {
            candidate_t result{0.f, {}, {}};
            Vecf3       at = listener_pos;
            Vecf3       end{};
            auto const* step = portal.data;
            for(u32 depth = 0; step; depth++)
            {
                auto it = unit.portal_costs.find(step);
                if(it == unit.portal_costs.end() || depth > 256)
                    return std::nullopt;
                Vecf3 const crossing = portal_crossing(*step, it->second, at);
                result.total += glm::distance(at, crossing);
                if(depth == 0)
                    result.crossing = crossing;
                if(depth == 1)
                    result.next = crossing;
                at   = crossing;
                end  = it->second.next;
                step = it->second.next_portal;
                if(depth == 0 && !step)
                    result.next = end;
            }
            result.total += glm::distance(at, end);
            return result;
        };
        f32 best = std::numeric_limits<f32>::max();
        for(auto const& portal : portals)
            if(auto c = candidate(portal))
                best = std::min(best, c->total);
        if(best == std::numeric_limits<f32>::max())
            return std::nullopt;

        f32 const spread = std::max(occlusion_tuning.portal_spread, 0.01f);
        Vecf3     direction{0.f};
        for(auto const& portal : portals)
        {
            auto c = candidate(portal);
            if(!c)
                continue;
            f32 const weight = std::exp(-(c->total - best) / spread);
            /* Close to a portal, listen through it to what comes after */
            f32 const   near  = glm::distance(listener_pos, c->crossing);
            Vecf3 const after = c->next - listener_pos;
            Vecf3       look =
                glm::length(after) > 1e-3f ? glm::normalize(after) : Vecf3{0.f};
            if(near > 1e-3f)
                look = glm::mix(
                    look,
                    (c->crossing - listener_pos) / near,
                    glm::smoothstep(0.f, 1.f, near));
            direction += look * weight;
        }
        if(glm::length(direction) < 1e-3f)
            return std::nullopt;
        return listener_pos + glm::normalize(direction) * best;
    }

    static Quatf rotation_between(Vecf3 const& from, Vecf3 const& to)
    {
        f32 const cos_angle = glm::dot(from, to);
        if(cos_angle < -0.9999f)
        {
            Vecf3 const other = std::abs(from.x) < 0.9f ? Vecf3{1.f, 0.f, 0.f}
                                                        : Vecf3{0.f, 1.f, 0.f};
            return glm::angleAxis(
                glm::pi<f32>(), glm::normalize(glm::cross(from, other)));
        }
        Vecf3 const axis = glm::cross(from, to);
        return glm::normalize(Quatf(1.f + cos_angle, axis.x, axis.y, axis.z));
    }

    /* Blend from the real position towards the route by how blocked the
     * direct path is, so a sound in plain view stays where it is */
    void apply_position(
        sound_unit_t&      unit,
        BSPItem const*     bsp,
        std::optional<u32> listener,
        f32                blend)
    {
        Vecf3 const real = *unit.position;
        Quatf       turn{1.f, 0.f, 0.f, 0.f};
        f32         extra{0.f};
        unit.route_distance = 0.f;
        std::optional<Vecf3> routed;
        /* In plain view the way round isn't used, so it isn't found */
        if(portal_routing && bsp && listener && has_listener && unit.occlusion > 1e-3f)
        {
            if(!unit.costs_found && m_routes_left > 0)
            {
                unit.costs_found = true;
                m_routes_left--;
                if(unit.cluster)
                    unit.portal_costs =
                        find_portal_costs(*bsp, *unit.cluster, *unit.open_position);
            }
            routed = routed_position(unit, *bsp, *listener);
        }
        Vecf3 const to_real   = real - listener_pos;
        f32 const   real_dist = glm::length(to_real);
        if(routed)
        {
            f32 const   weight     = unit.occlusion;
            Vecf3 const to_route   = *routed - listener_pos;
            f32 const   route_dist = glm::length(to_route);
            unit.route_distance    = route_dist;
            if(weight > 0.f && real_dist > 1e-3f && route_dist > 1e-3f)
            {
                Vecf3 const direction = glm::normalize(
                    glm::mix(
                        to_real / real_dist, to_route / route_dist, weight));
                turn  = rotation_between(to_real / real_dist, direction);
                extra = glm::mix(real_dist, route_dist, weight) - real_dist;
            }
        }
        /* Smoothed as a turn and a length, a lerped offset cuts corners */
        unit.route_turn = glm::slerp(unit.route_turn, turn, blend);
        unit.route_extra += (extra - unit.route_extra) * blend;
        Vecf3 const position =
            has_listener && real_dist > 1e-3f
                ? listener_pos + (unit.route_turn * (to_real / real_dist)) *
                                     (real_dist + unit.route_extra)
                : real;
        if(position == unit.position_applied)
            return;
        unit.position_applied = position;
        for(auto& track : unit.tracks)
            track.source->template set_property<oaf::source_property::position>(
                position);
    }

    void update_occlusion(Proxy& p, f32 dt)
    {
        m_routes_left = routes_per_frame;
        m_trace_no++;
        BSPCache<Ver> const* bsp_cache{};
        p.subsystem(bsp_cache);
        BSPItem const* bsp = bsp_cache ? active_bsp(*bsp_cache) : nullptr;
        std::optional<u32> const listener_cluster =
            bsp && has_listener ? bsp->find_cluster_tree(listener_pos)
                                : std::nullopt;
        /* Outside the level (flycam) everything would read as occluded */
        bool const trace = occlusion_enabled && listener_cluster.has_value();
        f32 const  blend =
            std::min(1.f, dt / std::max(occlusion_tuning.smoothing, 1e-3f));
        bool const reapply =
            occlusion_uses_efx() != occlusion_efx_applied ||
            !(occlusion_tuning == occlusion_tuning_applied);
        occlusion_efx_applied    = occlusion_uses_efx();
        occlusion_tuning_applied = occlusion_tuning;

        auto update = [&](sound_unit_t& unit) {
            if(!unit.position)
                return;
            /* Unheard: no trace or route until it is in reach */
            if(out_of_range(unit))
            {
                apply_range(unit);
                return;
            }
            update_route(unit, bsp);
            if(!trace)
                unit.occlusion_target = 0.f, unit.traced_at = 0;
            else if(!unit.traced_at || m_trace_no - unit.traced_at >= trace_every)
            {
                unit.occlusion_target = occlusion_fraction(
                    *bsp, listener_pos, unit.open_position.value_or(*unit.position));
                unit.traced_at = m_trace_no;
            }
            unit.occlusion += (unit.occlusion_target - unit.occlusion) * blend;
            if(reapply)
                unit.occlusion_applied = -1.f;
            apply_occlusion(unit);
            apply_position(unit, bsp, listener_cluster, blend);
            apply_range(unit);
        };
        for(auto& [id, unit] : active_sounds)
            update(unit);
        for(auto& [id, unit] : fading_sounds)
            update(unit);
        for(auto& unit : singleshot_sounds)
            update(unit);
    }

    /* Both slots get a send, the slot gains decide which one is heard */
    void attach_environment(sound_unit_t& unit)
    {
        auto& env = environment;
        if(!env.slots[0] || !env.slots[1])
            return;
        unit.has_sends = true;
        for(auto& track : unit.tracks)
            for(u32 i : {0u, 1u})
                track.source->set_send(i, env.slots[i].get());
    }

    virtual void process(SoundEvent& ev, libc_types::c_ptr data) final
    {
        /* Immediate regardless of loading state. */
        if(ev.type == SoundEvent::clear_all)
        {
            active_sounds.clear();
            fading_sounds.clear();
            singleshot_sounds.clear();
            unplayable.clear();
            queued_events.clear();
            class_gains = {};
            /* These point into the old map */
            environment.ref     = nullptr;
            environment.target  = 0.f;
            pending_bsp         = nullptr;
            has_pending_cluster = false;
            return;
        }
        if(ev.type == SoundEvent::stop_sound)
        {
            /* Or it plays once the sounds are in */
            std::erase_if(queued_events, [&ev](queued_event_t const& q) { return q.event.entity_id == ev.entity_id; });
            stop(ev.entity_id);
            return;
        }
        if(ev.type == SoundEvent::alternate)
        {
            if(auto it = active_sounds.find(ev.entity_id); it != active_sounds.end() && data)
                it->second.alternate = static_cast<AlternateSoundEvent const*>(data)->alternate;
            return;
        }
        if(ev.type == SoundEvent::class_gain)
        {
            if(!data)
                return;
            auto const& change = *static_cast<ClassGainEvent const*>(data);
            for(u32 c = 0; c < class_gains.size(); c++)
                if(change.classes >> c & 1u)
                {
                    auto& g  = class_gains[c];
                    g.target = change.gain;
                    g.rate   = change.seconds > 0.f ? std::abs(change.gain - g.now) / change.seconds
                                                    : std::numeric_limits<f32>::infinity();
                }
            return;
        }

        /* Queue events until sound assets are ready. */
        if(loading->loaded_sounds != LoadingStatus::loaded)
        {
            /* Nothing to move yet, and the next one supersedes it */
            if(ev.type == SoundEvent::update_sound)
                return;
            auto event = capture(ev, data);

            if(std::holds_alternative<std::monostate>(event.data))
                return;

            queued_events.push_back(std::move(event));
            return;
        }

        if(ev.type == SoundEvent::background_sound_transition)
        {
            auto const& trans =
                *reinterpret_cast<BackgroundSoundTransitionEvent const*>(data);
            transition_background(trans.sound, trans.sound_tag, trans.external);
            return;
        }

        if(ev.type == SoundEvent::loop_sound)
        {
            auto const& loop = reinterpret_cast<LoopSoundEvent const*>(data);
            auto        unit = loop->external ? make_external_unit(loop->external, loop->usage)
                                              : make_sound_unit(*loop->sound, loop->usage);
            if(loop->usage == LoopSoundEvent::usage_t::background_track)
            {
                unit.fade_rate = 1.f / 2.f;
                unit.fading_in = true;
                unit.volume    = 0.f;
            }
            if(unit.index.valid())
                active_sounds[ev.entity_id] = std::move(unit);
        }
        if(ev.type == SoundEvent::update_sound)
        {
            auto const* update = reinterpret_cast<UpdateSoundEvent const*>(data);
            auto        it     = active_sounds.find(ev.entity_id);
            if(it == active_sounds.end())
                return;
            auto& unit = it->second;
            if(unit.position)
                unit.position = update->position;
            unit.gain_scale   = update->gain;
            auto const& item = (*sound_cache.find(unit.index)).second;
            for(size_t i = 0; i < unit.tracks.size() && i < item.tracks.size(); i++)
            {
                auto& track = unit.tracks[i];
                if(!track.source)
                    continue;
                f32 pitch = update->pitch;
                if(auto snd = item.tracks[i].sounds.find(track.active.role);
                   update->scale >= 0.f && snd != item.tracks[i].sounds.end() && std::get<1>(snd->second))
                    pitch *= std::get<1>(snd->second)->scaled_pitch(update->scale);
                track.source->template set_property<oaf::source_property::pitch>(pitch);
            }
            apply_volume(unit, item);
            return;
        }
        if(ev.type == SoundEvent::play_sound)
        {
            auto const& play  = reinterpret_cast<PlaySoundEvent const*>(data);
            auto* ref = play->sound;
            blam::tagref_t ref_{};
            // When we want to use sounds not sourced by tagref
            if(play->sound_tag)
            {
                ref_ = play->sound_tag->as_ref();
                ref = &ref_;
            }
            if(!ref && !play->external)
            {
                cWarning("No ref for PlaySoundEvent");
                return;
            }
            if(play->looping)
            {
                /* Same entity again (BSP section reload) keeps it running */
                auto it = active_sounds.find(ev.entity_id);
                if(it != active_sounds.end() &&
                   (play->external ? it->second.external == play->external
                                   : it->second.source.tag_id == ref->tag_id))
                    return;
            }
            auto unit = play->external
                            ? make_external_unit(play->external, LoopSoundEvent::usage_t::general)
                            : make_sound_unit(*ref, LoopSoundEvent::usage_t::general);
            if(!unit.index.valid())
                return;
            for(auto& track : unit.tracks)
            {
                track.source->template set_property<
                    oaf::source_property::relative>(play->relative);
                track.source->template set_property<
                    oaf::source_property::position>(play->position);
                track.source->spatialize_as(oaf::source_t::always);
            }
            if(!play->relative)
            {
                unit.position         = play->position;
                unit.position_applied = play->position;
                attach_environment(unit);
            }
            /* A one-shot too far off to be heard by the time it ends */
            if(!play->looping && out_of_range(unit, unheard_margin))
            {
                stat_unheard++;
                return;
            }
            if(play->looping)
            {
                if(auto const* lsnd = (*sound_cache.find(unit.index)).second.looping_sound;
                   lsnd && (lsnd->flags & blam::sound::looping_sound::stops_music))
                {
                    std::vector<u64> music;
                    for(auto const& [id, other] : active_sounds)
                        if(id != ev.entity_id && other.usage == LoopSoundEvent::usage_t::general &&
                           is_music((*sound_cache.find(other.index)).second))
                            music.push_back(id);
                    for(u64 id : music)
                        stop(id);
                }
                active_sounds[ev.entity_id] = std::move(unit);
            } else
                singleshot_sounds.push_back(std::move(unit));
        }
    }
};

#if defined(FEATURE_ENABLE_ImGui)

using SoundUIManifest = compo::SubsystemManifest<
    empty_list_t,
    type_list_t<
        LoadingStatus,
        SoundPreferences,
        SoundSystem<halo_version>,
        SoundCache<halo_version>>,
    empty_list_t>;

struct SoundUISystem
    : compo::RestrictedSubsystem<SoundUISystem, SoundUIManifest>
{
    using type  = SoundUISystem;
    using Proxy = compo::proxy_of<SoundUIManifest>;

    SoundUISystem()
    {
        this->priority = 2048;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& p, compo::time_point const&)
    {
#if defined(FEATURE_ENABLE_ImGui)
        auto& sound_cache = p.subsystem<SoundCache<halo_version>>();
        auto& snd         = p.subsystem<SoundSystem<halo_version>>();
        auto& loading     = p.subsystem<LoadingStatus>();

        if(loading.loading)
            return;

        if(debug_windows_hidden)
            return;
        if(ImGui::Begin("Sound"))
        {
            if(ImGui::BeginTabBar("AudioTabs"))
            {
                if(ImGui::BeginTabItem("Tracks"))
                {
                    ImGui::Text(
                        "active=%zu fading=%zu queued=%zu sounds_loaded=%d",
                        snd.active_sounds.size(),
                        snd.fading_sounds.size(),
                        snd.queued_events.size(),
                        (int)(loading.loaded_sounds == LoadingStatus::loaded));
                    ImGui::Text(
                        "lifetime: bg_transitions=%u (with_sound=%u) "
                        "started=%u replayed=%u unheard=%u",
                        snd.stat_bg_total,
                        snd.stat_bg_with_snd,
                        snd.stat_started,
                        snd.stat_replayed,
                        snd.stat_unheard);
                    {
                        auto const& env = snd.environment;
                        std::string_view env_name =
                            env.ref ? snd.index.name_of(*env.ref) : "none";
                        ImGui::Text(
                            "environment: %.*s efx=%s gains=%.2f/%.2f",
                            static_cast<int>(env_name.size()),
                            env_name.data(),
                            env.slots[0] ? "yes" : "no",
                            env.gain[0],
                            env.gain[1]);
                        ImGui::Checkbox("Reverb", &snd.environment.enabled);
                        ImGui::SameLine();
                        ImGui::Checkbox("Occlusion", &snd.occlusion_enabled);
                        ImGui::SameLine();
                        ImGui::Checkbox(
                            "Gain-only occlusion", &snd.occlusion_gain_only);
                        ImGui::SameLine();
                        ImGui::Checkbox("Portal routing", &snd.portal_routing);
                        /* The mix, in dB; the settings file keeps them once a menu saves */
                        auto& pref = p.subsystem<SoundPreferences>();
                        ImGui::SliderFloat("Bass boost", &pref.bass, 0.f, SoundPreferences::max_bass, "%.1f dB");
                        ImGui::SliderFloat("Treble cut", &pref.treble, SoundPreferences::min_treble, 0.f, "%.1f dB");
                        for(size_t i = 0; i < SoundPreferences::mix_count; i++)
                            ImGui::SliderFloat(SoundPreferences::mix_names[i], &pref.mix[i], -24.f, 12.f, "%.1f dB");
                        auto& tune = snd.occlusion_tuning;
                        ImGui::SliderFloat("Dry gain cut", &tune.dry_gain, 0.f, 1.f);
                        ImGui::SliderFloat("Dry HF cut", &tune.dry_hf, 0.f, 1.f);
                        ImGui::SliderFloat("Reverb cut", &tune.wet_gain, 0.f, 1.f);
                        ImGui::SliderFloat("Gain-only cut", &tune.gain_only, 0.f, 1.f);
                        ImGui::SliderFloat("Curve", &tune.curve, 0.5f, 4.f);
                        ImGui::SliderFloat(
                            "Reverb rolloff", &tune.room_rolloff, 0.f, 2.f);
                        ImGui::SliderFloat(
                            "Air absorption", &tune.air_absorption, 0.f, 10.f);
                        ImGui::SliderFloat(
                            "Smoothing", &tune.smoothing, 0.f, 1.f);
                        ImGui::SliderFloat(
                            "Portal spread", &tune.portal_spread, 0.f, 10.f);
                    }
                    ImGui::Separator();
                    auto sound_row = [&](u64                 entity,
                                         sound_unit_t const& sound,
                                         ImVec4              color) {
                        auto item_it = sound_cache.find(sound.index);
                        auto name    = snd.index.name_of(sound.source);
                        ImGui::TextColored(
                            color,
                            "[sound/%04lu] %.*s",
                            entity,
                            static_cast<int>(name.size()),
                            name.data());
                        ImGui::Text("    [volume] %f", sound.volume);
                        if(sound.position)
                            ImGui::Text(
                                "    [occlusion] %.2f (target %.2f)",
                                sound.occlusion,
                                sound.occlusion_target);
                        if(sound.route_distance > 0.f)
                            ImGui::Text(
                                "    [route] %.1f via portals, %zu costed",
                                sound.route_distance,
                                sound.portal_costs.size());
                        if(item_it == sound_cache.end())
                        {
                            ImGui::Text("    [not in cache]");
                            return;
                        }
                        SoundItem const& item = item_it->second;
                        u32              track_i{0};
                        for(auto const& track : sound.tracks)
                        {
                            auto role =
                                magic_enum::enum_name(track.active.role);
                            std::string_view name{"[?]"};
                            if(track_i < item.tracks.size())
                            {
                                auto const& track_ = item.tracks[track_i];
                                auto        sit =
                                    track_.sounds.find(track.active.role);
                                if(sit != track_.sounds.end())
                                {
                                    auto const& [sound_tag, _, __] =
                                        sit->second;
                                    if(sound_tag)
                                        name = snd.index.name_of(*sound_tag);
                                }
                            }
                            ++track_i;
                            ImGui::Text(
                                "    [track/%02u/%02u/%.*s] %.*s ",
                                track.active.permutation,
                                track.active.pitch,
                                static_cast<int>(role.size()),
                                role.data(),
                                static_cast<int>(name.size()),
                                name.data());
                        }
                        if(!item.detail_sounds.empty())
                        {
                            ImGui::Text("    [detail sounds]");
                            for(auto const& dsound : item.detail_sounds)
                            {
                                for(auto const& [role, sound] : dsound.sounds)
                                {
                                    auto const& [sound_tag, _, __] = sound;
                                    std::string_view name{"[?]"};
                                    if(sound_tag)
                                        name = snd.index.name_of(*sound_tag);
                                    auto role_name =
                                        magic_enum::enum_name(role);
                                    ImGui::Text(
                                        "      [detail/%.*s] %.*s",
                                        static_cast<int>(role_name.size()),
                                        role_name.data(),
                                        static_cast<int>(name.size()),
                                        name.data());
                                }
                            }
                        }
                    };
                    for(auto const& [entity, sound] : snd.active_sounds)
                        sound_row(entity, sound, ImVec4(0, 1, 0, 1));
                    for(auto const& [entity, sound] : snd.fading_sounds)
                        sound_row(entity, sound, ImVec4(0.7, 0.5, 0, 1));
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Testing"))
                {
                    auto& voice   = snd.voice;
                    auto& buffers = snd.buffers;
                    auto& sources = snd.sources;

                    ImGui::InputText("Voice", voice.voice, sizeof(voice.voice));
                    ImGui::InputText(
                        "Backend", voice.backend, sizeof(voice.backend));
                    ImGui::InputText(
                        "Phrase", voice.phrase, sizeof(voice.phrase));
                    if(ImGui::Button("Play voice"))
                    {
                        auto src = net::MkUrl(
                            fmt::format(
                                "http://10.0.0.17:9006/{}"
                                "/v1/audio/speech"
                                "?input={}&voice={}",
                                voice.backend,
                                stl_types::str::url_encode::encode(
                                    voice.phrase),
                                voice.voice));
                        net::Resource sound(net::create_curl_context(), src);

                        if(!sound.fetch().has_value() &&
                           sound.data().has_value())
                        {
                            buffers.push_back(snd.snd.alloc_buffer());
                            sources.push_back(snd.snd.alloc_source());
                            auto& buf = *buffers.back();
                            auto& src = *sources.back();

                            oaf::decode::wav::decoder wav_dec;
                            wav_dec.decode(
                                sound.data().value(),
                                std::nullopt,
                                std::nullopt,
                                buf);
                            src.queue(buf);
                        } else
                        {
                            cWarning("Got no audio data");
                        }
                    }
                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }
        ImGui::End();
#endif
    }
};

#endif

#endif

void alloc_sound_system(compo::EntityContainer& e, bool enabled)
{
    e.register_subsystem_inplace<SoundPreferences>();
    if(!enabled)
        return;
#if defined(FEATURE_ENABLE_OAF)
    ProfContext _;
    auto& sound_sys = e.register_subsystem_inplace<SoundSystem<halo_version>>(
        std::ref(e.subsystem_cast<oaf::system>()),
        std::ref(e.subsystem_cast<SoundCache<halo_version>>()),
        &e.subsystem_cast<LoadingStatus>(),
        std::ref(e.subsystem_cast<GameEventBus>()));
    e.register_subsystem_services<SoundSystem<halo_version>>(&sound_sys);
#if defined(FEATURE_ENABLE_ImGui)
    e.register_subsystem_inplace<SoundUISystem>();
#endif
#endif
}
