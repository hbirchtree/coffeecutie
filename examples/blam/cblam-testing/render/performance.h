#pragma once

#include "components.h"
#include "data.h"
#include "game_events.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <chrono>

namespace pressure {
enum level_t : libc_types::u8
{
    nominal,
    fair,     /*!< Frames a little over the rate asked for */
    serious,
    critical, /*!< Well under half the rate asked for */
};
enum cause_t : libc_types::u8
{
    unknown,
    gpu, /*!< Drawing less made frames faster */
    cpu, /*!< Drawing less did not */
};
} // namespace pressure

/*! Sent as a FramePressure's level or cause changes */
struct FramePressureEvent
{
    static constexpr auto event_type = GameEvent::FramePressure;

    pressure::level_t level{pressure::nominal};
    pressure::cause_t cause{pressure::unknown};
    libc_types::f32   frame_ms{0.f};
    libc_types::f32   target_ms{0.f};
};

/*! What a subsystem that eased the load learned of what it costs */
struct FrameCauseEvent
{
    static constexpr auto event_type = GameEvent::FrameCause;

    pressure::cause_t cause{pressure::unknown};
};

using FramePressureManifest = compo::SubsystemManifest<
    empty_list_t,
    type_list_t<const RenderingParameters, const LoadingStatus, GameEventBus>,
    empty_list_t>;

/*! How far whole frames, swap to swap, run over
 *  RenderingParameters::auto_quality_fps; where a driver waits within a
 *  frame does not change the total */
struct FramePressure : compo::RestrictedSubsystem<FramePressure, FramePressureManifest>
{
    using type  = FramePressure;
    using Proxy = compo::proxy_of<FramePressureManifest>;

    pressure::level_t level{pressure::nominal};
    pressure::cause_t cause{pressure::unknown};
    libc_types::f32   frame_ms{0.f};  /*!< Smoothed */
    libc_types::f32   target_ms{0.f}; /*!< 0 while off */

    FramePressure()
    {
        priority = 0;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& p, time_point const&);

    std::shared_ptr<GameEventBus::queue_type<FrameCauseEvent>> m_causes;

  private:
    friend void alloc_frame_pressure(compo::EntityContainer&);

    pressure::cause_t                     m_learned{pressure::unknown};
    std::chrono::steady_clock::time_point m_last{};
    libc_types::f32                       m_since{0.f};
};

void alloc_frame_pressure(compo::EntityContainer& e);
