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
#include <coffee/comp_app/services.h>
#include <coffee/image/cimage.h>
#include <coffee/comp_app/subsystems.h>
#include <coffee/core/debug/formatting.h>
#include <peripherals/stl/time_types.h>

#include <chrono>
#include <map>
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

/* A film's picture, 4:3 */
static constexpr u32 thumbnail_w = 160, thumbnail_h = 120;

/* Ticks a film from the menu runs on after its last input */
static constexpr u64 end_ticks = 90;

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
        restoring, /*!< Going back to it */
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
    std::optional<std::filesystem::path> m_thumbnail; /*!< Taken from a finished frame, once the view is in */
    u32                         m_thumbnail_wait{0};
    bool                        m_swap_hooked{false};
    std::string                 m_map;      /*!< Recorded on, and when */
    std::string                 m_recorded;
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
            {"map", m_map},
            {"game", std::string(halo_version_name)},
            {"recorded", m_recorded},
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
/* Pads a film started from the menu plays, over the platform's: the
 * plug's own pads are only there when one was given at launch */
struct FilmPads
    : compo::SubsystemBase
    , comp_app::interfaces::ControllerInput
{
    using type = FilmPads;

    comp_app::interfaces::ControllerInput* platform{nullptr};
    std::map<u32, controller_map>          pads; /*!< Empty while no film plays */

    u32 count() const override
    {
        u32 const own = platform ? platform->count() : 0;
        return pads.empty() ? own : std::max(own, pads.rbegin()->first + 1);
    }
    controller_map state(u32 idx) const override
    {
        if(auto it = pads.find(idx); it != pads.end())
            return it->second;
        return platform && idx < platform->count() ? platform->state(idx) : controller_map{};
    }
    comp_app::text_type_t name(u32 idx) const override
    {
        return pads.contains(idx) || !platform ? "Film" : platform->name(idx);
    }
};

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
    bool                          m_armed{false}; /*!< Starts at the next restore */
    FilmPads*                     m_menu_pads{nullptr}; /*!< Fed instead of the plug */
    std::function<void()>         m_done;
    std::vector<PlayerCamera*>    m_keyboards; /*!< Seats whose keyboard the film took */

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
        if(!m_first_tick || (!m_menu_pads && (!m_plug || !m_plug->set_pad)))
            return;
        for(; m_next < m_pads.size() && m_pads[m_next].tick + *m_first_tick <= next_tick; m_next++)
            if(m_menu_pads)
            {
                auto& pad = m_menu_pads->pads[m_pads[m_next].index];
                pad.buttons.d = m_pads[m_next].buttons;
                std::copy(m_pads[m_next].axes.begin(), m_pads[m_next].axes.end(), pad.axes.d);
            } else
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

/* A small picture of what the film starts on: the frame's middle at 4:3,
 * scaled down bilinearly */
static void write_thumbnail(comp_app::interfaces::ScreenshotProvider& screen, std::filesystem::path const& file)
{
    auto const dump = screen.capture_sync();
    u32 const  w = dump.size.w, h = dump.size.h;
    if(w == 0 || h == 0 || dump.data.size() < size_t(w) * h * 4)
        return;
    u32 const crop_w = std::min(w, h * 4 / 3), crop_h = crop_w * 3 / 4;
    u32 const x0 = (w - crop_w) / 2, y0 = (h - crop_h) / 2;
    std::vector<libc_types::u8> out(thumbnail_w * thumbnail_h * 4);
    for(u32 y = 0; y < thumbnail_h; y++)
        for(u32 x = 0; x < thumbnail_w; x++)
        {
            f32 const sx = x0 + (x + .5f) * crop_w / thumbnail_w - .5f;
            f32 const sy = y0 + (y + .5f) * crop_h / thumbnail_h - .5f;
            u32 const ix = std::min(static_cast<u32>(std::max(sx, 0.f)), w - 2);
            u32 const iy = std::min(static_cast<u32>(std::max(sy, 0.f)), h - 2);
            f32 const fx = std::clamp(sx - ix, 0.f, 1.f), fy = std::clamp(sy - iy, 0.f, 1.f);
            for(u32 c = 0; c < 4; c++)
            {
                auto at = [&](u32 px, u32 py) { return f32(dump.data[(size_t(py) * w + px) * 4 + c]); };
                f32 const top = at(ix, iy) * (1 - fx) + at(ix + 1, iy) * fx;
                f32 const bot = at(ix, iy + 1) * (1 - fx) + at(ix + 1, iy + 1) * fx;
                out[(size_t(y) * thumbnail_w + x) * 4 + c] = static_cast<libc_types::u8>(top * (1 - fy) + bot * fy + .5f);
            }
        }
    semantic::Bytes encoded;
    Coffee::stb::stb_error ec;
    auto const source = Coffee::stb::image_const::From(gsl::span(out.data(), out.size()), decltype(dump.size){thumbnail_w, thumbnail_h}, 4);
    if(!Coffee::stb::SaveJPG(encoded, source, ec, 80))
        return;
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<char const*>(encoded.data), static_cast<std::streamsize>(encoded.size));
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
    char recorded[32];
    std::strftime(recorded, sizeof(recorded), "%Y-%m-%d %H:%M", std::localtime(&now));
    film.m_map      = std::string(map->name.str());
    film.m_recorded = recorded;
    film.m_thumbnail      = film.m_dir / "thumbnail.jpg";
    film.m_thumbnail_wait = 150; /* Past the spawn's fade in */
    auto* screen     = e.service<comp_app::ScreenshotProvider>();
    if(auto* framebuffer = e.service<comp_app::GraphicsFramebuffer>(); screen && framebuffer && !film.m_swap_hooked)
    {
        film.m_swap_hooked = true;
        framebuffer->add_pre_swap([&film, screen] {
            if(film.m_thumbnail && film.m_thumbnail_wait-- == 0)
                write_thumbnail(*screen, *std::exchange(film.m_thumbnail, std::nullopt));
        });
    }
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
    if(!path.empty())
    {
        player.load(plug_of(path));
        player.m_armed = true;
    }
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    player.m_plug = &e.subsystem_cast<comp_app::AppLoader>().config<comp_app::dummy_plug::Config>();
#endif
    /* Version 2 plays by the game's tick from when the checkpoint is back */
    e.subsystem_cast<GameEventBus>().addEventFunction<WorldRestoreEvent>(
        0, [&player](GameEvent&, WorldRestoreEvent*) {
            if(player.m_armed && player.m_version >= 2 && !player.m_first_tick)
            {
                player.m_first_tick = 0;
                cDebug("Film: playing {} pad states by game tick", player.m_pads.size());
            }
        });
    e.subsystem_cast<GameEventBus>().addEventFunction<SyncPointEvent>(
        0, [&e, &player](GameEvent&, SyncPointEvent* sync) {
            if(!sync->released || sync->name != "checkpoint" || !player.m_armed || player.m_first_tick || player.m_version >= 2)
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
               !seat.template get<PlayerInfo>().is_remote() && cam.controller.index && cam.keyboard.enabled)
            {
                cam.keyboard.enabled = false;
                player.m_keyboards.push_back(&cam);
            }
        auto const& clock = e.subsystem_cast<TickClock>();
        auto const  tick  = player.m_version >= 2 ? clock.tick() : clock.simulated();
        player.step(tick + 1);
        if(player.m_free.on)
            fly(e, player.m_free);
        /* A film from the menu goes back to it a little after its last input */
        if(player.m_done && player.m_next >= player.m_pads.size() &&
           tick > *player.m_first_tick + (player.m_pads.empty() ? 0 : player.m_pads.back().tick) + end_ticks)
        {
            for(auto* cam : player.m_keyboards)
                cam->keyboard.enabled = true;
            player.m_keyboards.clear();
            player.m_menu_pads->pads.clear();
            player.m_first_tick.reset();
            player.m_armed = false;
            player.m_free  = {};
            cDebug("Film: played out");
            std::exchange(player.m_done, {})();
        }
    });
}

std::vector<entry_t> list()
{
    std::vector<entry_t> out;
    std::error_code      ec;
    for(auto const& dir : std::filesystem::directory_iterator(films_dir(), ec))
    {
        std::ifstream in(dir.path() / "film.json");
        auto const    film = nlohmann::json::parse(in, nullptr, false);
        if(!film.is_object())
            continue;
        auto const name = dir.path().filename().string();
        entry_t    entry{
               .dir      = dir.path(),
               .map      = film.value("map", name.substr(0, name.rfind('-', name.rfind('-') - 1))),
               .game     = film.value("game", std::string()),
               .recorded = film.value("recorded", std::string()),
        };
        if(film.value("film", 1u) < 2)
            entry.unplayable = "Recorded before films kept game time";
        else if(!entry.game.empty() && entry.game != halo_version_name)
            entry.unplayable = fmt::format("Recorded on the {} version", entry.game == "custom" ? "Custom Edition" : entry.game == "pc" ? "PC" : entry.game == "xbox" ? "Xbox" : entry.game);
        else if(!std::filesystem::exists(dir.path() / "checkpoint.json"))
            entry.unplayable = "Its checkpoint is missing";
        out.push_back(std::move(entry));
    }
    /* Newest first: the folder ends in the time */
    std::sort(out.begin(), out.end(), [](entry_t const& a, entry_t const& b) {
        return a.dir.filename().string().substr(a.map.size()) > b.dir.filename().string().substr(b.map.size());
    });
    return out;
}

void play(compo::EntityContainer& e, entry_t const& film, std::function<void()> done)
{
    auto& player = e.subsystem_cast<FilmPlayer>();
    if(!player.m_menu_pads)
    {
        auto& pads              = e.register_subsystem_inplace<FilmPads>();
        pads.platform           = e.replace_service<comp_app::ControllerInput>(&pads);
        player.m_menu_pads      = &pads;
    }
    player.m_pads.clear();
    player.m_next = 0;
    player.m_first_tick.reset();
    player.load((film.dir / "film.json").string());
    player.m_armed = true;
    player.m_done  = std::move(done);
    /* The film's controllers are in from the start, idle */
    for(auto const& pad : player.m_pads)
        player.m_menu_pads->pads.try_emplace(pad.index);
    e.subsystem_cast<SaveState>().load_file((film.dir / "checkpoint.json").string(), SaveState::file_settle_frames, film.map);
    cDebug("Film: {} from the menu, {} pad states", film.dir.string(), player.m_pads.size());
}

std::vector<u32> controllers(compo::EntityContainer& e)
{
    std::set<u32> out;
    for(auto const& pad : e.subsystem_cast<FilmPlayer>().m_pads)
        out.insert(pad.index);
    return {out.begin(), out.end()};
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
    /* From the restore, as playback is: what is played while the world settles counts */
    e.subsystem_cast<GameEventBus>().addEventFunction<WorldRestoreEvent>(
        0, [&e, &film](GameEvent&, WorldRestoreEvent*) {
            if(film.m_state != FilmRecorder::state_t::restoring || !film.m_plug)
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
