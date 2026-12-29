#pragma once

#include <coffee/components/entity_container.h>

#include <array>
#include <optional>
#include <string>
#include <vector>

/* What the shell UI picked for the next game: indices into the tables in
 * ui_game_setup.cpp, which follow the order of ui.map's strings and
 * pictures */
struct GameSetup : compo::SubsystemBase
{
    using type = GameSetup;

    enum class game_type_t : libc_types::u16
    {
        ctf,
        koth,
        slayer,
        oddball,
        race,
        infection, /*!< Not Halo's: humans hold out against the infected */
    };

    libc_types::u16 level{0};
    libc_types::u16 difficulty{1}; /* normal */
    libc_types::u16 bots{0};       /*!< Server-side bots in a multiplayer game */
    libc_types::u16 bot_skill{1};  /*!< As difficulty: easy to legendary */
    libc_types::u16 mp_map{0};
    std::string     lobby_map{};     /*!< What the players gathering in this host's lobby will play */
    std::string     server_name{};     /*!< Hosting: what server lists show; empty for the host's name */
    std::string     server_password{}; /*!< Hosting: what joiners must give; empty for none */
    libc_types::i32 lobby_countdown{-1}; /*!< Seconds to the start a joined lobby was told, -1 for none */
    bool            in_lobby{false}; /*!< The lobby screen is open, a host's or a joined one's */
    bool            coop{false};     /*!< Its players play a campaign level, at `difficulty` */
    game_type_t     game_type{game_type_t::slayer};
    /* Capture the flag's variant, defaults as the first built-in one */
    bool            ctf_flag_at_home{false};     /*!< A capture needs the team's own flag home */
    bool            ctf_flag_must_reset{false};  /*!< A taken flag only goes back on its own, never by a touch */
    libc_types::f32 ctf_flag_return_time{60.f};  /*!< s a dropped flag lies before going back; not a CE option */
    /*! A team game's team by controller, as the pregame screen chose them */
    std::array<libc_types::i16, 4> seat_team{0, 1, 0, 1};
    /*! The built-in variant chosen (variants::all), and the globals it sets */
    libc_types::u16                                  variant{0xFFFF};
    std::vector<std::pair<std::string, std::string>> variant_options;
    /*! The saved game type chosen instead (GameTypes::saved; a server's on a
     *  client, 0xFFFF), its name and team play */
    std::optional<libc_types::u16> custom;
    std::u16string                 custom_name;
    std::optional<bool>            team_play;
    /*! What players start with in multiplayer, by tag name; none for the map's own */
    std::vector<std::string> start_weapons;
    libc_types::i16          start_grenades{-1}; /*!< Frags, no other kind; below 0 for the map's */
    /*! The weapons allowed, by weapon_sets' key: on the map and to start with; empty for any */
    std::string weapon_set;
    /*! Game type program globals to set as it loads, after the variant's: name, value */
    std::vector<std::pair<std::string, std::string>> options;

    GameSetup(compo::EntityContainer& e)
        : m_container(e)
    {
    }

    /* Loads at the start of the next frame, outside the UI's handlers,
     * since a map load removes the menu's own entities */
    void start(std::string map)
    {
        m_pending = std::move(map);
    }

    /* Back to the menu, out of a game that ended badly; a message, UTF-8,
     * shows in an error box once ui.map is up */
    void leave(std::string message);

    /* A shell widget to open once ui.map is up, e.g. the postgame map select */
    void open_in_menu(std::string widget)
    {
        m_open = std::move(widget);
    }

    std::u16string const& error_text() const
    {
        return m_error_text;
    }

    void start_frame(ContainerProxy&, time_point const&) override;

    bool main_thread_only() const override
    {
        return true;
    }

    std::string_view subsystem_name() const override
    {
        return "GameSetup";
    }

  private:
    compo::EntityContainer&    m_container;
    std::optional<std::string> m_pending;
    std::optional<std::string> m_error;
    std::optional<std::string> m_open;
    std::u16string             m_error_text;
};

/* Registers GameSetup and the level, map, game type and difficulty hooks;
 * after alloc_profile_provider */
/*! The campaign level after `map`, none after the last */
std::optional<std::string_view> next_campaign_map(std::string_view map);

/*! A multiplayer map's place in ui.map's mp_map_list and mp_map_grafix */
std::optional<libc_types::u16> multiplayer_map_index(std::string_view map);

/*! What a game is played to, e.g. 3 captures; nothing in Infection */
struct score_goal_t
{
    enum unit_t
    {
        captures,
        minutes,
        frags,
        laps,
    } unit;
    int limit;
};
std::optional<score_goal_t> score_goal(GameSetup const& setup);

/*! A ui.map string list's strings, by tag path */
std::vector<std::u16string> ui_strings(compo::EntityContainer& e, std::string_view tag_name);

void alloc_game_setup_provider(compo::EntityContainer& e);
