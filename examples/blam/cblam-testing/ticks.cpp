#include "ticks.h"

#include "components.h"
#include "network/networking.h"
#include "player/player_controller.h"

#include <coffee/components/proxy.h>

void TickClock::start_restricted(Proxy& p, time_point const& t)
{
    using namespace std::chrono;
    using libc_types::i64;
    using libc_types::u64;

    auto const& net    = p.subsystem<NetworkState>();
    auto const  server = net.server_now();
    i64 const   base_us =
        server ? duration_cast<microseconds>(server->time_since_epoch()).count()
               : duration_cast<microseconds>(t.time_since_epoch()).count();

    /* How long frames take here, smoothed: a pause must outlast one */
    auto const wall     = steady_clock::now();
    i64 const  frame_us = m_last_frame != steady_clock::time_point{}
                              ? duration_cast<microseconds>(wall - m_last_frame).count()
                              : 0;
    m_frame_us += (frame_us - m_frame_us) / 4;
    m_last_frame = wall;

    /* A client follows the server's ticks, pauses included */
    auto const& follow = net.replica && server ? net.tick_base : std::nullopt;

    /* A new time base: start over from it */
    auto const base    = !server   ? time_base_t::frame
                         : follow ? time_base_t::server_ticks
                                  : time_base_t::server_time;
    bool const restart = !m_started || base != m_base;
    if(restart)
    {
        m_started   = true;
        m_base      = base;
        m_paused_us = 0;
        m_paused.reset();
        m_pause_at.reset();
    }

    m_pause_queue->poll();
    auto const request = std::exchange(m_pause_request, std::nullopt);
    if(follow)
    {
        /* The server says where to stop; its next sync says when to go */
        m_pause_at = follow->pause_at ? std::optional(follow->pause_at)
                     : follow->paused ? std::optional(m_tick)
                                      : std::nullopt;
        m_paused.reset();
    } else if(request && *request && !m_pause_at)
        /* Clients get notice enough to reach the slowest of them, sent at
         * the end of a frame that may be slow, so all stop on the same tick */
        m_pause_at = m_tick + (net.clock_authority
                                   ? std::min<u64>(
                                         pause_lead +
                                             net.worst_ping_ms / 2 * rate / 1000 +
                                             2 * static_cast<u64>(m_frame_us) /
                                                 tick_us,
                                         rate)
                                   : 0);
    else if(request && !*request && m_pause_at)
    {
        if(m_paused)
            m_paused_us += base_us - *m_paused;
        m_paused.reset();
        m_pause_at.reset();
    }
    if(m_paused)
        return;

    /* Resumed from a checkpoint: tick 0 began that many ticks ago */
    if(m_resume && !follow)
        m_paused_us = base_us - static_cast<i64>(*m_resume) * tick_us;
    if(m_resume && m_resume_wait-- == 0)
        m_resume.reset();

    /* Where tick 0 began on this time base */
    i64 const origin_us =
        follow ? follow->start_us - static_cast<i64>(follow->tick) * tick_us
               : m_paused_us;
    m_origin_us = origin_us;
    /* A slowed server's ticks come slower, and so do ours */
    i64 const now_us =
        follow ? static_cast<i64>(follow->tick) * tick_us +
                     (base_us - follow->start_us) * follow->speed_permille / 1000
               : base_us - origin_us;
    u64 const now    = static_cast<u64>(std::max<i64>(now_us, 0) / tick_us);
    u64 const until  = m_pause_at ? std::min(now, *m_pause_at) : now;

    auto& bus  = p.subsystem<GameEventBus>();
    auto  emit = [this, &bus](u64 tick, bool resync) {
        m_simulated++;
        GameEvent ev{.type = GameEvent::Tick};
        TickEvent data{.tick = tick, .seconds = tick_seconds, .resync = resync};
        bus.inject(ev, &data);
    };

    if(restart)
    {
        m_tick = now;
        emit(m_tick, true);
    } else if(until > m_tick)
    {
        u64 const behind = until - m_tick;
        /* Too far behind: drop what a frame can't make up and run the rest.
         * The server's time is everyone's, so it never skips ticks: its
         * clock falls back instead, and everyone slows with it */
        bool const skip = behind > max_catch_up && !net.clock_authority;
        if(skip)
        {
            m_tick = until - max_catch_up;
            m_resyncs++;
        } else if(behind > max_catch_up && !follow)
        {
            m_paused_us += static_cast<i64>(behind - max_catch_up) * tick_us;
            m_window_held_us += static_cast<i64>(behind - max_catch_up) * tick_us;
        }
        u64 const run = std::min<u64>(behind, max_catch_up);
        for(u64 i = 0; i < run; i++)
            emit(++m_tick, skip && i == 0);
    }

    /* How much of its time the simulation keeps up with, over a second:
     * all of it, but for what the clock was held back by */
    m_window_us += frame_us;
    if(m_window_us >= 1'000'000)
    {
        m_speed = std::clamp(
            1.f - static_cast<f32>(m_window_held_us) / m_window_us, 0.f, 1.f);
        m_window_held_us = 0;
        m_window_us      = 0;
    }

    /* Stopped on the tick: time stands still from when the next would
     * have begun, so it picks up there */
    if(m_pause_at && m_tick >= *m_pause_at && now > *m_pause_at)
    {
        if(!follow)
            m_paused = origin_us + static_cast<i64>(*m_pause_at + 1) * tick_us;
        m_alpha = 1.f;
        return;
    }

    m_alpha = std::clamp(
        static_cast<libc_types::f32>(
            now_us - static_cast<i64>(m_tick) * tick_us) /
            tick_us,
        0.f,
        1.f);
    m_tick_began_us = base_us - static_cast<i64>(m_alpha * tick_us);
}

namespace {

using MotionManifest = compo::SubsystemManifest<
    type_safety::type_list_t<
        Model,
        PlayerCamera,
        const PlayerInfo,
        const ObjectPhysics,
        const Projectile,
        const Attachment,
        const HeldObject,
        const AnimationPlayback>,
    type_safety::type_list_t<const TickClock>,
    type_safety::empty_list_t>;

using MotionProxy = compo::proxy_of<MotionManifest>;

/* Moved by the simulation, a tick at a time. A script flies what it
 * records and draws it between ticks itself; drawing that again off a tick
 * snapshot, or a rider's eye off it, lags and snaps between frames */
bool simulated(MotionProxy& p, u64 id)
{
    auto const* physics = p.get<ObjectPhysics>(id);
    return physics && physics->mass > 0.f &&
           physics->authority == ObjectPhysics::Simulated &&
           !(physics->scripted && !physics->upright);
}

/* A camera that follows a body, or a seat in a vehicle simulated here; a
 * vehicle following the server moves every frame */
bool ticked_eye(MotionProxy& p, PlayerInfo const& info)
{
    if(info.is_remote())
        return false;
    return info.riding.vehicle ? simulated(p, info.riding.vehicle)
                               : info.mode.physics;
}

bool ticked(MotionProxy& p, u64 id)
{
    if(p.get<Projectile>(id))
        return true;
    if(auto const* info = p.get<PlayerInfo>(id))
    {
        /* Any rider's body sits in its seat, drawn as the vehicle is */
        if(info->riding.vehicle)
            return simulated(p, info->riding.vehicle);
        return ticked_eye(p, *info);
    }
    return simulated(p, id);
}

/* Further than this in a tick is a teleport, not motion */
constexpr f32 max_tick_move = 10.f;

/*! Before the frame's steps are written back, keeps the pose they start
 *  from: the next frame draws between the two */
struct MotionSnapshot : compo::RestrictedSubsystem<MotionSnapshot, MotionManifest>
{
    using type = MotionSnapshot;

    MotionSnapshot()
    {
        this->priority = 3072; /* just ahead of PhysicsApply */
    }

    void start_restricted(MotionProxy& p, time_point const&)
    {
        if(m_ticks->take().empty())
            return;
        for(auto ent : p.select<Model>())
        {
            auto& model         = ent.get<Model>();
            model.tick_posed    = ticked(p, ent.id());
            model.tick_position = model.position;
            model.tick_rotation = model.rotation;
        }
        for(auto ent : p.select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = ent.components();
            cam.tick_eye     = ticked_eye(p, info)
                                   ? std::optional(cam.camera.position)
                                   : std::nullopt;
        }
    }

    std::unique_ptr<TickQueue> m_ticks;
};

/*! After the simulation, draws what it moves alpha past the last tick */
struct MotionInterpolator
    : compo::RestrictedSubsystem<MotionInterpolator, MotionManifest>
{
    using type = MotionInterpolator;

    MotionInterpolator()
    {
        /* After simulation and animation, before effects attach to it */
        this->priority = 904;
    }

    void start_restricted(MotionProxy& p, time_point const&)
    {
        /* This frame's ticks are written back after the drawing, so their
         * frame draws the interval before them run on past its end */
        f32 const alpha = p.subsystem<TickClock>().alpha() + (m_ticks->take().empty() ? 0.f : 1.f);
        for(auto ent : p.select<Model>())
        {
            auto& model = ent.get<Model>();
            if(!model.tick_posed || !ticked(p, ent.id()) ||
               glm::distance(model.tick_position, model.position) >
                   max_tick_move)
                continue;
            model.transform =
                glm::translate(
                    Matf4(1), glm::mix(model.tick_position, model.position, alpha)) *
                glm::mat4_cast(glm::slerp(model.tick_rotation, model.rotation, alpha)) *
                glm::scale(Matf4(1), Vecf3(model.scale));
        }
        for(auto ent : p.select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = ent.components();
            /* CameraControl draws cutscenes; under a film's free camera
             * the body still turns as it did, the view is the camera's */
            if(cam.cinematic && cam.cinematic->theater)
            {
                auto const keep = std::pair{cam.matrix, cam.drawn_eye};
                build_camera_matrix(cam, cam.camera.position + cam.view_offset);
                std::tie(cam.matrix, cam.drawn_eye) = keep;
                continue;
            }
            if(cam.cinematic)
                continue;
            cam.drawn_eye    = cam.seen_from();
            if(!cam.spectating && cam.tick_eye && ticked_eye(p, info) &&
               glm::distance(*cam.tick_eye, cam.camera.position) <= max_tick_move)
                cam.drawn_eye = glm::mix(*cam.tick_eye, cam.camera.position, alpha);
            /* The view as the models hang: a rider's seat moved the eye after
             * the controller built it */
            build_camera_matrix(cam, cam.drawn_eye + cam.view_offset);
            /* First-person models hang off the eye as drawn, once this
             * frame's ticks have moved the camera */
            for(auto held : p.select<Attachment, Model>())
            {
                auto [attachment, model] = held.components();
                if(attachment.parent == ent.id())
                    place_first_person(cam, cam.drawn_eye, attachment, model);
            }
        }
        /* Held objects ride their holder's pose as drawn */
        for(auto ent : p.select<HeldObject, Model>())
        {
            auto [held, model] = ent.components();
            auto const* holder = p.get<Model>(held.holder);
            if(!holder)
                continue;
            Matf4       at   = holder->transform;
            auto const* anim = p.get<AnimationPlayback>(held.holder);
            if(anim && held.node >= 0 &&
               static_cast<size_t>(held.node) < anim->pose.size())
                at = at * anim->pose[held.node];
            model.transform = at * held.offset;
            model.position  = Vecf3(model.transform[3]);
        }
    }

    std::unique_ptr<TickQueue> m_ticks;
};

} // namespace

void alloc_ticks(compo::EntityContainer& e)
{
    auto& snapshot   = e.register_subsystem_inplace<MotionSnapshot>();
    snapshot.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    auto& interpolator   = e.register_subsystem_inplace<MotionInterpolator>();
    interpolator.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    auto& clock = e.register_subsystem_inplace<TickClock>();
    clock.m_pause_queue =
        e.subsystem_cast<GameEventBus>().addQueuedEventFunction<SimulationPauseEvent>(
            0, [&clock](GameEvent&, SimulationPauseEvent* pause) {
                clock.m_pause_request = pause->paused;
            });
}
