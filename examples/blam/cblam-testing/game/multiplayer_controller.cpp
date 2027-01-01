#include "game/save_state.h"
#include "game/game_mode.h"
#include "game/random.h"

#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "game_events.h"
#include "game/game_modes.h"
#include "game/hills.h"
#include "network/networking.h"
#include "physics.h"
#include "scripting/script_vm.h"
#include "selected_version.h"
#include "audio/sounds.h"
#include "player/spawn_points.h"
#include "ticks.h"
#include "ui/ui_profile.h"

#include <blam/volta/blam_globals.h>

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>
#include <random>
#include <set>

/* Sound entity ids for the announcer, one per line so a line restarts */
constexpr libc_types::u64 announcer_sound_base = 0x414e4e4f00000000ULL; /* 'ANNO' */
constexpr std::string_view juggernaut_marker   = "juggernaut";
constexpr std::string_view hill_marker         = "koth:hill";
/* How long a blocked capture stays known after the rules last saw it, s */
constexpr libc_types::f32 capture_blocked_hold = .5f;
/* A hill's reach, my picks: below and above its flags, and around a hill
 * of fewer than three */
constexpr std::string_view race_marker = "race:";
constexpr std::string_view target_marker = "target:";
/* How near a race checkpoint counts as reaching it, wu; my pick, wide for
 * vehicles */
constexpr libc_types::f32 checkpoint_reach = 3.f;
/* Where a seat's line comes from, inside the default reference distance so
 * it is no quieter: half ahead, most of the way to its side */
constexpr libc_types::f32 announcer_pan = .7f;
constexpr libc_types::f32 announcer_ahead = .5f;

using MultiplayerManifest = compo::SubsystemManifest<
    type_list_t<const PlayerInfo, const PlayerCamera, const BipedStatus, const Attachment, Model>,
    type_list_t<const GameRandom, 
        GameState,
        GameEventBus,
        PhysicsBus,
        const NetworkState,
        const LoadingStatus,
        const GameSetup,
        const PlayerProfile,
        const LocalLobby,
        const BlamFiles<halo_version>>,
    empty_list_t>;

/* Multiplayer is ruled by an in-memory HaloScript program for the game
 * type: kills wake it, and it gives out score and ends the game. The dead
 * come back after a delay at a free start point away from their enemies */
struct MultiplayerController
    : compo::RestrictedSubsystem<MultiplayerController, MultiplayerManifest>
{
    using type    = MultiplayerController;
    using Proxy   = compo::proxy_of<MultiplayerManifest>;
    using BC      = halo_version::bytecode_type;
    using vm_t    = script_vm::vm<BC>;
    using mode_op = game_modes::mode_op;

    MultiplayerController()
    {
        this->priority = 907;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        p.template subsystem<GameRandom>().sync(m_random, m_random_seen, "multiplayer");
        f32 dt    = 0.f;
        u32 steps = 0;
        for(auto const& tick : m_ticks->take())
        {
            dt += tick.seconds;
            steps++;
        }
        m_kill_queue->poll();
        m_rejoin_queue->poll();
        m_touch_queue->poll();
        auto touches = std::exchange(m_touches, {});
        auto kills   = std::exchange(m_kills, {});
        auto rejoins = std::exchange(m_rejoins, {});
        bool const  replica = p.template subsystem<NetworkState>().replica;
        auto const& files   = p.template subsystem<BlamFiles<halo_version>>();
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded && !files.other_world)
        {
            /* The game's rules go with its map */
            if(m_load_generation != files.load_generation)
            {
                m_waiting.clear();
                m_placed.clear();
                p.template subsystem<GameState>().start_spots.clear();
                m_vm.reset();
                m_local_vm.reset();
            }
            return;
        }
        auto&       state   = p.template subsystem<GameState>();
        m_state             = &state;
        if(m_load_generation != files.load_generation)
            begin(state, files, p.template subsystem<GameSetup>(), replica);
        /* No checkpoints in Halo 2 and 3 yet: their campaign's dead come back here */
        if(state.kind == GameState::kind_t::campaign && files.other_world && !replica)
        {
            for(auto const& kill : kills)
                if(kill.player != ObjectHitEvent::no_player)
                    m_waiting[kill.unit] = m_respawn_delay;
            m_claimed.clear();
            respawn(p, state, files, dt);
        }
        if(state.kind != GameState::kind_t::multiplayer)
            return;
        state.over_for = state.phase == GameState::phase_t::over ? state.over_for + dt : 0.f;
        announcer(p, state, dt, steps);
        team_colors(p, state);
        /* Every frame: a client may hear the game type after its map */
        auto const& setup  = p.template subsystem<GameSetup>();
        state.death_bonus  = option_of(setup, "death_bonus") != 0.f;
        state.kill_penalty = option_of(setup, "kill_penalty") != 0.f;
        state.indicator    = static_cast<GameState::indicator_t>(
            std::clamp(static_cast<i32>(option_of(setup, "indicator", 1.f)), 0, 2));
        state.friend_marks = option_of(setup, "friend_marks", 1.f) != 0.f;
        auto const choice  = [&setup](std::string_view name, i32 last) {
            return std::clamp(static_cast<i32>(option_of(setup, name)), 0, last);
        };
        state.trait_with    = static_cast<GameState::trait_t>(choice("trait_with", 3));
        state.trait_without = static_cast<GameState::trait_t>(choice("trait_without", 3));
        state.assault       = choice("assault", 1) != 0;
        state.odd_man_out   = choice("odd_man_out", 1) != 0;
        state.rally         = choice("rally", 1) != 0;
        state.laps          = static_cast<i16>(option_of(setup, "score_limit", 3.f));
        /* Only for up to four, as the editor says */
        state.infinite_grenades = choice("infinite_grenades", 1) != 0 && state.players.size() <= 4;
        state.random_ball   = choice("random_start", 1) != 0;
        state.ball_speed    = static_cast<GameState::ball_speed_t>(choice("ball_speed", 2));
        if(replica)
            return;
        for(auto const& kill : kills)
            killed(state, kill);
        for(u64 unit : rejoins)
            m_waiting[unit] = m_respawn_delay;
        m_proxy = &p;
        hold_hill(p, state);
        if((state.capture_blocked_for -= dt) <= 0.f)
            state.capture_blocked = -1;
        run_track(p, state);
        run_targets(p, state);
        mark_balls(state);
        for(auto const& touch : touches)
            touched(state, touch);
        /* Once a game tick, so the rules' sleeps are in ticks */
        for(u32 i = 0; m_vm && state.phase == GameState::phase_t::playing && i < steps; i++)
            m_vm->tick();
        m_proxy = nullptr;
        if(state.time_left > 0.f && (state.time_left -= dt) <= 0.f)
        {
            state.time_left = 0.f;
            over(state);
        }
        m_claimed.clear();
        respawn(p, state, files, dt);
        place(p, state, files);
    }

    static f32 option_of(GameSetup const& setup, std::string_view name, f32 out = 0.f)
    {
        for(auto const* from : {&setup.variant_options, &setup.options})
            for(auto const& [key, value] : *from)
                if(key == name)
                    out = std::strtof(value.c_str(), nullptr);
        return out;
    }

    void begin(GameState& state, BlamFiles<halo_version> const& files, GameSetup const& setup, bool replica)
    {
        m_load_generation = files.load_generation;
        m_waiting.clear();
        m_placed.clear();
        state.start_spots.clear();
        m_last_spot.clear();
        m_deaths.clear();
        /* Lives and respawn growth are the engine's, by the variant's word */
        auto const option = [&setup](std::string_view name, f32 out = 0.f) { return option_of(setup, name, out); };
        m_lives          = static_cast<i32>(option("lives"));
        state.no_tracker = option("no_tracker") != 0.f;
        state.player_health = option("health") > 0.f ? option("health") : 1.f;
        m_rally             = option("rally") != 0.f;
        m_any_order         = option("any_order") != 0.f;
        m_team_scoring = static_cast<team_scoring_t>(std::clamp(static_cast<i32>(option("team_scoring")), 0, 2));
        state.unseen     = static_cast<GameState::unseen_t>(std::clamp(static_cast<i32>(option("unseen")), 0, 1));
        state.shields    = option("shields", 1.f) != 0.f;
        m_suicide_penalty = option("suicide_penalty", penalty_delay);
        m_growth          = option("respawn_growth");
        m_odd_man_out     = option("odd_man_out") != 0.f;
        m_extra.clear();
        m_odd_man.reset();
        m_vm.reset();
        m_local_vm.reset();
        m_seen.clear();
        m_kill_times.clear();
        m_streaks.clear();
        m_over = false;
        m_respawn_delay       = default_delay;
        if(replica)
            return;
        state.vehicle_respawn = GameState::default_vehicle_respawn;
        if(state.kind != GameState::kind_t::multiplayer)
            return;
        m_program = game_modes::rules_for<BC>(setup);
        m_vm      = std::make_unique<vm_t>();
        m_vm->load(
            semantic::Span<vm_t::node_t const>(m_program.nodes.data(), m_program.nodes.size()),
            m_program.segment(),
            m_program.scripts(),
            semantic::Span<blam::hsc::global const>(m_program.globals.data(), m_program.globals.size()),
            [this](BC opcode, vm_t::node_t const&, std::vector<script_vm::value_t>& args, vm_t::thread_t&) {
                return native(*m_state, opcode, args);
            });
        configure(*m_vm, setup);
        state.juggernaut  = -1;
        /* Oddball's Juggernaut variant counts kills */
        auto const* ball_type = m_vm->global("ball_type");
        state.timed           = setup.game_type == GameSetup::game_type_t::koth ||
                      (setup.game_type == GameSetup::game_type_t::oddball && (!ball_type || ball_type->as_real() != 2.f));
        state.hill        = -1;
        state.hill_holder = -1;
        /* TODO: Halo 2 and 3's own hills and checkpoints */
        m_hills.clear();
        m_track.clear();
        if(!files.other_world)
        {
            build_hills(files);
            build_track(files);
        }
        m_race_next.clear();
        m_touched.clear();
        m_rally_goal = 0;
        m_at_checkpoint.clear();
        m_targets.clear();
        m_balls.clear();
        m_ball_count = std::clamp(static_cast<i32>(option("ball_count", 1.f)), 1, 16);
    }

    /* ---- Oddball without a ball ---- */

    i32 free_balls() const
    {
        i32 out = m_ball_count;
        for(auto const& [_, n] : m_balls)
            out -= n;
        return out;
    }

    /* Everyone sees who is it, as the game type has it */
    void mark_balls(GameState& state)
    {
        std::erase_if(m_balls, [&](auto const& held) { return held.second <= 0 || !state.player(held.first); });
        auto navs = state.nav_points;
        std::erase_if(navs, [](auto const& nav) { return nav.flag == juggernaut_marker; });
        i32 most = 0;
        i32 it   = -1;
        for(auto const& [idx, n] : m_balls)
        {
            if(n > most)
            {
                most = n;
                it   = static_cast<i32>(idx);
            }
            navs.push_back({
                .arrow  = state.objective_arrow(),
                .flag   = std::string(juggernaut_marker),
                .unit   = static_cast<i32>(idx),
                .offset = .6f,
                .team   = static_cast<i16>(blam::scn::unit::team_t::player),
            });
        }
        state.juggernaut = it;
        if(navs != state.nav_points)
            state.nav_points = std::move(navs);
    }

    /* ---- Slayer's kill in order ---- */

    /* Anyone but them, their team and who they had, if there is a choice;
     * at random, my pick */
    void next_target(GameState const& state, u32 idx)
    {
        auto const*      self = state.player(idx);
        auto const       it   = m_targets.find(idx);
        i32 const        had  = it != m_targets.end() ? it->second : -1;
        std::vector<i32> picks;
        for(auto const& other : state.players)
            if(self && target_for(*self, other) && static_cast<i32>(other.player_idx) != had)
                picks.push_back(static_cast<i32>(other.player_idx));
        if(!picks.empty())
            m_targets[idx] = picks[std::uniform_int_distribution<size_t>(0, picks.size() - 1)(m_random)];
    }

    static bool target_for(GameState::player_t const& self, GameState::player_t const& other)
    {
        return other.player_idx != self.player_idx && (self.team < 0 || other.team != self.team);
    }

    /* Everyone is after someone, whose marker only they see, and not while
     * that one is dead */
    void run_targets(Proxy& p, GameState& state)
    {
        auto const* in_order = m_vm ? m_vm->global("kill_in_order") : nullptr;
        if(!in_order || in_order->as_real() == 0.f || state.phase != GameState::phase_t::playing)
            return;
        std::set<i32> alive;
        for(auto ent : p.template select<PlayerInfo, BipedStatus>())
            if(!ent.template get<BipedStatus>().dead)
                alive.insert(static_cast<i32>(ent.template get<PlayerInfo>().player_idx));
        auto navs = state.nav_points;
        std::erase_if(navs, [](auto const& nav) { return nav.flag.starts_with(target_marker); });
        for(auto const& player : state.players)
        {
            auto const  had    = m_targets.find(player.player_idx);
            auto const* target = had != m_targets.end() ? state.player(static_cast<u32>(had->second)) : nullptr;
            if(!target || !target_for(player, *target))
            {
                m_targets.erase(player.player_idx);
                next_target(state, player.player_idx);
            }
            auto const now = m_targets.find(player.player_idx);
            if(now == m_targets.end() || !alive.contains(now->second))
                continue;
            navs.push_back({
                .arrow  = state.objective_arrow(),
                .flag   = std::string(target_marker) + std::to_string(player.player_idx),
                .unit   = now->second,
                .offset = .6f,
                .player = static_cast<i32>(player.player_idx),
            });
        }
        if(navs != state.nav_points)
            state.nav_points = std::move(navs);
    }

    /* ---- Race ---- */

    /* The race_track flags, in their index order */
    void build_track(BlamFiles<halo_version> const& files)
    {
        m_track.clear();
        m_track_revision = files.flags_revision;
        std::vector<std::pair<u16, Vecf3>> points;
        for(auto const& flag : files.netgame_flags)
            if(flag.type == blam::scn::multiplayer_flag::flag_type_t::race_track)
                points.emplace_back(flag.team_index, flag.pos);
        std::stable_sort(points.begin(), points.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        for(auto const& [_, at] : points)
            m_track.push_back(at);
    }

    /* A player reaching the checkpoint they go for: the rules hear it once
     * as they arrive. Each is shown the way to theirs */
    void run_track(Proxy& p, GameState& state)
    {
        /* Forge moved a checkpoint */
        if(auto const& files = p.template subsystem<BlamFiles<halo_version>>();
           !files.other_world && m_track_revision != files.flags_revision)
            build_track(files);
        if(state.game_type != GameSetup::game_type_t::race || m_track.empty() || !m_vm ||
           state.phase != GameState::phase_t::playing)
            return;
        rank_teams(state);
        std::set<u32> arrived;
        for(auto ent : p.template select<PlayerInfo, Model>())
        {
            auto const* status = p.template get<BipedStatus>(ent.id());
            u32 const   idx    = ent.template get<PlayerInfo>().player_idx;
            if((status && status->dead) || !state.player(idx))
                continue;
            auto const open = goals(idx);
            auto const at   = std::find_if(open.begin(), open.end(), [&](size_t c) {
                return glm::distance(ent.template get<Model>().position, m_track[c]) <= checkpoint_reach;
            });
            if(at == open.end())
                continue;
            m_reached = *at;
            arrived.insert(idx);
            if(m_at_checkpoint.contains(idx))
                continue;
            if(auto* slot = m_vm->global("event_player"))
                *slot = script_vm::value_t::number(blam::hsc::type_t::short_, static_cast<f32>(idx));
            m_vm->wake("on_checkpoint");
            m_vm->tick();
        }
        m_at_checkpoint = std::move(arrived);

        auto navs = state.nav_points;
        std::erase_if(navs, [](auto const& nav) { return nav.flag.starts_with(race_marker); });
        for(auto const& player : state.players)
            for(size_t const goal : goals(player.player_idx))
                navs.push_back({
                    .arrow    = state.objective_arrow(),
                    .flag     = std::string(race_marker) + std::to_string(player.player_idx),
                    .position = m_track[goal],
                    .offset   = .6f,
                    .player   = static_cast<i32>(player.player_idx),
                });
        if(navs != state.nav_points)
            state.nav_points = std::move(navs);
    }

    /* The checkpoints a player may go for: the next in order, in a rally
     * the one everyone goes for, in any order all not yet touched this lap */
    std::vector<size_t> goals(u32 idx)
    {
        if(m_rally)
            return {m_rally_goal % m_track.size()};
        if(!m_any_order)
            return {static_cast<size_t>(m_race_next[idx]) % m_track.size()};
        std::vector<size_t> out;
        auto const&         touched = m_touched[idx];
        for(size_t c = 0; c < m_track.size(); c++)
            if(!touched.contains(c))
                out.push_back(c);
        return out;
    }

    /* A racing team stands by its last member, its first or all of them */
    void rank_teams(GameState& state) const
    {
        if(!state.teams)
            return;
        for(size_t t = 0; t < state.team_scores.size(); t++)
        {
            std::optional<i16> score;
            for(auto const& player : state.players)
                if(player.team == static_cast<i16>(t))
                    score = !score                                           ? player.score
                            : m_team_scoring == team_scoring_t::minimum ? std::min(*score, player.score)
                            : m_team_scoring == team_scoring_t::maximum ? std::max(*score, player.score)
                                                                        : static_cast<i16>(*score + player.score);
            state.team_scores[t] = score.value_or(0);
        }
    }

    /* ---- King of the hill ---- */

    void build_hills(BlamFiles<halo_version> const& files)
    {
        m_hills = hills::of(files);
    }

    /* Who is in the hill in play, for the rules and everyone's announcer */
    void hold_hill(Proxy& p, GameState& state)
    {
        if(state.game_type != GameSetup::game_type_t::koth || state.hill < 0 ||
           static_cast<size_t>(state.hill) >= m_hills.size())
        {
            state.hill_holder = -1;
            return;
        }
        auto const&   hill = m_hills[static_cast<size_t>(state.hill)];
        std::set<i32> sides;
        i16           holder = -1;
        m_in_hill.clear();
        for(auto ent : p.template select<PlayerInfo, Model>())
        {
            auto const* status = p.template get<BipedStatus>(ent.id());
            if((status && status->dead) || !hill.holds(ent.template get<Model>().position))
                continue;
            u32 const   idx    = ent.template get<PlayerInfo>().player_idx;
            auto const* player = state.player(idx);
            sides.insert(state.teams && player ? player->team : static_cast<i32>(idx));
            holder = static_cast<i16>(idx);
            m_in_hill.insert(idx);
        }
        state.hill_holder = sides.size() > 1 ? GameState::contested : holder;
    }

    void place_hill(GameState& state, i32 index)
    {
        state.hill = index >= 0 && static_cast<size_t>(index) < m_hills.size() ? static_cast<i16>(index) : -1;
        auto navs  = state.nav_points;
        std::erase_if(navs, [](auto const& nav) { return nav.flag == hill_marker; });
        if(state.hill >= 0)
            navs.push_back({
                .arrow    = state.objective_arrow(),
                .flag     = std::string(hill_marker),
                .position = m_hills[static_cast<size_t>(state.hill)].centre,
                .offset   = .6f,
                .team     = static_cast<i16>(blam::scn::unit::team_t::player),
            });
        state.nav_points = std::move(navs);
    }

    /* --game-option name=value: any global of the program by that name */
    static void configure(vm_t& vm, GameSetup const& setup)
    {
        using blam::hsc::type_t;
        auto options = setup.variant_options;
        options.insert(options.end(), setup.options.begin(), setup.options.end());
        for(auto const& [name, text] : options)
        {
            auto* slot = vm.global(name);
            if(!slot)
                continue;
            if(slot->type == type_t::bool_)
                *slot = script_vm::value_t::boolean(text == "true" || text == "1" || text == "yes");
            else
                *slot = script_vm::value_t::number(slot->type, std::strtof(text.c_str(), nullptr));
            cDebug("Game option {} = {}", name, text);
        }
    }

    /* ---- The announcer, on every peer for its own players ---- */

    /* Started once the game is known here, so a peer joining late hears the
     * game type; it sees its players' kills and deaths as they are told */
    void announcer(Proxy& p, GameState const& state, f32 dt, u32 steps)
    {
        m_clock += dt;
        /* Started from what everyone is told: a peer waits for the scores */
        if(!m_local_vm && state.players.empty())
            return;
        if(!m_local_vm)
        {
            m_local_program = game_modes::announcer_for<BC>(state.game_type);
            m_local_vm      = std::make_unique<vm_t>();
            m_local_vm->load(
                semantic::Span<vm_t::node_t const>(m_local_program.nodes.data(), m_local_program.nodes.size()),
                m_local_program.segment(),
                m_local_program.scripts(),
                semantic::Span<blam::hsc::global const>(
                    m_local_program.globals.data(), m_local_program.globals.size()),
                [this](BC opcode, vm_t::node_t const&, std::vector<script_vm::value_t>& args, vm_t::thread_t&) {
                    return local_native(*m_state, opcode, args);
                });
            configure(*m_local_vm, p.template subsystem<GameSetup>());
            /* What happened before it started is not news */
            for(auto const& player : state.players)
                m_seen[player.player_idx] = {player.kills, player.deaths};
        }
        m_game = &p.template subsystem<GameEventBus>();
        std::set<u32> mine;
        for(auto ent : p.template select<PlayerInfo>())
            if(auto const& info = ent.template get<PlayerInfo>(); info.is_local_seat())
                mine.insert(info.player_idx);
        for(u32 idx : mine)
        {
            auto const* player = state.player(idx);
            if(!player)
                continue;
            auto& seen = m_seen.try_emplace(idx, seen_t{player->kills, player->deaths}).first->second;
            if(player->deaths > seen.deaths)
                m_streaks[idx] = 0;
            i16 const fresh = player->kills - seen.kills;
            seen = {player->kills, player->deaths};
            if(fresh <= 0)
                continue;
            auto& times = m_kill_times[idx];
            for(i16 k = 0; k < fresh; k++)
                times.push_back(m_clock);
            std::erase_if(times, [this](f32 at) { return m_clock - at > kill_memory; });
            m_streaks[idx] += fresh;
            if(auto* slot = m_local_vm->global("event_player"))
                *slot = script_vm::value_t::number(blam::hsc::type_t::short_, static_cast<f32>(idx));
            m_local_vm->wake("on_local_kill");
            m_speaking_for = idx;
            m_local_vm->tick();
            m_speaking_for.reset();
        }
        if(state.phase == GameState::phase_t::over && !std::exchange(m_over, true))
            m_local_vm->wake("on_game_over");
        /* Once a game tick, as the rules */
        for(u32 i = 0; i < steps; i++)
            m_local_vm->tick();
    }

    script_vm::value_t local_native(GameState const& state, BC opcode, std::vector<script_vm::value_t>& args)
    {
        using script_vm::value_t;
        using blam::hsc::type_t;
        auto arg = [&args](size_t i) { return i < args.size() ? args[i].as_real() : 0.f; };
        switch(static_cast<mode_op>(static_cast<u16>(opcode)))
        {
        case mode_op::announce: {
            GameEvent     ev{.type = GameEvent::Announce};
            AnnounceEvent say{.sound = static_cast<u16>(arg(0)), .player = m_speaking_for};
            m_game->inject(ev, &say);
            return {};
        }
        case mode_op::teams:
            return value_t::boolean(state.teams);
        case mode_op::flag_taken: {
            auto const t = static_cast<size_t>(std::max(arg(0), 0.f));
            return value_t::boolean(t < state.flags.size() && state.flags[t].taken);
        }
        case mode_op::hill_holder:
            return value_t::number(type_t::short_, state.hill_holder);
        case mode_op::hill_index:
            return value_t::number(type_t::short_, state.hill);
        case mode_op::capture_blocked:
            return value_t::number(type_t::short_, state.capture_blocked);
        case mode_op::team_score: {
            auto const t = static_cast<size_t>(std::max(arg(0), 0.f));
            return value_t::number(type_t::short_, t < state.team_scores.size() ? state.team_scores[t] : 0);
        }
        case mode_op::kills_within: {
            auto const it = arg(0) >= 0.f ? m_kill_times.find(static_cast<u32>(arg(0))) : m_kill_times.end();
            i16 count = 0;
            if(it != m_kill_times.end())
                for(f32 at : it->second)
                    count += m_clock - at <= arg(1);
            return value_t::number(type_t::short_, count);
        }
        case mode_op::kill_streak: {
            auto const it = arg(0) >= 0.f ? m_streaks.find(static_cast<u32>(arg(0))) : m_streaks.end();
            return value_t::number(type_t::short_, it != m_streaks.end() ? it->second : 0);
        }
        default:
            return {};
        }
    }

    /* ---- What the rules may do ---- */

    script_vm::value_t native(GameState& state, BC opcode, std::vector<script_vm::value_t>& args)
    {
        using script_vm::value_t;
        using blam::hsc::type_t;
        auto arg = [&args](size_t i) { return i < args.size() ? args[i].as_real() : 0.f; };
        auto who = [&](size_t i) { return state.player(static_cast<u32>(arg(i))); };
        auto const op = static_cast<mode_op>(static_cast<u16>(opcode));
        switch(op)
        {
        case mode_op::score_add:
            if(auto* player = arg(0) >= 0.f ? who(0) : nullptr)
            {
                player->score += static_cast<i16>(arg(1));
                if(state.game_type == GameSetup::game_type_t::race)
                    rank_teams(state);
                else if(player->team >= 0)
                    state.team_scores[player->team] += static_cast<i16>(arg(1));
            }
            return {};
        case mode_op::player_score: {
            auto const* player = arg(0) >= 0.f ? who(0) : nullptr;
            return value_t::number(type_t::short_, player ? player->score : 0);
        }
        case mode_op::leader_score:
            return value_t::number(type_t::short_, leader(state).second);
        case mode_op::same_team: {
            auto const *a = arg(0) >= 0.f ? who(0) : nullptr, *b = arg(1) >= 0.f ? who(1) : nullptr;
            return value_t::boolean(a && b && a != b && a->team >= 0 && a->team == b->team);
        }
        case mode_op::game_over:
            over(state);
            return {};
        case mode_op::respawn_delay_set:
            m_respawn_delay = std::max(arg(0), 0.f);
            return {};
        case mode_op::time_limit_set:
            state.time_left = arg(0) > 0.f ? arg(0) : -1.f;
            return {};
        case mode_op::vehicle_respawn_set:
            state.vehicle_respawn = arg(0);
            return {};
        case mode_op::flag_give:
        case mode_op::flag_reset:
        case mode_op::flag_remove: {
            GameEvent        ev{.type = GameEvent::FlagCommand};
            FlagCommandEvent command{
                .kind   = op == mode_op::flag_give    ? FlagCommandEvent::give
                          : op == mode_op::flag_remove ? FlagCommandEvent::remove
                                                       : FlagCommandEvent::reset,
                .team   = static_cast<u16>(arg(0)),
                .player = static_cast<u32>(arg(1)),
            };
            if(arg(0) >= 0.f && (op != mode_op::flag_give || arg(1) >= 0.f))
                m_game->inject(ev, &command);
            return {};
        }
        case mode_op::flag_taken:
        case mode_op::flag_carrier:
        case mode_op::flag_idle: {
            auto const t = static_cast<size_t>(std::max(arg(0), 0.f));
            if(t >= state.flags.size())
                return op == mode_op::flag_taken ? value_t::boolean(false)
                                                 : value_t::number(type_t::short_, -1);
            auto const& flag = state.flags[t];
            if(op == mode_op::flag_taken)
                return value_t::boolean(flag.taken);
            if(op == mode_op::flag_idle)
                return value_t::number(type_t::real_, flag.idle);
            return value_t::number(type_t::short_, static_cast<f32>(flag.carrier));
        }
        case mode_op::flag_reach_set:
            state.flag_reach = std::max(arg(0), 0.f);
            return {};
        case mode_op::race_count:
            return value_t::number(type_t::short_, static_cast<f32>(m_track.size()));
        case mode_op::race_next:
            return value_t::number(type_t::short_, arg(0) >= 0.f ? m_race_next[static_cast<u32>(arg(0))] : -1);
        case mode_op::race_advance:
            if(arg(0) >= 0.f && !m_track.empty())
            {
                auto&     next  = m_race_next[static_cast<u32>(arg(0))];
                i16 const count = static_cast<i16>(m_track.size());
                /* A rally's next flag point is any other, at random, for everyone */
                if(m_rally && count > 1)
                    m_rally_goal = (m_rally_goal + 1 + std::uniform_int_distribution<size_t>(0, m_track.size() - 2)(m_random)) %
                                   m_track.size();
                else if(m_any_order)
                {
                    auto& touched = m_touched[static_cast<u32>(arg(0))];
                    touched.insert(m_reached);
                    if(touched.size() >= m_track.size())
                        touched.clear();
                    next = static_cast<i16>(touched.size());
                } else
                    next = static_cast<i16>((next + 1) % count);
            }
            return {};
        case mode_op::capture_blocked_set:
            state.capture_blocked     = arg(0) >= 0.f ? static_cast<i16>(arg(0)) : i16(-1);
            state.capture_blocked_for = capture_blocked_hold;
            return {};
        case mode_op::hill_count:
            return value_t::number(type_t::short_, static_cast<f32>(m_hills.size()));
        case mode_op::hill_set:
            place_hill(state, static_cast<i32>(arg(0)));
            return {};
        case mode_op::hill_score:
            if(state.hill < 0 || (state.teams && state.hill_holder < 0))
                return {};
            for(u32 const idx : m_in_hill)
                if(auto* player = state.player(idx))
                    player->score++;
            if(auto const* player = state.teams ? state.player(static_cast<u32>(state.hill_holder)) : nullptr;
               player && player->team >= 0)
                state.team_scores[static_cast<size_t>(player->team)]++;
            return {};
        case mode_op::hill_next:
            if(auto const n = static_cast<i32>(m_hills.size()); n > 1)
                place_hill(state, (state.hill + 1 + std::uniform_int_distribution<i32>(0, n - 2)(m_random)) % n);
            return {};
        case mode_op::hill_holder:
            return value_t::number(type_t::short_, state.hill_holder);
        case mode_op::hill_index:
            return value_t::number(type_t::short_, state.hill);
        case mode_op::ball_take:
            if(arg(0) >= 0.f && free_balls() > 0)
                m_balls[static_cast<u32>(arg(0))]++;
            mark_balls(state);
            return {};
        case mode_op::balls_drop:
            if(arg(0) >= 0.f)
                m_balls.erase(static_cast<u32>(arg(0)));
            mark_balls(state);
            return {};
        case mode_op::balls_held: {
            auto const it = arg(0) >= 0.f ? m_balls.find(static_cast<u32>(arg(0))) : m_balls.end();
            return value_t::number(type_t::short_, it != m_balls.end() ? static_cast<f32>(it->second) : 0.f);
        }
        case mode_op::balls_score:
            for(auto const& [idx, n] : m_balls)
                if(auto* player = state.player(idx))
                {
                    player->score += static_cast<i16>(n);
                    if(player->team >= 0)
                        state.team_scores[player->team] += static_cast<i16>(n);
                }
            return {};
        case mode_op::team_set:
            if(auto* player = arg(0) >= 0.f ? who(0) : nullptr)
                player->team = static_cast<i16>(arg(1));
            return {};
        case mode_op::team_count: {
            i16 n = 0;
            for(auto const& player : state.players)
                n += player.team == static_cast<i16>(arg(0));
            return value_t::number(type_t::short_, n);
        }
        case mode_op::random_player: {
            if(state.players.empty())
                return value_t::number(type_t::short_, -1.f);
            auto const pick = std::uniform_int_distribution<size_t>(0, state.players.size() - 1)(m_random);
            return value_t::number(type_t::short_, static_cast<f32>(state.players[pick].player_idx));
        }
        case mode_op::target_of: {
            auto const it = arg(0) >= 0.f ? m_targets.find(static_cast<u32>(arg(0))) : m_targets.end();
            return value_t::number(type_t::short_, it != m_targets.end() ? static_cast<f32>(it->second) : -1.f);
        }
        case mode_op::target_next:
            if(arg(0) >= 0.f)
                next_target(state, static_cast<u32>(arg(0)));
            return {};
        case mode_op::team_of: {
            auto const* player = arg(0) >= 0.f ? who(0) : nullptr;
            return value_t::number(type_t::short_, player ? player->team : -1);
        }
        case mode_op::player_near_base: {
            auto const t = static_cast<size_t>(std::max(arg(1), 0.f));
            if(arg(0) < 0.f || t >= state.flags.size() || !state.flags[t].placed || !m_proxy)
                return value_t::boolean(false);
            for(auto ent : m_proxy->template select<PlayerInfo, Model>())
                if(ent.template get<PlayerInfo>().player_idx == static_cast<u32>(arg(0)))
                    return value_t::boolean(
                        glm::distance(ent.template get<Model>().position, state.flags[t].base) < arg(2));
            return value_t::boolean(false);
        }
        default:
            return {};
        }
    }

    /* The best team or player and their score */
    static std::pair<i32, i16> leader(GameState const& state)
    {
        std::pair<i32, i16> best{-1, std::numeric_limits<i16>::min()};
        if(state.teams)
        {
            for(i32 t = 0; t < static_cast<i32>(state.team_scores.size()); t++)
                if(state.team_scores[t] > best.second)
                    best = {t, state.team_scores[t]};
        } else
            for(auto const& player : state.players)
                if(player.score > best.second)
                    best = {static_cast<i32>(player.player_idx), player.score};
        if(best.first < 0)
            best.second = 0;
        return best;
    }

    static void over(GameState& state)
    {
        if(state.phase == GameState::phase_t::over)
            return;
        state.phase  = GameState::phase_t::over;
        state.winner = leader(state).first;
        /* Infection: any human standing at the end holds out */
        if(state.game_type == GameSetup::game_type_t::infection)
            state.winner = std::any_of(state.players.begin(), state.players.end(), [](auto const& player) {
                               return player.team == 0;
                           })
                               ? 0
                               : GameState::infected_team;
    }

    /* ---- Deaths ---- */

    void killed(GameState& state, UnitKilledEvent const& kill)
    {
        if(kill.player == ObjectHitEvent::no_player)
            return;
        /* A suicide or betrayal waits longer to come back; out of lives, not at all */
        i32 const  deaths  = ++m_deaths[kill.player];
        auto const* killer = state.player(kill.killer);
        auto const* victim = state.player(kill.player);
        bool const suicide = kill.killer == kill.player;
        bool const betrayal = !suicide && state.teams && killer && victim && killer->team >= 0 &&
                              killer->team == victim->team;
        /* Respawn growth: each death adds to the wait, each kill takes off */
        if(m_growth > 0.f)
        {
            m_extra[kill.player] += m_growth;
            if(killer && !suicide && !betrayal)
                m_extra[kill.killer] = std::max(m_extra[kill.killer] - m_growth, 0.f);
        }
        f32 const penalty = suicide ? m_suicide_penalty : betrayal ? penalty_delay : 0.f;
        if(m_lives <= 0 || deaths < m_lives)
        {
            m_waiting[kill.unit] = m_respawn_delay + m_extra[kill.player] + penalty;
            cDebug("Player {} respawns in {} s (growth {} s, penalty {} s)",
                   kill.player, m_waiting[kill.unit], m_extra[kill.player], penalty);
        } else
            last_standing(state);
        /* Odd man out: the last to die waits on someone else dying */
        if(m_odd_man_out && m_odd_man != kill.player)
        {
            m_odd_man = kill.player;
            cDebug("Player {} is the odd man out", kill.player);
        }
        if(m_game)
        {
            GameEvent     ev{.type = GameEvent::KillFeed};
            KillFeedEvent feed{.victim = kill.player, .killer = kill.killer, .cause = kill.cause};
            m_game->inject(ev, &feed);
        }
        if(!m_vm || state.phase != GameState::phase_t::playing)
            return;
        auto set = [this](std::string_view name, u32 player) {
            if(auto* slot = m_vm->global(name))
                *slot = script_vm::value_t::number(
                    blam::hsc::type_t::short_,
                    player == ObjectHitEvent::no_player ? -1.f : static_cast<f32>(player));
        };
        set("event_killer", kill.killer);
        set("event_victim", kill.player);
        m_vm->wake("on_unit_killed");
        m_vm->tick();
    }

    /* With lives: the last player, or the last team, with any left wins */
    void last_standing(GameState& state)
    {
        if(state.phase != GameState::phase_t::playing || state.players.size() < 2)
            return;
        std::set<i32> sides;
        i32           last = -1;
        for(auto const& player : state.players)
            if(m_deaths[player.player_idx] < m_lives)
            {
                sides.insert(state.teams ? player.team : static_cast<i32>(player.player_idx));
                last = state.teams ? player.team : static_cast<i32>(player.player_idx);
            }
        if(sides.size() > 1)
            return;
        over(state);
        state.winner = last;
    }

    /* A player reached a flag on the ground: the rules say what that does */
    void touched(GameState const& state, FlagTouchEvent const& touch)
    {
        if(!m_vm || state.phase != GameState::phase_t::playing)
            return;
        auto set = [this](std::string_view name, f32 value) {
            if(auto* slot = m_vm->global(name))
                *slot = script_vm::value_t::number(blam::hsc::type_t::short_, value);
        };
        set("event_player", static_cast<f32>(touch.player));
        set("event_team", static_cast<f32>(touch.team));
        m_vm->wake("on_flag_touched");
        m_vm->tick();
    }

    void respawn(Proxy& p, GameState const& state, BlamFiles<halo_version> const& files, f32 dt)
    {
        if(state.phase == GameState::phase_t::over)
            return;
        for(auto it = m_waiting.begin(); it != m_waiting.end();)
        {
            auto const* status = p.template get<BipedStatus>(it->first);
            auto const* info   = p.template get<PlayerInfo>(it->first);
            if(!status || !info || !status->dead)
            {
                it = m_waiting.erase(it);
                continue;
            }
            bool const odd  = m_odd_man == info->player_idx && state.players.size() > 1;
            auto const spot = (it->second -= dt) > 0.f || odd ? spawn_points::spot_t{}
                                                              : spot_for(p, state, files, *info);
            if(!spot)
            {
                ++it;
                continue;
            }
            GameEvent        ev{.type = GameEvent::RespawnUnit};
            RespawnUnitEvent respawn{.unit = it->first, .position = spot->first, .facing = spot->second};
            p.template subsystem<GameEventBus>().inject(ev, &respawn);
            it = m_waiting.erase(it);
        }
    }

    /* A team game puts each player first at one of its team's start points, and a
     * bot waits out of play until a start point is free */
    void place(Proxy& p, GameState& state, BlamFiles<halo_version> const& files)
    {
        if(state.phase == GameState::phase_t::over)
            return;
        for(auto ent : p.template select<PlayerInfo, BipedStatus>())
        {
            auto [info, status] = ent.components();
            if(!state.teams && !(info.bot && !info.spawned))
                continue;
            if(status.dead || !state.player(info.player_idx) || m_placed.contains(info.player_idx))
                continue;
            auto const spot = spot_for(p, state, files, info);
            if(!spot)
                continue;
            m_placed.insert(info.player_idx);
            /* A player still held by the network is let go there too */
            state.start_spots[info.player_idx] = *spot;
            GameEvent        ev{.type = GameEvent::RespawnUnit};
            RespawnUnitEvent respawn{
                .unit = ent.id(), .position = spot->first, .facing = spot->second, .place = true};
            p.template subsystem<GameEventBus>().inject(ev, &respawn);
        }
    }

    /* Players wear their team's colour as change colour C, which cyborg_mp
     * leaves to the game; their first-person arms too */
    /* Infection's infected wear brown, as the original's limits kept them from */
    static Vecf3 infected_color()
    {
        auto const it = std::find_if(PlayerProfile::colors.begin(), PlayerProfile::colors.end(),
                                     [](auto const& c) { return std::u16string_view(c.name) == u"Brown"; });
        return it != PlayerProfile::colors.end() ? it->rgb : Vecf3{.376f, .22f, .078f};
    }

    /* Teams wear theirs; without teams, each player their profile's */
    static void team_colors(Proxy& p, GameState const& state)
    {
        std::map<u64, u32> worn;
        for(auto ent : p.template select<PlayerInfo, Model>())
        {
            auto [info, model] = ent.components();
            auto const* player = state.player(info.player_idx);
            if(state.infected(info.player_idx))
                model.change_colors[2] = pack_color(infected_color());
            else if(state.teams && player && player->team >= 0)
                model.change_colors[2] = pack_color(player->team == 0 ? Vecf3{1.f, 0.f, 0.f} : Vecf3{0.f, 0.f, 1.f});
            else if(!state.teams && info.color < PlayerProfile::colors.size())
                model.change_colors[2] = pack_color(PlayerProfile::colors[info.color].rgb);
            else
                continue;
            worn[ent.id()] = model.change_colors[2];
        }
        for(auto ent : p.template select<Attachment, Model>())
        {
            auto [attached, model] = ent.components();
            if(auto it = worn.find(attached.parent); it != worn.end())
                model.change_colors[2] = it->second;
        }
    }

    /* A start point for this game type and team, safe from enemies */
    spawn_points::spot_t spot_for(
        Proxy& p, GameState const& state, BlamFiles<halo_version> const& files, PlayerInfo const& info)
    {
        auto const*            me = state.player(info.player_idx);
        spawn_points::around_t around;
        for(auto other : p.template select<PlayerInfo, PlayerCamera, BipedStatus>())
        {
            auto [oinfo, cam, status] = other.components();
            auto const* them = state.player(oinfo.player_idx);
            Vecf3 const feet = cam.camera.position - Vecf3{0.f, 0.f, oinfo.eye_height()};
            /* Seats not in the game, and those held out of it, are nobody;
             * where anyone fell, this player too, is no place to come back */
            if(!them || !oinfo.spawned)
                continue;
            if(status.dead)
            {
                around.deaths.push_back(feet);
                continue;
            }
            if(oinfo.player_idx == info.player_idx)
                continue;
            around.standing.push_back(feet);
            if(!(me && them && me->team >= 0 && me->team == them->team))
            {
                around.enemies.push_back(feet);
                Vecf3 const look = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
                around.views.push_back({cam.camera.position, look});
            }
        }
        /* Handed out this frame, before anyone moved there */
        around.standing.insert(around.standing.end(), m_claimed.begin(), m_claimed.end());
        if(auto last = m_last_spot.find(info.player_idx); last != m_last_spot.end())
            around.last = last->second;
        /* The level and its scenery block sight; bodies do not */
        around.clear = [&p](Vecf3 const& from, Vecf3 const& to) {
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{.from = from, .to = to};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            return !ray.hit || ray.entity_id != 0;
        };
        around.floor = [&p](Vecf3 const& from) -> std::optional<Vecf3> {
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{.from = from, .to = from - Vecf3{0.f, 0.f, 1.2f}};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            return ray.hit && ray.entity_id == 0 ? std::optional{ray.point} : std::nullopt;
        };
        /* Infection's sides share the free for all start points */
        i16 const team = me && state.game_type != GameSetup::game_type_t::infection ? me->team : i16(-1);
        std::optional<std::pair<spawn_points::spot_t, size_t>> picked;
        auto const mode = spawn_points::game_mode_of(state.game_type);
        if(files.other_world)
            picked = spawn_points::pick(spawn_points::starts_of(*files.other_world), m_random, around, mode, team);
        else if(auto const* scenario = files.container.scenario().value_or(nullptr))
            if(auto spots = scenario->player_start.locations.data(files.container.magic); spots.has_value())
                picked = spawn_points::pick(spots.value(), m_random, around, mode, team);
        if(!picked)
            return std::nullopt;
        m_last_spot[info.player_idx] = picked->second;
        m_claimed.push_back(picked->first->first);
        return picked->first;
    }

    static constexpr f32 default_delay = 3.f;  /* s, until the rules say */
    static constexpr f32 penalty_delay = 2.f;  /* s more after a betrayal, or a suicide by default */
    static constexpr f32 kill_memory   = 30.f; /* s of kill times kept for kills_within */

    struct seen_t
    {
        i16 kills{0};
        i16 deaths{0};
    };

    std::unique_ptr<TickQueue>                                 m_ticks;
    std::shared_ptr<GameEventBus::queue_type<UnitKilledEvent>> m_kill_queue;
    std::vector<UnitKilledEvent>                               m_kills;
    std::shared_ptr<GameEventBus::queue_type<UnitRejoinedEvent>> m_rejoin_queue;
    std::shared_ptr<GameEventBus::queue_type<FlagTouchEvent>>    m_touch_queue;
    std::vector<FlagTouchEvent>                                  m_touches;
    Proxy*                                                       m_proxy{nullptr}; /*!< While the rules run */
    std::vector<u64>                                           m_rejoins;

    GameState*                 m_state{nullptr};
    u32                        m_load_generation{0};
    hsc_builder::program_t<BC> m_program;
    std::unique_ptr<vm_t>      m_vm;
    f32                        m_respawn_delay{default_delay};
    std::map<u64, f32>         m_waiting; /*!< Seconds left */
    std::set<u32>              m_placed;  /*!< Players put at their team's start */
    std::map<u32, i32>         m_targets; /*!< Kill in order: who each player is after */

    hsc_builder::program_t<BC>      m_local_program;
    std::unique_ptr<vm_t>           m_local_vm;
    GameEventBus*                   m_game{nullptr};
    f32                             m_clock{0.f}; /*!< Seconds of play here */
    bool                            m_over{false};
    std::map<u32, seen_t>           m_seen;       /*!< By player: kills and deaths last seen */
    std::map<u32, std::vector<f32>> m_kill_times; /*!< By player: when they killed */
    std::map<u32, i16>              m_streaks;    /*!< By player: kills since dying */
    std::optional<u32>              m_speaking_for; /*!< The local player a kill line is for */
    std::vector<hills::hill_t>      m_hills;
    std::vector<Vecf3>              m_track;         /*!< Race checkpoints in order */
    u32                             m_track_revision{0};
    std::map<u32, i16>              m_race_next;     /*!< By player: the checkpoint they go for */
    bool                            m_rally{false};  /*!< Race flag points come at random, each one scoring */
    size_t                          m_rally_goal{0}; /*!< The checkpoint everyone goes for in a rally */
    bool                            m_any_order{false};
    std::map<u32, std::set<size_t>> m_touched;    /*!< By player: this lap's checkpoints, in any order */
    size_t                          m_reached{0}; /*!< The checkpoint the running arrival is at */
    /* As the editor's spinner */
    enum class team_scoring_t
    {
        minimum,
        maximum,
        sum,
    } m_team_scoring{team_scoring_t::minimum};
    std::set<u32>                   m_in_hill;       /*!< Players in the one in play */
    std::map<u32, i32>              m_balls;         /*!< Reverse Tag and Juggernaut: those held, by player */
    i32                             m_ball_count{1}; /*!< In the game */
    std::set<u32>                   m_at_checkpoint; /*!< Players at theirs, heard of already */
    std::mt19937               m_random{std::random_device{}()};
    libc_types::u32 m_random_seen{0}; /*!< GameRandom generation it was seeded for */
    std::map<u32, size_t>      m_last_spot; /*!< Each player's last start point */
    std::vector<Vecf3>         m_claimed;   /*!< Start points given out this frame */
    std::map<u32, i32>         m_deaths;    /*!< Each player's deaths this game */
    i32                        m_lives{0};  /*!< Each player's; 0 for no limit */
    f32                        m_suicide_penalty{penalty_delay};
    f32                        m_growth{0.f}; /*!< s added per death, taken off per kill */
    std::map<u32, f32>         m_extra;       /*!< Each player's growth so far */
    bool                       m_odd_man_out{false};
    std::optional<u32>         m_odd_man;
};

/* A line for one seat comes from its column when the screen is split in
 * quarters; a top/bottom split has no side to give it */
static Vecf3 announcer_side(compo::EntityContainer& e, std::optional<u32> player)
{
    if(!player)
        return {};
    std::vector<std::pair<u32, u32>> seats;
    for(auto ent : e.select<PlayerCamera, PlayerInfo>())
        if(auto const& [cam, info] = ent.components(); !info.is_remote() && cam.is_active())
            seats.emplace_back(info.seat_idx, info.player_idx);
    if(seats.size() < 3)
        return {};
    std::sort(seats.begin(), seats.end());
    auto const at = std::find_if(seats.begin(), seats.end(), [&](auto const& s) { return s.second == *player; });
    if(at == seats.end())
        return {};
    f32 const side = (at - seats.begin()) % 2 == 0 ? -1.f : 1.f;
    return Vecf3{side * announcer_pan, 0.f, -announcer_ahead};
}

void alloc_multiplayer_controller(compo::EntityContainer& e)
{
    auto& mode   = e.register_subsystem_inplace<MultiplayerController>();
    /* Who was put at their team's start already, or a loaded checkpoint
     * moves them again */
    e.subsystem_cast<SaveState>().persist(
        "multiplayer_placed",
        [&mode](compo::EntityContainer&) { return nlohmann::json(mode.m_placed); },
        [&mode](compo::EntityContainer&, nlohmann::json const& j) {
            if(j.is_array())
                mode.m_placed = j.get<std::set<u32>>();
        });
    auto& game   = e.subsystem_cast<GameEventBus>();
    mode.m_ticks = std::make_unique<TickQueue>(game);
    mode.m_kill_queue = game.addQueuedEventFunction<UnitKilledEvent>(
        0, [&mode](GameEvent&, UnitKilledEvent* kill) { mode.m_kills.push_back(*kill); });
    mode.m_rejoin_queue = game.addQueuedEventFunction<UnitRejoinedEvent>(
        0, [&mode](GameEvent&, UnitRejoinedEvent* back) { mode.m_rejoins.push_back(back->unit); });
    mode.m_touch_queue = game.addQueuedEventFunction<FlagTouchEvent>(
        0, [&mode](GameEvent&, FlagTouchEvent* touch) { mode.m_touches.push_back(*touch); });
    /* The announcer's lines are matg's multiplayer sounds, heard here */
    game.addEventFunction<AnnounceEvent>(0, [&e](GameEvent&, AnnounceEvent* say) {
        auto* sounds = e.service<comp_app::EventBus<SoundEvent>>();
        if(!sounds)
            return;
        auto const& files = e.subsystem_cast<BlamFiles<halo_version>>();
        if(files.other_world)
            return;
        blam::tag_index_view<halo_version> index(files.container);
        auto globals_tag = index.tag_of("globals\\globals");
        if(!globals_tag.has_value())
            return;
        auto globals = (*globals_tag)->template data<blam::globals::globals>(files.container.magic);
        if(!globals.has_value())
            return;
        auto mp = globals.value()->multiplayer.data(files.container.magic);
        if(!mp.has_value() || mp.value().empty())
            return;
        auto lines = mp.value()[0].sounds.data(files.container.magic);
        if(!lines.has_value() || say->sound >= lines.value().size() || !lines.value()[say->sound].valid())
            return;
        SoundEvent     ev{.type = SoundEvent::play_sound, .entity_id = announcer_sound_base | say->sound};
        PlaySoundEvent play{
            .sound    = &static_cast<blam::tagref_t const&>(lines.value()[say->sound]),
            .position = announcer_side(e, say->player),
            .relative = true,
        };
        sounds->inject(ev, &play);
    });
}
