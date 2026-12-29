#pragma once

#include "ui/ui_game_setup.h"

#include <coffee/components/entity_container.h>
#include <coffee/components/subsystem.h>

#include <peripherals/typing/vectors/vector_types.h>

#include <array>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

/*! The game being played: what kind, how far along, and the score. The
 *  authority keeps it; everyone else is told */
struct GameState : compo::SubsystemBase
{
    using type = GameState;
    using f32  = libc_types::f32;
    using i16  = libc_types::i16;
    using i32  = libc_types::i32;
    using u16  = libc_types::u16;
    using u32  = libc_types::u32;

    /*! Where the game mode first put each player, by player index: a
     *  network join holding players lets them go there */
    std::map<u32, std::pair<typing::vector_types::Vecf3, f32>> start_spots;
    /*! A theater film held still: the world waits as in the pause menu */
    bool film_paused{false};
    /*! Infection forms raise the dead: the debug UI's to turn on */
    bool flood_takeover{false};
    /*! Times as many Flood from every encounter: the debug UI's to turn up */
    i32 flood_count{1};

    enum class kind_t : libc_types::u8
    {
        none, /*!< The menu */
        campaign,
        multiplayer,
    };

    enum class phase_t : libc_types::u8
    {
        playing,
        over,
    };

    struct player_t
    {
        u32 player_idx{0};
        i16 team{-1}; /*!< -1 without teams */
        i16 score{0};
        i16 kills{0};
        i16 deaths{0};
    };

    kind_t                 kind{kind_t::none};
    phase_t                phase{phase_t::playing};
    GameSetup::game_type_t game_type{GameSetup::game_type_t::slayer};
    bool                   teams{false};
    u16                    difficulty{1}; /*!< easy, normal, heroic, legendary */
    std::vector<player_t>  players;
    std::array<i16, 2>     team_scores{};
    i32                    winner{-1}; /*!< A player index, or a team with teams */
    f32                    time_left{-1.f}; /*!< Seconds; below 0 without a limit */
    f32                    over_for{0.f};   /*!< Seconds since it ended, as this peer saw */

    /*! Play carries on a moment past the end before the results show */
    static constexpr f32 results_delay = 3.f;
    bool shows_results() const
    {
        return phase == phase_t::over && over_for >= results_delay;
    }
    /*! Seconds a vehicle sits unused away from its spot before it is put
     *  back; below 0, never */
    f32 vehicle_respawn{default_vehicle_respawn};
    static constexpr f32 default_vehicle_respawn = 60.f;
    bool                   ai_enabled{true}; /*!< Scripts' ai_enable: actors think */
    bool                   ai_grenades{true}; /*!< Scripts' ai_grenades: actors throw them */
    bool                   ai_dialogue{true}; /*!< ai_dialogue_triggers: actors speak up in combat */
    std::set<libc_types::u64> preferred_targets; /*!< ai_prefer_target: picked over nearer ones */
    u32                    saves{0};   /*!< Checkpoints taken */
    u32                    reverts{0}; /*!< Times sent back to one */
    /*! Sent back since the last checkpoint: game_reverted, which a skipped
     *  cutscene is told apart by */
    bool reverted_since_save{false};
    /*! Campaign, on the authority: nobody hurt for a while, so the fallen
     *  may come back and a checkpoint may be taken */
    bool quiet{true};
    bool saving{false}; /*!< A checkpoint waits for quiet */

    /*! A HUD marker over a spot or an object, drawn in one of hudg's
     *  waypoint arrows for a team or one player */
    struct nav_point_t
    {
        std::string                      arrow;  /*!< The waypoint arrow's name */
        std::string                      flag;   /*!< The cutscene flag marked; empty for an object */
        typing::vector_types::Vecf3      position{};
        libc_types::u64                  object{0};
        i32                              unit{-1}; /*!< A player's body, by player index */
        libc_types::u32                  net{0};   /*!< An object not yet here, by net id */
        f32                              offset{0.f}; /*!< wu above it */
        i16                              team{-1};    /*!< unit team_t; -1 for one player */
        i32                              player{-1};  /*!< player index, when not a team's */
        i16                              mp_team{-1}; /*!< Shown only to this multiplayer team */

        bool operator==(nav_point_t const&) const = default;
    };
    std::vector<nav_point_t> nav_points;

    /*! How the game type shows its objectives: the editor's order */
    enum class indicator_t : libc_types::u8
    {
        tracker, /*!< Blips on the motion tracker */
        nav_points,
        none,
    } indicator{indicator_t::nav_points};
    bool friend_marks{true}; /*!< Teammates have a triangle over them */

    /* Arrow names of markers that are not drawn over their spot */
    static constexpr std::string_view on_tracker = "tracker";
    static constexpr std::string_view hidden     = "hidden";

    /*! The arrow an objective's marker takes, by the game type's indicator */
    std::string objective_arrow(std::string_view arrow = "default") const
    {
        return std::string(
            indicator == indicator_t::tracker ? on_tracker : indicator == indicator_t::none ? hidden : arrow);
    }

    /*! Capture the flag: each team's flag (red 0, blue 1), and Oddball's
     *  ball (2). The authority keeps them; the rest is told whether each is
     *  taken and by whom */
    struct flag_t
    {
        typing::vector_types::Vecf3 base{};
        bool                        placed{false}; /*!< The map has a base for it */
        bool                        taken{false};  /*!< Gone from its base since an enemy took it */
        i32                         carrier{-1};   /*!< Player index holding it */
        f32                         idle{0.f};     /*!< Seconds lying away from its base */
        bool                        removed{false}; /*!< Out of play, e.g. the attackers' in single flag */
        libc_types::u64             object{0};     /*!< Where it lies, on the authority */
    };
    std::array<flag_t, 3> flags{};
    static constexpr size_t ball = 2; /*!< Oddball's, among the flags */
    i32                   juggernaut{-1}; /*!< Reverse Tag, Juggernaut: who is it, the one with most balls */
    bool                  timed{false};   /*!< Scores are seconds (King of the hill, Oddball) */
    bool                  no_tracker{false}; /*!< Nobody has a motion tracker */
    libc_types::f32       player_health{1.f}; /*!< Players' body vitality, times the coll's */
    bool                  shields{true};      /*!< Players have their biped's shield */
    /*! Who is camouflaged by the game, besides Oddball's traits */
    enum class unseen_t : libc_types::u8
    {
        nobody,
        everyone,
    } unseen{unseen_t::nobody};

    /*! Oddball: what having the ball, or not, does to a player. As the
     *  editor's spinners */
    enum class trait_t : libc_types::u8
    {
        none,
        invisible,
        extra_damage,
        damage_resistant,
    } trait_with{trait_t::none}, trait_without{trait_t::none};
    enum class ball_speed_t : libc_types::u8
    {
        normal,
        slow,
        fast,
    } ball_speed{ball_speed_t::normal};
    bool assault{false};     /*!< Capture the flag: the flags stand in each other's bases */
    bool infinite_grenades{false};
    bool odd_man_out{false}; /*!< The last to die waits on someone else dying */
    bool rally{false};       /*!< Race: flags count, not laps */
    i16  laps{3};            /*!< Race: to win */
    bool random_ball{false}; /*!< The ball starts at any of its spawns, not the first */

    /*! Carries the ball, or is it */
    bool has_ball(u32 player_idx) const
    {
        auto const idx = static_cast<i32>(player_idx);
        if(game_type != GameSetup::game_type_t::oddball)
            return false;
        if(flags[ball].carrier == idx || juggernaut == idx)
            return true;
        for(auto const& nav : nav_points)
            if(nav.unit == idx)
                return true;
        return false;
    }
    trait_t trait(u32 player_idx) const
    {
        if(game_type != GameSetup::game_type_t::oddball)
            return trait_t::none;
        return has_ball(player_idx) ? trait_with : trait_without;
    }
    /*! Of a run; measured on the Xbox */
    f32 ball_pace(u32 player_idx) const
    {
        if(ball_speed == ball_speed_t::normal || !has_ball(player_idx))
            return 1.f;
        return ball_speed == ball_speed_t::slow ? .75f : 1.25f;
    }
    /*! A blow's damage by who deals it (-1 for no player) and who takes it */
    f32 damage_scale(i32 dealer, i32 taker) const
    {
        constexpr f32 extra     = 1.5f; /* measured on the Xbox */
        constexpr f32 resistant = .5f;  /* a guess */
        return (dealer >= 0 && trait(static_cast<u32>(dealer)) == trait_t::extra_damage ? extra : 1.f) *
               (taker >= 0 && trait(static_cast<u32>(taker)) == trait_t::damage_resistant ? resistant : 1.f);
    }

    bool                  death_bonus{false};  /*!< Slayer: each death makes one run faster */
    bool                  kill_penalty{false}; /*!< Slayer: each kill makes one run slower */

    /*! Of a run, by deaths and kills so far. Measured on the Xbox up to three
     *  of either, but one kill, which is a guess; no change past that */
    f32 slayer_pace(u32 player_idx) const
    {
        constexpr std::array<f32, 4> by_deaths{1.f, 1.102f, 1.188f, 1.292f};
        constexpr std::array<f32, 4> by_kills{1.f, .99f, .968f, .933f};
        auto const* p = player(player_idx);
        if(!p)
            return 1.f;
        auto const at = [](i16 n) { return static_cast<size_t>(n < 0 ? 0 : n > 3 ? 3 : n); };
        return (death_bonus ? by_deaths[at(p->deaths)] : 1.f) * (kill_penalty ? by_kills[at(p->kills)] : 1.f);
    }

    bool unseen_by_game(u32 player_idx) const
    {
        return unseen == unseen_t::everyone || trait(player_idx) == trait_t::invisible;
    }
    i16                   hill{-1};        /*!< King of the hill: the hill in play */
    /*! Who holds it: a player (with teams, any of the one team in it), -1
     *  for nobody, contested for more than one side */
    i16                   hill_holder{-1};
    static constexpr i16  contested = -2;
    i16                   capture_blocked{-1}; /*!< A carrier kept from scoring, for a moment */
    f32                   capture_blocked_for{0.f};
    f32                   flag_reach{.8f}; /*!< wu, set by the rules */

    player_t* player(u32 player_idx)
    {
        for(auto& p : players)
            if(p.player_idx == player_idx)
                return &p;
        return nullptr;
    }

    player_t const* player(u32 player_idx) const
    {
        return const_cast<GameState*>(this)->player(player_idx);
    }

    /*! Infection's infected are its team 1 */
    static constexpr i16 infected_team = 1;
    bool infected(u32 player_idx) const
    {
        auto const* p = player(player_idx);
        return game_type == GameSetup::game_type_t::infection && p && p->team == infected_team;
    }

    static std::string_view title(GameSetup::game_type_t type, bool teams)
    {
        using t = GameSetup::game_type_t;
        switch(type)
        {
        case t::ctf:
            return "Capture the Flag";
        case t::koth:
            return "King of the Hill";
        case t::oddball:
            return "Oddball";
        case t::race:
            return "Race";
        case t::infection:
            return "Infection";
        default:
            return teams ? "Team Slayer" : "Slayer";
        }
    }
};

/*! The game state, with a controller for campaign and one for multiplayer */
void alloc_game_mode(compo::EntityContainer& e);

void alloc_campaign_controller(compo::EntityContainer& e);
void alloc_multiplayer_controller(compo::EntityContainer& e);
/*! Multiplayer items and vehicles of the map, put back on their timers */
void alloc_object_respawn(compo::EntityContainer& e);
