#include "game/film.h"

#include "data.h"
#include "components.h"
#include <coffee/core/types/input/keymap_latin1.h>
#include <coffee/core/types/input/event_types.h>
#include "game/game_mode.h"
#include "game/random.h"
#include "game/save_state.h"
#include "game_events.h"
#include "loading/blam_files.h"
#include "network/networking.h"
#include "selected_version.h"
#include "ticks.h"

#include <coffee/comp_app/dummy_plug.h>
#include <coffee/comp_app/subsystems.h>
#include <coffee/core/debug/formatting.h>
#include <peripherals/stl/time_types.h>

#include <chrono>
#include <set>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace film {

using Coffee::Logging::cDebug;

using libc_types::u16;
using libc_types::u32;
using libc_types::u64;
using libc_types::f32;

/* Free camera: radians per mouse step, wu per second */
static constexpr f32 look_speed = .003f;
static constexpr f32 fly_speed  = 3.f;

struct FilmRecorder : compo::SubsystemBase
{
    using type = FilmRecorder;

    enum class state_t
    {
        idle,
        saving,    /*!< The checkpoint is being written */
        restoring, /*!< Gone back to it, waiting for the plug's sync point */
        recording,
    };

    ~FilmRecorder()
    {
        if(m_state == state_t::recording)
            write();
    }

    state_t                     m_state{state_t::idle};
    bool                        m_pending{false}; /*!< Start once the map is in */
    std::filesystem::path       m_dir;
    u64                         m_first_tick{0};
    libc_types::i64             m_to_game{0}; /*!< Game tick less plug tick while recording */
    u64                         m_seed{0};
    std::vector<nlohmann::json> m_events; /*!< What the plug plays: pads and the sync point */
    std::vector<nlohmann::json> m_pads;   /*!< Pad states by the tick after the sync point */
    std::vector<std::string>    m_last; /*!< Each pad's state as last written */
    comp_app::dummy_plug::Config* m_plug{nullptr};
    std::function<void(u64, u32, u16, std::array<libc_types::i16, 6> const&)> m_chained;

    /* Events after the sync point are timed from its release */
    static constexpr u32 sync_at = 100;

    void tick_input(u64 tick, u32 index, u16 buttons, std::array<libc_types::i16, 6> const& axes)
    {
        if(m_chained)
            m_chained(tick, index, buttons, axes);
        if(m_state != state_t::recording || tick < m_first_tick)
            return;
        /* Buttons, then each axis at the controller's full 16 bits */
        char hex[32];
        auto axis = [&axes](size_t a) { return static_cast<unsigned>(static_cast<libc_types::u16>(axes[a])); };
        std::snprintf(
            hex, sizeof(hex), "%04x%04x%04x%04x%04x%04x%04x", static_cast<unsigned>(buttons),
            axis(0), axis(1), axis(2), axis(3), axis(4), axis(5));
        if(m_last.size() <= index)
            m_last.resize(index + 1);
        if(m_last[index] == hex)
            return;
        if(m_last[index].empty())
            m_events.push_back({{"time", 0}, {"type", "controller_connect"}, {"index", index}});
        m_last[index] = hex;
        /* By the game's tick, which a loaded checkpoint carries over */
        m_pads.push_back({{"tick", static_cast<libc_types::i64>(tick) + m_to_game}, {"i", index}, {"state", hex}});
    }

    void write()
    {
        nlohmann::json events = m_events;
        events.push_back({{"time", sync_at}, {"type", "sync"}, {"name", "checkpoint"}});
        nlohmann::json const film = {
            {"film", 2},
            {"checkpoint", "checkpoint.json"},
            {"seed", m_seed},
            {"events", std::move(events)},
            {"pads", m_pads},
        };
        std::ofstream out(m_dir / "film.json");
        out << film.dump(1);
        cDebug("Film: wrote {}", (m_dir / "film.json").string());
        if(m_plug)
            m_plug->tick_input = std::move(m_chained);
        m_chained = nullptr;
        m_events.clear();
        m_pads.clear();
        m_last.clear();
        m_state = state_t::idle;
    }
};

/* Plays a film's pads into the plug's controllers by the tick, so it holds
 * still with the world */
struct FilmPlayer : compo::SubsystemBase
{
    using type = FilmPlayer;

    struct pad_t
    {
        u64                            tick;
        u32                            index;
        u16                            buttons;
        std::array<libc_types::i16, 6> axes;
    };

    /* The free camera, seen through instead of the body's eyes */
    struct free_t
    {
        bool                     on{false};
        Vecf3                    position{};
        f32                      yaw{0.f}, pitch{0.f};
        Vecf2                    look{};
        std::set<u32>            held;
        std::chrono::steady_clock::time_point last{};
    } m_free;

    std::vector<pad_t>            m_pads;
    size_t                        m_next{0};
    std::optional<u64>            m_first_tick;
    u32                           m_version{1}; /*!< 2: game ticks and 16-bit axes */
    comp_app::dummy_plug::Config* m_plug{nullptr};

    void load(std::string const& path)
    {
        std::ifstream in(path);
        auto const    film = nlohmann::json::parse(in, nullptr, false);
        if(!film.is_object() || !film.contains("pads"))
            return;
        m_version          = film.value("film", 1u);
        size_t const width = m_version >= 2 ? 4 : 2; /* hex digits an axis takes */
        for(auto const& pad : film["pads"])
        {
            auto const hex = pad.value("state", std::string());
            if(hex.size() < 4 + 6 * width)
                continue;
            pad_t out{.tick = pad.value("tick", u64{0}), .index = pad.value("i", 0u)};
            out.buttons = static_cast<u16>(std::stoul(hex.substr(0, 4), nullptr, 16));
            for(size_t a = 0; a < out.axes.size(); a++)
            {
                auto const v = std::stoul(hex.substr(4 + a * width, width), nullptr, 16);
                out.axes[a]  = width == 4 ? static_cast<libc_types::i16>(static_cast<u16>(v))
                                          : static_cast<libc_types::i16>(static_cast<libc_types::i8>(v) * 258);
            }
            m_pads.push_back(out);
        }
    }

    /* The pads the next tick plays, put in place before it samples them */
    void step(u64 next_tick)
    {
        if(!m_first_tick || !m_plug || !m_plug->set_pad)
            return;
        for(; m_next < m_pads.size() && m_pads[m_next].tick + *m_first_tick <= next_tick; m_next++)
            m_plug->set_pad(m_pads[m_next].index, m_pads[m_next].buttons, m_pads[m_next].axes);
    }
};

/* The film being watched, if any */
static FilmPlayer* s_player = nullptr;

/* As the player camera builds its rotation */
static Quatf camera_look(f32 yaw, f32 pitch)
{
    return glm::normalize(
        glm::angleAxis(pitch, Vecf3{-1.f, 0.f, 0.f}) *
        glm::angleAxis(glm::pi<f32>() - yaw, Vecf3{0.f, 1.f, 0.f}));
}

static PlayerCamera* watched_seat(compo::EntityContainer& e)
{
    PlayerCamera* out  = nullptr;
    u32           seat = ~0u;
    for(auto ent : e.select<PlayerCamera, PlayerInfo>())
        if(auto [cam, info] = ent.components(); !info.is_remote() && info.seat_idx < seat)
            seat = info.seat_idx, out = &cam;
    return out;
}

static void fly(compo::EntityContainer& e, FilmPlayer::free_t& free)
{
    using namespace Coffee::Input;
    auto* cam = watched_seat(e);
    if(!cam)
        return;
    auto const now = std::chrono::steady_clock::now();
    f32 const  dt  = std::min(std::chrono::duration<f32>(now - free.last).count(), .1f);
    free.last      = now;
    free.yaw -= free.look.x * look_speed;
    free.pitch = std::clamp(free.pitch - free.look.y * look_speed, -1.5f, 1.5f);
    free.look  = {};
    Vecf3 const ahead{std::cos(free.yaw) * std::cos(free.pitch), std::sin(free.yaw) * std::cos(free.pitch), std::sin(free.pitch)};
    Vecf3 const right{std::sin(free.yaw), -std::cos(free.yaw), 0.f};
    auto const  held = [&free](u32 key) { return free.held.contains(key) ? 1.f : 0.f; };
    Vecf3 const move = ahead * (held(CK_w) - held(CK_s)) + right * (held(CK_d) - held(CK_a)) +
                       Vecf3{0.f, 0.f, held(CK_Space) - held(CK_c)};
    f32 const speed  = fly_speed * (held(CK_LShift) > 0.f ? 4.f : 1.f);
    free.position += move * speed * dt;
    cam->cinematic = PlayerCamera::cinematic_t{
        .position = free.position,
        .rotation = camera_look(free.yaw, free.pitch),
        .fov      = cam->camera.fieldOfView,
        .theater  = true,
    };
}

void free_camera_key(compo::EntityContainer& e, u32 key, bool down)
{
    if(!s_player || !s_player->m_first_tick)
        return;
    auto& free = s_player->m_free;
    if(key == Coffee::Input::CK_F6 && down)
    {
        auto* cam = watched_seat(e);
        if(!cam)
            return;
        free.on = !free.on;
        if(free.on)
        {
            /* From where the body looks */
            Vecf3 const ahead = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
            free.position     = cam->drawn_eye;
            free.yaw          = std::atan2(ahead.y, ahead.x);
            free.pitch        = std::asin(std::clamp(ahead.z, -1.f, 1.f));
            free.last         = std::chrono::steady_clock::now();
        } else if(cam->cinematic && cam->cinematic->theater)
            cam->cinematic.reset();
        return;
    }
    if(down)
        free.held.insert(key);
    else
        free.held.erase(key);
}

void free_camera_look(typing::vector_types::Vecf2 const& delta)
{
    if(s_player && s_player->m_free.on)
        s_player->m_free.look += delta;
}

static std::filesystem::path films_dir()
{
    return std::filesystem::path(SaveState::checkpoint_path()).parent_path() / "films";
}

static void start(compo::EntityContainer& e, FilmRecorder& film)
{
    auto const* map = e.subsystem_cast<BlamFiles<halo_version>>().container.map;
    if(!map || film.m_state != FilmRecorder::state_t::idle)
        return;
    std::time_t const now = std::time(nullptr);
    char              stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
    film.m_dir = films_dir() / fmt::format("{}-{}", map->name.str(), stamp);
    std::error_code ignored;
    std::filesystem::create_directories(film.m_dir, ignored);
    film.m_seed = e.subsystem_cast<GameRandom>().seed;
    /* The film starts from the checkpoint as it is read back, the same
     * restore its playback makes */
    e.subsystem_cast<SaveState>().save_file((film.m_dir / "checkpoint.json").string());
    film.m_state = FilmRecorder::state_t::saving;
    cDebug("Film: recording to {}", film.m_dir.string());
}

void toggle(compo::EntityContainer& e)
{
    /* Watching one, it holds the film still */
    if(s_player && s_player->m_first_tick)
    {
        auto& state       = e.subsystem_cast<GameState>();
        state.film_paused = !state.film_paused;
        return;
    }
    auto& film = e.subsystem_cast<FilmRecorder>();
    if(e.subsystem_cast<NetworkState>().replica)
        return;
    if(film.m_state == FilmRecorder::state_t::recording)
        film.write();
    else
        start(e, film);
}

void alloc_film_player(compo::EntityContainer& e, std::string const& path)
{
    auto& player = e.register_subsystem_inplace<FilmPlayer>();
    s_player     = &player;
    player.load(plug_of(path));
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    player.m_plug = &e.subsystem_cast<comp_app::AppLoader>().config<comp_app::dummy_plug::Config>();
#endif
    /* Version 2 plays by the game's tick from when the checkpoint is back */
    e.subsystem_cast<GameEventBus>().addEventFunction<WorldRestoreEvent>(
        0, [&player](GameEvent&, WorldRestoreEvent*) {
            if(player.m_version >= 2 && !player.m_first_tick)
            {
                player.m_first_tick = 0;
                cDebug("Film: playing {} pad states by game tick", player.m_pads.size());
            }
        });
    e.subsystem_cast<GameEventBus>().addEventFunction<SyncPointEvent>(
        0, [&e, &player](GameEvent&, SyncPointEvent* sync) {
            if(!sync->released || sync->name != "checkpoint" || player.m_first_tick || player.m_version >= 2)
                return;
            player.m_first_tick = e.subsystem_cast<TickClock>().simulated();
            cDebug("Film: playing {} pad states from tick {}", player.m_pads.size(), *player.m_first_tick);
        });
    e.add_frame_end_callback([&e, &player] {
        if(!player.m_first_tick)
            return;
        /* Only the film moves the bodies, whatever gives a seat the keyboard;
         * a seat keeps it until the film's controller is in, or it reads as
         * having left and rejoins at a fresh spawn */
        for(auto seat : e.select<PlayerCamera, PlayerInfo>())
            if(auto& cam = seat.template get<PlayerCamera>();
               !seat.template get<PlayerInfo>().is_remote() && cam.controller.index)
                cam.keyboard.enabled = false;
        auto const& clock = e.subsystem_cast<TickClock>();
        player.step((player.m_version >= 2 ? clock.tick() : clock.simulated()) + 1);
        if(player.m_free.on)
            fly(e, player.m_free);
    });
}

/* Every local player spawned and alive */
static bool in_play(compo::EntityContainer& e)
{
    bool any = false;
    for(auto ent : e.select<PlayerInfo, BipedStatus>())
    {
        auto const& info = ent.template get<PlayerInfo>();
        if(info.is_remote())
            continue;
        if(!info.spawned || ent.template get<BipedStatus>().dead)
            return false;
        any = true;
    }
    return any;
}

void alloc_film_recorder(compo::EntityContainer& e, bool record)
{
    auto& film     = e.register_subsystem_inplace<FilmRecorder>();
    film.m_pending = record;
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    film.m_plug = &e.subsystem_cast<comp_app::AppLoader>().config<comp_app::dummy_plug::Config>();
#endif
    e.subsystem_cast<GameEventBus>().addEventFunction<SyncPointEvent>(
        0, [&e, &film](GameEvent&, SyncPointEvent* sync) {
            if(!sync->released || sync->name != "checkpoint" ||
               film.m_state != FilmRecorder::state_t::restoring || !film.m_plug)
                return;
            auto const& clock = e.subsystem_cast<TickClock>();
            film.m_first_tick = clock.simulated();
            film.m_to_game    = static_cast<libc_types::i64>(clock.tick()) - static_cast<libc_types::i64>(clock.simulated());
            film.m_chained    = std::move(film.m_plug->tick_input);
            film.m_plug->tick_input =
                [&film](u64 tick, u32 index, u16 buttons, std::array<libc_types::i16, 6> const& axes) {
                    film.tick_input(tick, index, buttons, axes);
                };
            film.m_state = FilmRecorder::state_t::recording;
            cDebug("Film: recording from tick {}", film.m_first_tick);
        });
    e.add_frame_end_callback([&e, &film] {
        if(e.subsystem_cast<LoadingStatus>().loaded_map != LoadingStatus::loaded)
            return;
        /* Once our players are in play: a film from before the first spawn
         * leaves where they appear to a respawn timer */
        if(film.m_pending && in_play(e))
        {
            film.m_pending = false;
            start(e, film);
        }
        auto const checkpoint = film.m_dir / "checkpoint.json";
        if(film.m_state == FilmRecorder::state_t::saving && std::filesystem::exists(checkpoint))
        {
            e.subsystem_cast<SaveState>().load_file(checkpoint.string());
            film.m_state = FilmRecorder::state_t::restoring;
        }
    });
}

std::string plug_of(std::string const& path)
{
    std::filesystem::path const p(path);
    return std::filesystem::is_directory(p) ? (p / "film.json").string() : p.string();
}

} // namespace film
