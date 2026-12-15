#include "ai/allegiance.h"
#include "game/coop.h"
#include "game/game_mode.h"
#include "game/save_state.h"

#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "game_events.h"
#include "network/networking.h"
#include "physics.h"
#include "selected_version.h"
#include "player/spawn_points.h"
#include "ticks.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <deque>
#include <map>
#include <set>

using CampaignManifest = compo::SubsystemManifest<
    type_list_t<const PlayerInfo, const PlayerCamera, const NetworkInfo, const BipedStatus, const Actor, const Model>,
    type_list_t<
        GameState,
        GameSetup,
        GameEventBus,
        PhysicsBus,
        const AllegianceState,
        const NetworkState,
        const LoadingStatus,
        const SaveState,
        const BlamFiles<halo_version>>,
    empty_list_t>;

/* Campaign is the level's scripts and checkpoints. The fallen come back
 * near the leader once things are quiet, and those who stray too far from
 * the leader are brought back; with nobody left standing, the
 * world goes back to the last checkpoint. Checkpoints wait for quiet too */
struct CampaignController : compo::RestrictedSubsystem<CampaignController, CampaignManifest>
{
    using type  = CampaignController;
    using Proxy = compo::proxy_of<CampaignManifest>;

    CampaignController()
    {
        this->priority = 906;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        f32 dt = 0.f;
        for(auto const& tick : m_ticks->take())
            dt += tick.seconds;
        m_kill_queue->poll();
        m_rejoin_queue->poll();
        m_won_queue->poll();
        m_checkpoint_queue->poll();
        m_teleport_queue->poll();
        auto const teleports = std::exchange(m_teleports, {});
        auto       kills   = std::exchange(m_kills, {});
        auto       rejoins = std::exchange(m_rejoins, {});
        auto const won     = std::exchange(m_won, std::nullopt);
        auto const save  = std::exchange(m_asked, {});
        if(std::exchange(m_cancel, false))
            m_save_wait = std::nullopt;
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded)
        {
            /* The level is gone: nobody waits to respawn into it */
            if(m_load_generation != files.load_generation)
            {
                m_waiting.clear();
                m_health.clear();
                m_started = false;
                regroup();
            }
            return;
        }
        if(p.template subsystem<NetworkState>().replica)
            return;
        auto&       state = p.template subsystem<GameState>();
        if(m_load_generation != files.load_generation)
            begin(files);
        if(state.kind != GameState::kind_t::campaign)
            return;

        for(auto const& kill : kills)
            if(kill.player != ObjectHitEvent::no_player)
                m_waiting[kill.unit] = respawn_delay;
        for(u64 unit : rejoins)
            m_waiting[unit] = respawn_delay;
        listen(p, state, dt);
        /* A level starts with a checkpoint, once someone is in it */
        if(!m_started && !state.players.empty() && !p.template subsystem<SaveState>().loading())
        {
            m_started = true;
            checkpoint(p, state);
        }
        if(save)
            m_save_wait = sooner(m_save_wait, *save);
        saving(p, state, dt);
        /* Its closing music plays out before the next level */
        if(won)
            m_leaving = *won;
        if(m_leaving && (*m_leaving -= dt) <= 0.f)
        {
            m_leaving.reset();
            next_level(p, files);
        }
        if(p.template subsystem<SaveState>().loading())
            regroup();
        auto const lead = coop::leader(p);
        trail(p, lead);
        respawn(p, state, dt, lead);
        follow(p, lead, teleports, dt);
    }

    void begin(BlamFiles<halo_version> const& files)
    {
        m_load_generation = files.load_generation;
        m_waiting.clear();
        m_health.clear();
        m_calm      = quiet_time;
        m_started   = false;
        m_save_wait = std::nullopt;
        m_leaving.reset();
        regroup();
    }

    /* ---- Quiet ---- */

    /* Quiet is a while with no player hurt.
     * TODO: Nearby hostiles keep it loud too, once there is AI */
    void listen(Proxy& p, GameState& state, f32 dt)
    {
        m_calm += dt;
        m_anyone_dead = false;
        m_anyone_alive = false;
        std::map<u64, f32> health;
        for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo, BipedStatus>())
        {
            auto [info, cam, net, status] = player.components();
            if(!biped_shown(info, cam, net))
                continue;
            m_anyone_dead  = m_anyone_dead || status.dead;
            m_anyone_alive = m_anyone_alive || !status.dead;
            f32 const now  = status.body + status.shield;
            if(auto it = m_health.find(player.id()); it != m_health.end() && now < it->second)
                m_calm = 0.f;
            health[player.id()] = now;
        }
        m_health    = std::move(health);
        state.quiet = m_calm >= quiet_time;
    }

    /* ---- Checkpoints ---- */

    /* A checkpoint asked for is taken once quiet with everyone standing,
     * unless it runs out of time first */
    void saving(Proxy& p, GameState& state, f32 dt)
    {
        /* Asked for by the world a loaded checkpoint replaces */
        if(p.template subsystem<SaveState>().loading())
            m_save_wait = std::nullopt;
        if(m_save_wait)
        {
            bool const now = *m_save_wait <= 0.f || (state.quiet && !m_anyone_dead);
            if(now)
                checkpoint(p, state);
            if(now || (*m_save_wait -= dt) <= 0.f)
                m_save_wait = std::nullopt;
        }
        state.saving = m_save_wait.has_value();
    }

    /* 0 saves now, whoever asked; otherwise the longest wait */
    static f32 sooner(std::optional<f32> waiting, f32 timeout)
    {
        if(!waiting)
            return timeout;
        return *waiting <= 0.f || timeout <= 0.f ? 0.f : std::max(*waiting, timeout);
    }

    /* The world as it is now, to come back to */
    void checkpoint(Proxy& p, GameState& state)
    {
        GameEvent      ev{.type = GameEvent::WorldSave};
        WorldSaveEvent save{};
        p.template subsystem<GameEventBus>().inject(ev, &save);
        state.saves++;
        state.reverted_since_save = false;
    }

    void next_level(Proxy& p, BlamFiles<halo_version> const& files)
    {
        auto const map  = files.container.internal_name();
        auto const next = next_campaign_map(map);
        p.template subsystem<GameSetup>().start(std::string(next ? *next : "ui"));
    }

    /* ---- Deaths ---- */

    void respawn(Proxy& p, GameState& state, f32 dt, std::optional<coop::leader_t> const& lead)
    {
        for(auto it = m_waiting.begin(); it != m_waiting.end();)
        {
            auto const* status = p.template get<BipedStatus>(it->first);
            auto const* info   = p.template get<PlayerInfo>(it->first);
            if(!status || !info || !status->dead)
            {
                it = m_waiting.erase(it);
                continue;
            }
            if((it->second -= dt) > 0.f)
            {
                ++it;
                continue;
            }
            /* Nobody left standing: the whole world goes back */
            if(!m_anyone_alive)
            {
                GameEvent         ev{.type = GameEvent::WorldRestore};
                WorldRestoreEvent restore{};
                p.template subsystem<GameEventBus>().inject(ev, &restore);
                state.reverts++;
                state.reverted_since_save = true;
                m_waiting.clear();
                m_health.clear();
                m_save_wait = std::nullopt;
                regroup();
                break;
            }
            auto const spot = state.quiet && lead ? leader_spot(p, *lead, it->first) : spawn_points::spot_t{};
            if(!spot)
            {
                ++it;
                continue;
            }
            GameEvent        ev{.type = GameEvent::RespawnUnit};
            RespawnUnitEvent respawn{
                .unit     = it->first,
                .position = spot->first,
                .facing   = spot->second,
                .arrive   = true,
            };
            p.template subsystem<GameEventBus>().inject(ev, &respawn);
            it = m_waiting.erase(it);
        }
    }

    /* ---- Co-op ---- */

    /* Everyone starts over where they now are */
    void regroup()
    {
        m_trail.clear();
        m_trail_of = 0;
        m_last_at.clear();
        m_stray.clear();
        m_held.clear();
        m_moved.clear();
    }

    /* Ground the leader has been over: in reach and fit to stand on */
    void trail(Proxy& p, std::optional<coop::leader_t> const& lead)
    {
        if(!lead)
            return;
        auto const last = m_last_at.find(lead->id);
        if(m_trail_of != lead->id ||
           (last != m_last_at.end() && glm::distance(last->second, lead->eye) > script_jump))
            m_trail.clear();
        m_trail_of        = lead->id;
        auto const ground = ground_under(p, lead->eye, *lead);
        if(!ground || (!m_trail.empty() && glm::distance(m_trail.back(), *ground) < trail_step))
            return;
        m_trail.push_back(*ground);
        if(m_trail.size() > trail_length)
            m_trail.pop_front();
    }

    /* Those past the pull range for a moment are put back near the leader,
     * out of their vehicle first. Cutscenes place everyone themselves, and
     * a player a script sent elsewhere stays until the two meet again */
    void follow(Proxy& p, std::optional<coop::leader_t> const& lead, std::vector<u64> const& teleports, f32 dt)
    {
        bool                 cutscene = false;
        std::map<u64, Vecf3> at;
        std::vector<u64>     pulled;
        for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo, BipedStatus>())
        {
            auto [info, cam, net, status] = player.components();
            cutscene = cutscene || (cam.cinematic && !cam.cinematic->theater);
            u64 const id = player.id();
            if(!lead || status.dead || !biped_shown(info, cam, net))
            {
                m_stray.erase(id);
                m_held.erase(id);
                continue;
            }
            Vecf3 const eye  = cam.camera.position;
            auto const  last = m_last_at.find(id);
            at[id]           = eye;
            if(std::find(teleports.begin(), teleports.end(), id) != teleports.end())
                m_moved.insert(id);
            if(m_moved.contains(id) && last != m_last_at.end() && glm::distance(last->second, eye) > script_jump)
                m_held.insert(id);
            if(!coop::strays(*lead, id, info, cam, coop::stray_warn))
                m_held.erase(id);
            if(m_held.contains(id) || !coop::strays(*lead, id, info, cam, coop::stray_pull))
                m_stray.erase(id);
            else if((m_stray[id] += dt) >= pull_delay)
                pulled.push_back(id);
        }
        m_moved   = {teleports.begin(), teleports.end()};
        m_last_at = std::move(at);
        if(cutscene)
        {
            m_stray.clear();
            return;
        }
        for(u64 id : pulled)
            pull(p, *lead, id);
    }

    void pull(Proxy& p, coop::leader_t const& lead, u64 id)
    {
        auto const* info = p.template get<PlayerInfo>(id);
        if(info->riding.vehicle != 0)
        {
            GameEvent            ev{.type = GameEvent::UnitExitVehicle};
            UnitExitVehicleEvent leave{.unit = id};
            p.template subsystem<GameEventBus>().inject(ev, &leave);
            return;
        }
        auto const spot = leader_spot(p, lead, id);
        if(!spot)
            return;
        GameEvent           ev{.type = GameEvent::PlayerTeleport};
        PlayerTeleportEvent move{
            .entity_id = id,
            .position  = spot->first +
                        Vecf3{0.f, 0.f, info->mode.physics ? info->biped.height / 2 + spot_lift : info->biped.eye_height},
            .rotation = glm::angleAxis(glm::pi<f32>() - spot->second, Vecf3{0.f, 1.f, 0.f}),
        };
        auto const* cam = p.template get<PlayerCamera>(id);
        cDebug(
            "co-op: player {} brought back to player {}, {:.1f} wu -> {:.1f} wu",
            info->player_idx,
            lead.player_idx,
            glm::distance(cam->camera.position, lead.eye),
            glm::distance(spot->first, lead.eye));
        p.template subsystem<GameEventBus>().inject(ev, &move);
        m_stray.erase(id);
    }

    /* Where the leader has just been, else right beside them: clear of
     * everyone, and out of an enemy's sight if any spot is */
    spawn_points::spot_t leader_spot(Proxy& p, coop::leader_t const& lead, u64 self)
    {
        std::vector<Vecf3> spots;
        for(auto it = m_trail.rbegin(); it != m_trail.rend(); ++it)
            if(glm::distance(*it, lead.eye) < trail_reach)
                if(auto const ground = ground_under(p, *it + Vecf3{0.f, 0.f, chest}, lead))
                    spots.push_back(*ground);
        for(u32 i = 0; i < 8; i++)
        {
            f32 const   turn = glm::two_pi<f32>() * f32(i) / 8.f;
            Vecf3 const at   = lead.eye + Vecf3{std::cos(turn), std::sin(turn), 0.f} * trail_step;
            if(!clear(p, lead.eye, at, lead))
                continue;
            if(auto const ground = ground_under(p, at, lead))
                spots.push_back(*ground);
        }
        std::erase_if(spots, [&](Vecf3 const& spot) { return taken(p, spot, self); });
        if(spots.empty())
            return std::nullopt;
        auto const hidden = std::find_if(
            spots.begin(), spots.end(), [&](Vecf3 const& spot) { return !watched(p, spot, lead); });
        auto const* cam = p.template get<PlayerCamera>(lead.id);
        return std::pair{hidden != spots.end() ? *hidden : spots.front(), spawn_points::facing_of(*cam)};
    }

    Physics::Raycast cast(Proxy& p, Vecf3 const& from, Vecf3 const& to, coop::leader_t const& lead)
    {
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{.from = from, .to = to, .ignore = lead.id, .ignore_also = lead.vehicle};
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        return ray;
    }

    bool clear(Proxy& p, Vecf3 const& from, Vecf3 const& to, coop::leader_t const& lead)
    {
        return !cast(p, from, to, lead).hit;
    }

    std::optional<Vecf3> ground_under(Proxy& p, Vecf3 const& at, coop::leader_t const& lead)
    {
        auto const ray = cast(p, at, at - Vecf3{0.f, 0.f, ground_reach}, lead);
        if(!ray.hit || ray.normal.z < ground_flat || p.template get<BipedStatus>(ray.entity_id))
            return std::nullopt;
        return ray.point;
    }

    bool taken(Proxy& p, Vecf3 const& spot, u64 self)
    {
        for(auto ent : p.template select<BipedStatus, Model>())
        {
            auto [status, model] = ent.components();
            Vecf3 const d        = model.position - spot;
            if(ent.id() != self && !status.dead && glm::length(Vecf2(d)) < spawn_points::clearance * .7f &&
               std::abs(d.z) < spawn_points::height)
                return true;
        }
        return false;
    }

    bool watched(Proxy& p, Vecf3 const& spot, coop::leader_t const& lead)
    {
        using team_t       = AllegianceState::team_t;
        auto const& sides  = p.template subsystem<AllegianceState>();
        Vecf3 const middle = spot + Vecf3{0.f, 0.f, chest};
        for(auto ent : p.template select<Actor, Model, BipedStatus>())
        {
            auto [actor, model, status] = ent.components();
            if(!actor.active() || status.dead || !sides.hostile(static_cast<team_t>(actor.team), team_t::player))
                continue;
            Vecf3 const eye = model.position + Vecf3{0.f, 0.f, chest};
            if(glm::distance(eye, middle) > sight_reach)
                continue;
            auto const ray = cast(p, middle, eye, lead);
            if(!ray.hit || ray.entity_id == ent.id())
                return true;
        }
        return false;
    }

    static constexpr f32 respawn_delay = 3.f; /* s */
    static constexpr f32 quiet_time    = 5.f; /* s without a player hurt */
    static constexpr f32 pull_delay    = 2.f; /* s past the pull range, for a script to move the rest itself */
    static constexpr f32 script_jump   = 5.f; /* wu between frames that only a teleport covers */
    static constexpr f32 trail_step    = 1.5f; /* wu between the leader's remembered spots */
    static constexpr f32 trail_reach   = 12.f; /* wu from the leader one is used */
    static constexpr size_t trail_length = 12;
    static constexpr f32 ground_reach  = 3.f;  /* wu down, from a vehicle's seat too */
    static constexpr f32 ground_flat   = .7f;  /* least upward normal stood on */
    static constexpr f32 chest         = .4f;  /* wu up */
    static constexpr f32 spot_lift     = .05f; /* wu */
    static constexpr f32 sight_reach   = 25.f; /* wu an enemy's view counts out to */

    std::unique_ptr<TickQueue>                                 m_ticks;
    std::shared_ptr<GameEventBus::queue_type<UnitKilledEvent>> m_kill_queue;
    std::shared_ptr<GameEventBus::queue_type<GameWonEvent>>    m_won_queue;
    std::shared_ptr<GameEventBus::queue_type<CheckpointEvent>> m_checkpoint_queue;
    std::shared_ptr<GameEventBus::queue_type<PlayerTeleportEvent>> m_teleport_queue;
    std::vector<u64>                                           m_teleports;
    std::vector<UnitKilledEvent>                               m_kills;
    std::shared_ptr<GameEventBus::queue_type<UnitRejoinedEvent>> m_rejoin_queue;
    std::vector<u64>                                           m_rejoins;
    std::optional<f32>                                         m_won;     /*!< Its music's seconds left */
    std::optional<f32>                                         m_leaving; /*!< Seconds until the next level */
    std::optional<f32>                                         m_asked; /*!< Longest timeout asked */
    bool                                                       m_cancel{false};

    u32                m_load_generation{0};
    std::map<u64, f32> m_waiting; /*!< Seconds left */
    std::map<u64, f32> m_health;  /*!< Body and shield last frame */
    f32                m_calm{quiet_time};
    bool               m_anyone_dead{false};
    bool               m_anyone_alive{false};
    bool               m_started{false};
    std::deque<Vecf3>    m_trail;  /*!< Ground the leader went over, newest last */
    u64                  m_trail_of{0};
    std::map<u64, Vecf3> m_last_at; /*!< Eyes last frame */
    std::map<u64, f32>   m_stray;  /*!< Seconds past the pull range */
    std::set<u64>        m_moved;  /*!< Teleported last frame, which the camera shows by now */
    std::set<u64>        m_held;   /*!< Moved by a script, left alone until near the leader */
    std::optional<f32> m_save_wait; /*!< Seconds left to find a quiet moment */
};

void alloc_campaign_controller(compo::EntityContainer& e)
{
    auto& mode   = e.register_subsystem_inplace<CampaignController>();
    auto& game   = e.subsystem_cast<GameEventBus>();
    mode.m_ticks = std::make_unique<TickQueue>(game);
    mode.m_kill_queue = game.addQueuedEventFunction<UnitKilledEvent>(
        0, [&mode](GameEvent&, UnitKilledEvent* kill) { mode.m_kills.push_back(*kill); });
    mode.m_teleport_queue = game.addQueuedEventFunction<PlayerTeleportEvent>(
        0, [&mode](GameEvent&, PlayerTeleportEvent* move) { mode.m_teleports.push_back(move->entity_id); });
    mode.m_rejoin_queue = game.addQueuedEventFunction<UnitRejoinedEvent>(
        0, [&mode](GameEvent&, UnitRejoinedEvent* back) { mode.m_rejoins.push_back(back->unit); });
    mode.m_won_queue = game.addQueuedEventFunction<GameWonEvent>(
        0, [&mode](GameEvent&, GameWonEvent* won) { mode.m_won = won->linger; });
    mode.m_checkpoint_queue = game.addQueuedEventFunction<CheckpointEvent>(
        0, [&mode](GameEvent&, CheckpointEvent* save) {
            if(save->cancel)
                mode.m_asked.reset(), mode.m_cancel = true;
            else
                mode.m_asked = CampaignController::sooner(mode.m_asked, save->timeout);
        });
}
