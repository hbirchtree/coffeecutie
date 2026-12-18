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

    auto const  fps   = p.subsystem<RenderingParameters>().auto_quality_fps;
    auto const& timed = p.subsystem<GpuFrameTime>();
    bool const  fresh = std::exchange(m_gpu_seen, timed.samples) != timed.samples;
    auto        next  = level;
    if(fps == 0)
    {
        next       = pressure::nominal;
        m_measured = pressure::unknown;
        frame_ms   = 0.f;
        gpu_ms     = 0.f;
        target_ms  = 0.f;
    } else if(ms > 0.f && ms < 250.f && !p.subsystem<LoadingStatus>().loading)
    {
        /* Loads and long stalls say nothing of what drawing costs */
        if(auto* display = m_since == 0.f ? p.service<comp_app::DisplayInfo>() : nullptr)
            m_refresh = display->refreshRate(display->currentDisplay());
        target_ms = 1000.f / static_cast<f32>(fps);
        /* No display shows more frames than it refreshes: do not chase them */
        if(m_refresh > 0.f)
            target_ms = std::max(target_ms, 1000.f / m_refresh);
        frame_ms  = frame_ms > 0.f ? frame_ms + (ms - frame_ms) * .05f : ms;
        if(fresh)
        {
            gpu_ms    = gpu_ms > 0.f ? gpu_ms + (timed.last_ms - gpu_ms) * .05f : timed.last_ms;
            m_gpu_age = 0.f;
        } else if((m_gpu_age += ms / 1000.f) > .5f)
            gpu_ms = 0.f;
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
                m_learned = m_measured = pressure::unknown;
            else if(gpu_ms > 0.f)
            {
                /* Timed: a GPU busy for most of the frame is what holds it
                 * back; one idle much of it is waiting on the CPU */
                f32 const busy = gpu_ms / frame_ms;
                m_measured     = busy > .85f ? pressure::gpu : busy < .6f ? pressure::cpu : m_measured;
            } else
                m_measured = pressure::unknown;
        }
    }
    /* Not timed, or in between: what lowering the resolution taught */
    auto const blame = fps == 0 ? pressure::unknown : m_measured != pressure::unknown ? m_measured : m_learned;
    if(next == level && blame == cause)
        return;
    level = next;
    cause = blame;
    cDebug("Frame pressure: {}, {} at {:.1f} ms a frame ({:.1f} GPU) for {:.1f}", magic_enum::enum_name(level),
           magic_enum::enum_name(cause), frame_ms, gpu_ms, target_ms);
    GameEvent          ev{.type = GameEvent::FramePressure};
    FramePressureEvent changed{.level = level, .cause = cause, .frame_ms = frame_ms, .target_ms = target_ms};
    p.subsystem<GameEventBus>().inject(ev, &changed);
}

void GpuFrameTime::start_restricted(Proxy& p, time_point const&)
{
    auto& api = p.subsystem<gfx::system>();
    if(p.subsystem<RenderingParameters>().auto_quality_fps == 0)
    {
        if(std::exchange(m_tried, false))
            m_timer.dealloc();
        return;
    }
    if(!std::exchange(m_tried, true) && !m_timer.alloc(api))
        cDebug("Frame pressure: no GPU timer queries, the cause is learned by experiment");
    if(auto ms = m_timer.collect())
    {
        last_ms = *ms;
        samples++;
    }
    m_timer.begin();
}

void GpuFrameTime::end_restricted(Proxy&, time_point const&)
{
    m_timer.end();
}

void alloc_frame_pressure(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<GpuFrameTime>();
    auto& frames    = e.register_subsystem_inplace<FramePressure>();
    frames.m_causes = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<FrameCauseEvent>(
        0, [&frames](GameEvent&, FrameCauseEvent* learned) {
            if(learned->cause != pressure::unknown)
                frames.m_learned = learned->cause;
        });
}
