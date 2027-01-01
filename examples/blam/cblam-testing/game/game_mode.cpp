#include "game/game_mode.h"

#include "loading/blam_files.h"
#include "components.h"
#include "game/ctf.h"
#include "game/teleporters.h"
#include "game/variants.h"
#include "ui/ui_profile.h"
#include "data.h"
#include "game_events.h"
#include "network/networking.h"
#include "selected_version.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>

using GameModeManifest = compo::SubsystemManifest<
    type_list_t<const PlayerInfo, const PlayerCamera, const NetworkInfo, BipedStatus>,
    type_list_t<
        GameState,
        const GameSetup,
        GameEventBus,
        const NetworkState,
        const LoadingStatus,
        const LocalLobby,
        const BlamFiles<halo_version>>,
    empty_list_t>;

/* What every game has: its kind from the map, who is playing, and their
 * kills and deaths. The campaign and multiplayer controllers run the rest.
 * Only the authority decides; every peer is told the state */
struct GameModeSystem : compo::RestrictedSubsystem<GameModeSystem, GameModeManifest>
{
    using type  = GameModeSystem;
    using Proxy = compo::proxy_of<GameModeManifest>;

    GameModeSystem()
    {
        this->priority = 905;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        m_kill_queue->poll();
        auto kills = std::exchange(m_kills, {});
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded && !files.other_world)
        {
            if(m_load_generation != files.load_generation)
                m_in_play.clear();
            return;
        }
        auto&       state = p.template subsystem<GameState>();
        if(m_load_generation != files.load_generation)
            begin(p, state, files);
        if(p.template subsystem<NetworkState>().replica)
            return;
        join(p, state);
        rejoin(p);
        for(auto const& kill : kills)
            count(state, kill);
    }

    /* A new map, a new game */
    void begin(Proxy& p, GameState& state, BlamFiles<halo_version> const& files)
    {
        m_load_generation = files.load_generation;
        m_in_play.clear();
        auto const& setup = p.template subsystem<GameSetup>();
        auto const  type  = files.other_world ? files.other_world->type
                            : files.container.map ? files.container.map->map_type
                                                : blam::maptype_t::ui;
        state.kind = type == blam::maptype_t::multiplayer    ? GameState::kind_t::multiplayer
                     : type == blam::maptype_t::singleplayer ? GameState::kind_t::campaign
                                                             : GameState::kind_t::none;
        state.phase       = GameState::phase_t::playing;
        state.game_type   = setup.game_type;
        state.teams       = variants::team_play(setup);
        state.difficulty  = setup.difficulty;
        state.players.clear();
        state.team_scores = {};
        state.flags       = {};
        state.flag_reach  = .8f;
        state.winner      = -1;
        state.time_left   = -1.f;
        state.saves = state.reverts = 0;
        state.reverted_since_save = false;
        state.quiet  = true;
        state.saving = false;
    }

    /* Players are counted from when they are first in the game */
    void join(Proxy& p, GameState& state)
    {
        auto const& setup = p.template subsystem<GameSetup>();
        for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo>())
        {
            auto [info, cam, net] = player.components();
            /* A bot is in the game while it waits for a free start point */
            if(!(biped_shown(info, cam, net) || info.bot) || state.player(info.player_idx) || info.permissions.spectator)
                continue;
            /* A local seat plays on the team its controller chose; anyone
             * else joins the smaller team (a peer's seats number from 4n) */
            auto const pad  = p.template subsystem<LocalLobby>().slot_of(
                cam.keyboard.enabled, cam.controller.index, info.seat_idx);
            i16        team = 0;
            if(setup.game_type == GameSetup::game_type_t::infection)
                team = 0; /* everyone starts human; the rules infect one */
            else if(!info.is_remote() && pad < setup.seat_team.size())
                team = static_cast<i16>(setup.seat_team[pad] & 1);
            else
            {
                std::array<size_t, 2> sizes{};
                for(auto const& other : state.players)
                    if(other.team >= 0)
                        sizes[static_cast<size_t>(other.team & 1)]++;
                team = sizes[1] < sizes[0] ? 1 : 0;
            }
            state.players.push_back({
                .player_idx = info.player_idx,
                .team       = state.teams ? team : i16(-1),
            });
        }
    }

    /* A seat that left and came back starts over the way the game respawns
     * anyone: down until its turn, then at a spawn with a fresh loadout */
    void rejoin(Proxy& p)
    {
        for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo, BipedStatus>())
        {
            auto [info, cam, net, status] = player.components();
            if(info.is_remote())
                continue;
            /* Leaving is losing its controller, not being held out of play
             * (a host waiting on clients); only a seat that has played can
             * come back, once it is shown again */
            bool const shown = biped_shown(info, cam, net);
            auto       it    = m_in_play.find(player.id());
            if(it == m_in_play.end())
            {
                if(shown)
                    m_in_play[player.id()] = true;
                continue;
            }
            if(!cam.is_active() && !info.bot)
            {
                it->second = false;
                continue;
            }
            if(it->second || !shown)
                continue;
            it->second = true;
            if(status.dead)
                continue;
            status.dead = true;
            auto& game  = p.template subsystem<GameEventBus>();
            GameEvent         vitality_ev{.type = GameEvent::UnitVitality};
            UnitVitalityEvent vitality{
                .unit   = player.id(),
                .player = info.player_idx,
                .body   = status.body,
                .shield = status.shield,
                .dead   = true,
            };
            game.inject(vitality_ev, &vitality);
            GameEvent         ev{.type = GameEvent::UnitRejoined};
            UnitRejoinedEvent rejoined{.unit = player.id()};
            game.inject(ev, &rejoined);
        }
    }

    void count(GameState& state, UnitKilledEvent const& kill)
    {
        if(kill.player == ObjectHitEvent::no_player)
            return;
        if(auto* victim = state.player(kill.player))
            victim->deaths++;
        if(auto* killer = kill.killer != kill.player ? state.player(kill.killer) : nullptr)
            killer->kills++;
    }

    std::shared_ptr<GameEventBus::queue_type<UnitKilledEvent>> m_kill_queue;
    std::vector<UnitKilledEvent>                               m_kills;
    u32                                                        m_load_generation{0};
    std::map<u64, bool>                                        m_in_play; /*!< Local seats that have played, and whether still seated */
};

void alloc_game_mode(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<GameState>();
    auto& mode = e.register_subsystem_inplace<GameModeSystem>();
    auto& game = e.subsystem_cast<GameEventBus>();
    mode.m_kill_queue = game.addQueuedEventFunction<UnitKilledEvent>(
        0, [&mode](GameEvent&, UnitKilledEvent* kill) { mode.m_kills.push_back(*kill); });
    alloc_campaign_controller(e);
    alloc_multiplayer_controller(e);
    alloc_object_respawn(e);
    alloc_ctf_flags(e);
    alloc_teleporters(e);
}
