#include "render/performance.h"

#include <coffee/core/CDebug>

#include <magic_enum/magic_enum.hpp>

using libc_types::f32;

void FramePressure::start_restricted(Proxy& p, time_point const&)
{
    auto const now = std::chrono::steady_clock::now();
    f32 const  ms  = m_last == decltype(m_last){} ? 0.f : std::chrono::duration<f32, std::milli>(now - m_last).count();
    m_last         = now;
    m_causes->poll();

    auto const fps   = p.subsystem<RenderingParameters>().auto_quality_fps;
    auto       next  = level;
    auto       blame = m_learned;
    if(fps == 0)
    {
        next      = pressure::nominal;
        blame     = pressure::unknown;
        frame_ms  = 0.f;
        target_ms = 0.f;
    } else if(ms > 0.f && ms < 250.f && !p.subsystem<LoadingStatus>().loading)
    {
        /* Loads and long stalls say nothing of what drawing costs */
        target_ms = 1000.f / static_cast<f32>(fps);
        frame_ms  = frame_ms > 0.f ? frame_ms + (ms - frame_ms) * .05f : ms;
        if((m_since += ms / 1000.f) >= 1.f)
        {
            m_since = 0.f;
            /* Over 1.1, 1.3 and 1.75 times the frame asked for; a level is
             * left only well under its line */
            static constexpr std::array<f32, 3> lines{1.1f, 1.3f, 1.75f};
            f32 const ratio = frame_ms / target_ms;
            next            = pressure::nominal;
            for(size_t i = 0; i < lines.size(); i++)
                if(ratio > lines[i] * (i < level ? .9f : 1.f))
                    next = static_cast<pressure::level_t>(i + 1);
            /* What was learned holds while frames stay long */
            if(next == pressure::nominal)
                blame = m_learned = pressure::unknown;
        }
    }
    if(next == level && blame == cause)
        return;
    level = next;
    cause = blame;
    cDebug("Frame pressure: {}, {} at {:.1f} ms a frame for {:.1f}", magic_enum::enum_name(level), magic_enum::enum_name(cause),
           frame_ms, target_ms);
    GameEvent          ev{.type = GameEvent::FramePressure};
    FramePressureEvent changed{.level = level, .cause = cause, .frame_ms = frame_ms, .target_ms = target_ms};
    p.subsystem<GameEventBus>().inject(ev, &changed);
}

void alloc_frame_pressure(compo::EntityContainer& e)
{
    auto& frames    = e.register_subsystem_inplace<FramePressure>();
    frames.m_causes = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<FrameCauseEvent>(
        0, [&frames](GameEvent&, FrameCauseEvent* learned) {
            if(learned->cause != pressure::unknown)
                frames.m_learned = learned->cause;
        });
}
