#pragma once

#include <atomic>
#include <array>
#include <functional>
#include <mutex>
#include <optional>
#include <set>

#include <coffee/comp_app/subsystems.h>
#include <nlohmann/json.hpp>
#include <peripherals/concepts/sound_api.h>

namespace comp_app::dummy_plug {

using audio_format_t = semantic::concepts::sound::Format::format_t;

struct Config : comp_app::Config<Config>
{
    struct
    {
        libc_types::u32 frequency{44100};
        libc_types::u16 channels{2};
        audio_format_t  format{audio_format_t::pcm};
        libc_types::u16 bits{16};
    } audio_config;

    nlohmann::json         graphics_config{};
    nlohmann::json         config{};
    libc_types::u64        frame_index{0};
    compo::clock::duration frame_delta{std::chrono::microseconds{16667}};
    bool                   enabled{false};
    std::string            swrender{"none"};
    int                    screenshot_quality{30};

    struct pending_action_t
    {
        std::string     screenshot;
        std::string     event;
        nlohmann::json  data;
        libc_types::u32 settle;
    };

    std::vector<pending_action_t> pending_actions{};
    bool                          screenshot_armed{false};
    bool                          step_between_captures{false};
    bool                          defer_to_swap{false};

    /*! "time_base": "session": event times count on a clock the app shares
     *  between processes (e.g. a network session), once it reports one;
     *  events with "clock": "local" keep this process's own, for those that
     *  start the session. Called from any thread. */
    std::function<std::optional<compo::clock::duration>()> session_clock{};
    bool                                                   session{false};

    /*! The app's simulation tick, when it has one: the input recorder
     *  stamps pad states by the tick that first saw them, so a replay
     *  lands them on the same ticks whatever the frame rate was */
    std::function<std::optional<libc_types::u64>()> tick_clock{};
    libc_types::u32                                 ticks_per_second{30};

    /*! A plug time rounded up to when the app's next tick begins: input is
     *  put in place then, so it lands on the same tick at any frame rate
     *  no longer than a tick */
    std::function<compo::clock::duration(compo::clock::duration)> tick_round{};

    /*! Set by the input recorder: the app calls it with the pad state its
     *  simulation consumed from a tick on, so the recording holds exactly
     *  what was played */
    std::function<void(
        libc_types::u64 tick, libc_types::u32 controller, libc_types::u16 buttons,
        std::array<libc_types::i16, 6> const& axes)>
        tick_input{};

    /*! Set by the plug: puts a pad in a whole state at once, as a "cs"
     *  event does, for the app to drive by its own clock */
    std::function<void(
        libc_types::u32 controller, libc_types::u16 buttons,
        std::array<libc_types::i16, 6> const& axes)>
        set_pad{};

    /*! A "sync" event reaches the app as a dummy event named "sync"; what
     *  follows it waits until the app releases its name here, e.g. once
     *  every peer has reached it. Called from any thread. */
    void release_sync(std::string const& name)
    {
        std::lock_guard lock(m_sync_lock);
        m_released_syncs.insert(name);
    }

    bool sync_released(std::string const& name)
    {
        std::lock_guard lock(m_sync_lock);
        return m_released_syncs.contains(name);
    }

    /*! The plug's clock: frames x frame_delta, or session time once known.
     *  Never runs backwards. */
    compo::clock::duration now()
    {
        compo::clock::duration out =
            frame_delta * static_cast<libc_types::i64>(frame_index);
        if(session && session_clock)
            if(auto at = session_clock())
                out = *at;
        auto last = m_last_now.load();
        while(out > last && !m_last_now.compare_exchange_weak(last, out))
            ;
        return std::max(out, last);
    }

  private:
    std::atomic<compo::clock::duration> m_last_now{};
    std::mutex                          m_sync_lock;
    std::set<std::string>               m_released_syncs;
};

/* Free-form dummy events we can insert and interpret per-application */
struct DummyEvent
{
    std::string    event;
    nlohmann::json data;
};

using DummyEventBus = BasicEventBus<DummyEvent>;

void fork_dummy_plugs(
    AppLoadableService::entity_container& container,
    dummy_plug::Config&                   dummy_plug);

void insert_dummy_plug(
    AppLoadableService::entity_container& container, Config& dummy_plug);

/*! With DUMMY_PLUG_RECORD=<path>, what the controllers do is written there
 *  as a dummy plug on exit; DUMMY_PLUG_RECORD_STEP sets the stick step */
void insert_input_recorder(
    AppLoadableService::entity_container& container, dummy_plug::Config& dummy_plug);

} // namespace comp_app::dummy_plug
