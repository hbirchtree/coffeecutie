#include "peripherals/libc/types.h"
#include "platforms/file.h"
#include "types.h"
#include "url/url.h"
#include <coffee/comp_app/dummy_plug.h>

#include <coffee/comp_app/app_events.h>
#include <coffee/comp_app/gl_config.h>
#include <coffee/comp_app/performance_monitor.h>
#include <coffee/core/debug/formatting.h>
#include <coffee/core/files/cfiles.h>
#include <coffee/core/task_queue/task.h>
#include <coffee/core/types/input/keymap.h>
#include <peripherals/stl/enumerate.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <chrono>
#include <optional>

#define MAGIC_ENUM_RANGE_MIN 0
#define MAGIC_ENUM_RANGE_MAX 0x250
#include <peripherals/stl/magic_enum.hpp>

#if defined(FEATURE_ENABLE_OSMesaComponent)
#include <peripherals/posix/process.h>
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#define DUMMY_PLUG_CAN_SPAWN 1
#endif

#if defined(DUMMY_PLUG_CAN_SPAWN)
#include <climits>
#include <coffee/core/argument_handling.h>
#include <cstdlib>
#include <fcntl.h>
#include <peripherals/posix/process.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(COFFEE_EMSCRIPTEN)
#include <coffee/comp_app/bundle.h>
#include <emscripten.h>
#endif

using Coffee::cDebug;
using Coffee::cWarning;
using Coffee::Input::CIEvent;

namespace comp_app::dummy_plug {

enum class type_t
{
    none,
    screenshot,

    key,
    mouse_button,
    mouse_move,

    controller_connect,
    controller_button,
    controller_axis,
    cs, /* a whole controller state */

    text, /* written text, or an input method's composition */

    custom,
};

#if defined(DUMMY_PLUG_CAN_SPAWN)
/* File-scope (not anonymous-namespace-local) so insert_dummy_plug's
 * emit_events, further down in this file and outside the anonymous
 * namespace below, can see which children this process spawned -- used
 * to lock-step startup (wait for each child's "ready" marker before
 * this process schedules its own scripted events). */
struct spawned_child_t
{
    pid_t       pid;
    std::string id;
};

std::vector<spawned_child_t> spawned_children;
#endif

namespace {

platform::url::Url config_url()
{
    using platform::url::constructors::MkUrl;
    using semantic::RSCA;

    auto const path = platform::env::var("DUMMY_PLUG_CONFIG").value();
    auto       url  = MkUrl(path, RSCA::SystemFile);

    if(Coffee::FileExists(Coffee::Resource(url)))
        return url;
    return MkUrl(path, RSCA::AssetFile);
}

/* Polled controller state, mirroring what a platform layer (SDL3) would
 * hold. Registered as the comp_app::ControllerInput service before the
 * windowing services load, so it takes the service slot and consumers
 * polling ControllerInput::state() see synthetic state. Injecting
 * synthetic *events* alone doesn't work: per-frame movement samples the
 * polled state, never the event stream. */
struct DummyControllerInput
    : comp_app::interfaces::ControllerInput
    , comp_app::AppService<DummyControllerInput, comp_app::ControllerInput>
{
    using type = DummyControllerInput;

    virtual libc_types::u32 count() const final
    {
        return static_cast<libc_types::u32>(m_state.size());
    }

    virtual controller_map state(libc_types::u32 idx) const final
    {
        return idx < m_state.size() ? m_state[idx] : controller_map{};
    }

    virtual comp_app::text_type_t name(libc_types::u32 idx) const final
    {
        return "Dummy Controller " + std::to_string(idx);
    }

    controller_map& ensure(libc_types::u32 idx)
    {
        if(m_state.size() <= idx)
            m_state.resize(idx + 1);
        return m_state[idx];
    }

    std::vector<controller_map> m_state;
};

/* A whole pad state at once: what differs goes out as presses, releases
 * and axis moves */
void apply_pad(
    comp_app::BasicEventBus<Coffee::Input::CIEvent>* bus,
    DummyControllerInput*                            controllers,
    libc_types::u32                                  controller,
    libc_types::u16                                  buttons,
    std::array<libc_types::i16, 6> const&            axes)
{
    using namespace Coffee::Input;
    using libc_types::u8;
    auto&   state = controllers->ensure(controller);
    CIEvent ev;
    ev.type = CIEvent::Controller;
    for(u8 b = 0; b < 16; b++)
    {
        bool const now = (buttons >> b) & 1, was = (state.buttons.d >> b) & 1;
        if(now == was)
            continue;
        CIControllerAtomicEvent atomic = {
            .index        = b,
            .controller   = static_cast<u8>(controller),
            .button_state = now,
            .axis         = false,
        };
        if(bus)
            bus->inject(ev, &atomic);
    }
    for(u8 a = 0; a < axes.size(); a++)
    {
        if(state.axes.d[a] == axes[a])
            continue;
        CIControllerAtomicEvent atomic = {
            .value        = axes[a],
            .index        = a,
            .controller   = static_cast<u8>(controller),
            .button_state = false,
            .axis         = true,
        };
        if(bus)
            bus->inject(ev, &atomic);
    }
    state.buttons.d = buttons;
    for(u8 a = 0; a < axes.size(); a++)
        state.axes.d[a] = axes[a];
}

void queue_input_event(
    comp_app::BasicEventBus<Coffee::Input::CIEvent>* bus,
    DummyControllerInput*                            controllers,
    type_t                                           type,
    nlohmann::json const&                            event,
    std::function<compo::duration(compo::duration)> const& at = {})
{
    using Coffee::Input::CIControllerAtomicEvent;
    using Coffee::Input::CIControllerConnectEvent;
    using Coffee::Input::CIKeyEvent;
    using Coffee::Input::CIMouseButtonEvent;
    using Coffee::Input::CIMouseMoveEvent;
    using libc_types::i16;
    using libc_types::u8;

    CIEvent    ievent;
    /* Presses and releases each on the tick boundary at or after them */
    auto const when = [&at](libc_types::u32 ms) -> compo::duration {
        compo::duration const d = std::chrono::milliseconds(ms);
        return at ? at(d) : d;
    };
    const auto start_time = when(event.value("time", 0u));
    /* QueueImmediate rather than QueueShot: both honor the scheduled time,
     * but QueueShot drops tasks whose deadline has already passed — a slow
     * frame (or "time": 0) would silently swallow synthetic input */
    const auto emit_future_event =
        [bus]<typename T>(compo::duration delay, CIEvent event, T data) {
            rq::runtime_queue::QueueImmediate(
                rq::runtime_queue::GetCurrentQueue().value(),
                delay,
                [bus, event, data]() mutable {
                    bus->inject(event, &data);
                    cDebug(
                        "Injecting synthetic event: {}",
                        magic_enum::enum_name(event.type));
                })
                .value();
        };
    /* State mutations ride the same queue as the synthetic events so both
     * views (polled state, event stream) stay in sync frame-wise */
    const auto mutate_future = [](compo::duration delay, auto&& fn) {
        rq::runtime_queue::QueueImmediate(
            rq::runtime_queue::GetCurrentQueue().value(),
            delay,
            std::forward<decltype(fn)>(fn))
            .value();
    };

    using namespace Coffee::Input;
    switch(type)
    {
    case type_t::controller_axis: {
        const auto axis = magic_enum::enum_cast<CIControllerAxisMapping>(
                              "CK_AXIS_" + event.value("axis", std::string()))
                              .value_or(CK_AXIS_BASE);
        const auto controller = event.value("index", 0u);
        const auto axis_idx   = static_cast<u8>(axis - CK_AXIS_BASE);
        const auto value      = static_cast<i16>(
            std::clamp(event.value("value", 0.f), -1.f, 1.f) * 32767.f);

        ievent.type                    = CIEvent::Controller;
        CIControllerAtomicEvent atomic = {
            .value        = value,
            .index        = axis_idx,
            .controller   = static_cast<u8>(controller),
            .button_state = false,
            .axis         = true,
        };
        emit_future_event(start_time, ievent, atomic);
        if(controllers)
            mutate_future(
                start_time, [controllers, controller, axis_idx, value] {
                    controllers->ensure(controller).axes.d[axis_idx] = value;
                });

        /* Optional duration: stick springs back to neutral afterwards */
        if(event.contains("duration"))
        {
            const auto release_time =
                when(event.value("time", 0u) + event.value("duration", 0u));
            atomic.value = 0;
            emit_future_event(release_time, ievent, atomic);
            if(controllers)
                mutate_future(
                    release_time, [controllers, controller, axis_idx] {
                        controllers->ensure(controller).axes.d[axis_idx] = 0;
                    });
        }
        break;
    }
    case type_t::controller_button: {
        const auto button =
            magic_enum::enum_cast<CIControllerButtonMapping>(
                "CK_BUTTON_" + event.value("button", std::string()))
                .value_or(CK_BUTTON_BASE);
        const auto controller = event.value("index", 0u);
        const auto bit        = static_cast<u8>(button - CK_BUTTON_BASE);
        const auto release_time =
            when(event.value("time", 0u) + event.value("duration", 0u));

        /* CIControllerAtomicEvent is BaseEvent<CIEvent::Controller>;
         * this previously went out as ControllerUpdate, which readers
         * decode as a connect/disconnect payload */
        ievent.type                           = CIEvent::Controller;
        CIControllerAtomicEvent controller_ev = {
            .index        = bit,
            .controller   = static_cast<u8>(controller),
            .button_state = true,
            .axis         = false,
        };
        emit_future_event(start_time, ievent, controller_ev);
        controller_ev.button_state = false;
        emit_future_event(release_time, ievent, controller_ev);
        if(controllers)
        {
            mutate_future(start_time, [controllers, controller, bit] {
                controllers->ensure(controller).buttons.d |= (1u << bit);
            });
            mutate_future(release_time, [controllers, controller, bit] {
                controllers->ensure(controller).buttons.d &=
                    ~static_cast<libc_types::u16>(1u << bit);
            });
        }
        break;
    }
    case type_t::cs: {
        /* The whole pad at once: "state" is 4 hex digits of buttons then
         * six axis bytes in hex (signed, -127..127, triggers 0..127), "i"
         * the controller; what differs from the pad's state then goes out
         * as presses, releases and axis moves */
        const auto controller = event.value("i", event.value("index", 0u));
        const auto hex        = event.value("state", std::string());
        libc_types::u16    buttons = 0;
        std::array<i16, 6> axes{};
        if(hex.size() >= 16)
        {
            buttons = static_cast<libc_types::u16>(std::stoul(hex.substr(0, 4), nullptr, 16));
            for(size_t a = 0; a < axes.size(); a++)
                axes[a] = static_cast<i16>(
                    static_cast<libc_types::i8>(std::stoul(hex.substr(4 + a * 2, 2), nullptr, 16)) * 258);
        }
        if(!controllers)
            break;
        mutate_future(start_time, [bus, controllers, controller, buttons, axes] {
            apply_pad(bus, controllers, controller, buttons, axes);
        });
        break;
    }
    case type_t::controller_connect: {
        const auto controller = event.value("index", 0u);
        /* "connected": false unplugs it again */
        const bool connected = event.value("connected", true);
        /* Seat assignment listens for ControllerConnect (what the SDL3
         * layer emits), not the atomic update event */
        ievent.type                      = CIEvent::ControllerConnect;
        CIControllerConnectEvent connect = {
            .index        = static_cast<libc_types::u16>(controller),
            .player_index = static_cast<i16>(controller),
            .connected    = connected,
        };
        emit_future_event(start_time, ievent, connect);
        if(controllers && connected)
            mutate_future(start_time, [controllers, controller] {
                controllers->ensure(controller);
            });
        break;
    }
    case type_t::key: {
        using Coffee::Input::Latin1Mapping;

        ievent.type = CIEvent::Keyboard;
        CIKeyEvent key;
        const auto key_value = event.value("key", std::string());
        key.key =
            magic_enum::enum_cast<Latin1Mapping>(key_value).value_or(CK_Null);
        if(key.key == CK_Null)
            key.key =
                magic_enum::enum_cast<CISpecialKeyMapping>(key_value).value_or(
                    static_cast<CISpecialKeyMapping>(0));
        key.mod = CIKeyEvent::PressedModifier;
        emit_future_event(start_time, ievent, key);
        auto unpress_delay =
            std::chrono::milliseconds(event.value("duration", 0u));
        key.mod = CIKeyEvent::NoneModifier;
        emit_future_event(start_time + unpress_delay, ievent, key);
        break;
    }
    case type_t::text: {
        auto text = event.value("text", std::string());
        if(event.value("composing", false))
        {
            ievent.type = CIEvent::TextEdit;
            Coffee::Input::CIWEditEvent edit;
            /* The caret defaults to the composition's end */
            libc_types::i32 end = text.empty() ? -1 : 0;
            for(char c : text)
                end += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
            edit.cursor = event.value("cursor", end);
            edit.text   = std::move(text);
            emit_future_event(start_time, ievent, edit);
        } else
        {
            ievent.type = CIEvent::TextInput;
            Coffee::Input::CIWriteEvent write;
            write.text = std::move(text);
            emit_future_event(start_time, ievent, write);
        }
        break;
    }
    case type_t::mouse_move: {
        ievent.type = CIEvent::MouseMove;
        CIMouseMoveEvent move;
        move.origin = {event.value("x", 0.f), event.value("y", 0.f)};
        move.delta  = {event.value("dx", 0.f), event.value("dy", 0.f)};
        emit_future_event(start_time, ievent, move);
        break;
    }
    default:
        break;
    }
}

#if defined(DUMMY_PLUG_CAN_SPAWN)
/* Multi-process test orchestration: a "spawn" array in the dummy plug
 * config forks+execs this same binary N times, each child seeded with its
 * own dummy plug config (and optionally extra argv, e.g. --server) — so a
 * client/server scenario is one `cb run` with no wrapper script managing
 * processes. fork+exec (not bare fork): by this point the process may
 * already have threads and initialized library state; exec gives each
 * child a clean slate, and the child's own config drives it from there.
 *
 * Entry schema: {"config": "path.json"  (required),
 *                "id":     "client0"    (child TMPDIR name; default spawnN),
 *                "args":   ["--server", "..."]  (appended to argv)}
 * Top-level "spawn_grace_ms" (default 30000): how long the parent waits at
 * exit for children before SIGKILLing them.
 *
 * The parent reaps children at exit and turns any child failure (nonzero
 * exit, signal death, or having to be killed) into its own nonzero exit
 * code, so CI needs no extra bookkeeping. */
libc_types::u32 spawn_grace_ms = 30000;

void reap_spawned_children()
{
    using namespace std::chrono;
    /* Logging infrastructure may be torn down during exit — stderr only */
    auto deadline = steady_clock::now() + milliseconds(spawn_grace_ms);
    bool failed   = false;
    auto pending  = spawned_children;
    while(!pending.empty() && steady_clock::now() < deadline)
    {
        for(auto it = pending.begin(); it != pending.end();)
        {
            int   status = 0;
            pid_t r      = ::waitpid(it->pid, &status, WNOHANG);
            if(r == it->pid)
            {
                int code = WIFEXITED(status)     ? WEXITSTATUS(status)
                           : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
                                                 : -1;
                fprintf(
                    stderr,
                    "dummy plug spawn: child %s (pid %d) exited with %d\n",
                    it->id.c_str(),
                    it->pid,
                    code);
                failed = failed || code != 0;
                it     = pending.erase(it);
            } else if(r < 0)
            {
                /* Already reaped elsewhere or gone */
                it = pending.erase(it);
            } else
                ++it;
        }
        if(!pending.empty())
            ::usleep(200 * 1000);
    }
    for(auto const& child : pending)
    {
        fprintf(
            stderr,
            "dummy plug spawn: child %s (pid %d) still running after grace "
            "period, killing\n",
            child.id.c_str(),
            child.pid);
        ::kill(child.pid, SIGKILL);
        ::waitpid(child.pid, nullptr, 0);
        failed = true;
    }
    if(failed)
        ::_exit(1);
}

void spawn_dummy_plug_children(nlohmann::json const& config)
{
    using platform::url::constructors::MkUrl;
    using semantic::RSCA;

    /* Children never spawn their own children: a child config that (by
     * mistake or reuse) also contains "spawn" would otherwise fork-bomb */
    if(platform::env::var("COFFEE_DUMMY_PLUG_SPAWNED").has_value())
    {
        cDebug("dummy plug spawn: already a spawned child, ignoring \"spawn\"");
        return;
    }

    auto base_dir = platform::path::dir(config_url()).value().path();

    spawn_grace_ms = config.value("spawn_grace_ms", 30000u);

    auto const& args_in = Coffee::GetInitArgs();

    /* When this process was started through an explicit dynamic loader
     * (`ld-linux.so [--library-path ...] <binary> <args>` — how CI runs
     * downloaded artifacts against a sysroot), /proc/self/exe is the
     * LOADER, not this program. Re-exec'ing it then needs the program
     * path as its first real argument: the loader ignores argv[0] and
     * loads argv[1] — without this shift it tried to load our first CLI
     * argument (the assets directory) as an ELF. Detected by comparing
     * /proc/self/exe against realpath(argv[0]); the loader picks up
     * library paths from the inherited LD_LIBRARY_PATH. */
    bool via_loader = false;
    {
        char    self_buf[PATH_MAX];
        ssize_t n =
            ::readlink("/proc/self/exe", self_buf, sizeof(self_buf) - 1);
        if(n > 0)
        {
            self_buf[n] = '\0';
            char argv0_buf[PATH_MAX];
            if(!args_in.empty() && args_in[0] &&
               ::realpath(args_in[0], argv0_buf))
                via_loader = std::string_view(self_buf) != argv0_buf;
            else
                via_loader = std::string_view(self_buf).find("ld-") !=
                             std::string_view::npos;
        }
    }

    libc_types::u32 index = 0;
    for(auto const& entry : config["spawn"])
    {
        const auto cfg_path =
            (base_dir / entry.value("config", std::string{})).internUrl;
        if(cfg_path.empty())
        {
            Coffee::Logging::cFatal(
                "dummy plug spawn: entry without \"config\", skipping");
            continue;
        }
        const auto id = entry.value("id", fmt::format("spawn{}", index));
        ++index;

        /* Child gets its own TMPDIR under the parent's temp dir so
         * state.json/screenshots/logs don't collide */
        const auto child_tmp = *MkUrl(id, RSCA::TempFile);
        ::mkdir(child_tmp.c_str(), 0755);
        const auto child_log = child_tmp + "/log.txt";

        std::vector<std::string> args;
        if(via_loader)
            /* argv[0] for the loader itself (cosmetic); the program
             * (args_in[0]) then lands in argv[1] where the loader
             * expects it */
            args.push_back("dynamic-loader");
        for(auto const* arg : args_in)
            if(arg)
                args.push_back(arg);
        if(entry.contains("args"))
            for(auto const& extra : entry["args"])
                args.push_back(extra.get<std::string>());

        pid_t child = ::fork();
        if(child < 0)
        {
            Coffee::Logging::cFatal("dummy plug spawn: fork failed");
            continue;
        }
        if(child == 0)
        {
            /* Child: die with the parent, redirect output to the child's
             * log file, point the dummy plug at the child config, exec a
             * fresh copy of ourselves */
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            int log_fd =
                ::open(child_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if(log_fd >= 0)
            {
                ::dup2(log_fd, STDOUT_FILENO);
                ::dup2(log_fd, STDERR_FILENO);
                ::close(log_fd);
            }
            ::setenv("DUMMY_PLUG_CONFIG", cfg_path.c_str(), 1);
            ::setenv("TMPDIR", child_tmp.c_str(), 1);
            ::setenv("COFFEE_DUMMY_PLUG_SPAWNED", "1", 1);

            std::vector<const char*> argv;
            for(auto const& arg : args)
                argv.push_back(arg.c_str());
            argv.push_back(nullptr);
            ::execv("/proc/self/exe", const_cast<char* const*>(argv.data()));
            /* exec failed */
            ::_exit(127);
        }

        cDebug(
            "dummy plug spawn: child {} (pid {}) config={} tmp={}",
            id,
            child,
            cfg_path,
            child_tmp);
        if(spawned_children.empty())
            std::atexit(reap_spawned_children);
        spawned_children.push_back({child, id});
    }
}
#endif

} // namespace

void fork_dummy_plugs(
    AppLoadableService::entity_container& container,
    dummy_plug::Config&                   dummy_plug)
{
    Coffee::DProfContext _;

    cDebug("Dummy plug activated");

    auto config_file    = config_url();
    auto config_content = Coffee::Resource(config_file);
    if(!Coffee::FileMap(config_content))
    {
        Coffee::Logging::cFatal(
            "Dummy plug config file not found: {}", config_file.internUrl);
        std::exit(1);
    }

    if(config_content.data().empty())
    {
        Coffee::Logging::cFatal("Dummy plug config file is empty");
        std::exit(1);
    }

    dummy_plug.config = nlohmann::json::parse(config_content.data());
    auto const& config = dummy_plug.config;

    if(config.empty())
    {
        Coffee::Logging::cFatal("Dummy plug config contains nothing");
        std::exit(1);
    }

    cDebug(
        "Dummy plug plan: graphics={} audio={} events={}",
        config.contains("graphics"),
        config.contains("audio"),
        [&] -> libc_types::u32 {
            if(!config.contains("events"))
                return 0u;
            if(!config["events"].is_array())
                return 0u;
            return config["events"].size();
        }());

#if defined(DUMMY_PLUG_CAN_SPAWN)
    if(config.contains("spawn") && config["spawn"].is_array())
        spawn_dummy_plug_children(config);
#endif

    dummy_plug.session = config.value("time_base", std::string()) == "session";
    if(config.contains("frame_delta"))
    {
        dummy_plug.frame_delta = std::chrono::microseconds(
            static_cast<libc_types::u32>(
                config.value("frame_delta", 0.0) * 1000));
        container.set_epoch_offset(
            std::chrono::duration_cast<compo::clock::duration>(
                std::chrono::duration<double>(config.value("epoch", 3600.0))));

        /* Replace the original timestamp provider, so we can step the frames
         * consistently. As long as everything is based on ECS-provided
         * time_points, it should be deterministic. */
        container.set_timestamp_provider(
            [epoch = compo::clock::time_point() + container.epoch_offset(),
             &dummy_plug]() { return epoch + dummy_plug.now(); });
        container.add_frame_end_callback([&dummy_plug, &container]() {
            auto* app_info = container.service<comp_app::AppInfo>();
            if(app_info &&
               app_info->state() != comp_app::interfaces::AppInfo::loaded)
                return;
            if(!dummy_plug.pending_actions.empty())
                return;
            dummy_plug.frame_index++;
        });
        rq::runtime_queue::OverrideClock(
            [epoch = rq::detail::time_point() + container.epoch_offset(),
             &dummy_plug]() {
                return epoch + std::chrono::duration_cast<rq::detail::duration>(
                                   dummy_plug.now());
            });
    }

    if(!config.contains("graphics"))
        return;

    dummy_plug.swrender = config["graphics"].value("software_renderer", "none");
    dummy_plug.screenshot_quality =
        config["graphics"].value("screenshot_quality", 30);

    cDebug("Rendering backend selected: {}", dummy_plug.swrender);
    auto& glConfig = container.service<AppLoader>()->config<GLConfig>();
    if(dummy_plug.swrender == "mesa")
    {
        cDebug("MESA software rendering activated");
        glConfig.profile       = GLConfig::Core;
        glConfig.version.major = 4;
        glConfig.version.minor = 5;

        dummy_plug.graphics_config            = nlohmann::json();
        dummy_plug.graphics_config["profile"] = "Core";
        dummy_plug.graphics_config["major"]   = 4u;
        dummy_plug.graphics_config["minor"]   = 5u;
    } else if(dummy_plug.swrender == "angle")
    {
        cDebug("ANGLE software rendering activated");
        glConfig.profile       = GLConfig::Embedded;
        glConfig.version.major = 3;
        glConfig.version.minor = 2;

        dummy_plug.graphics_config            = nlohmann::json();
        dummy_plug.graphics_config["profile"] = "Embedded";
        dummy_plug.graphics_config["major"]   = 3u;
        dummy_plug.graphics_config["minor"]   = 2u;
    } else if(
        dummy_plug.swrender == "llvmpipe" ||
        dummy_plug.swrender == "surfaceless")
    {
        /* Both select the EGL surfaceless backend. "surfaceless" runs on
         * whatever device Mesa picks (the hardware GPU by default); "llvmpipe"
         * is the same path kept for the software-named config. */
        if(dummy_plug.swrender == "surfaceless")
            cDebug("EGL surfaceless (hardware) rendering activated");
        else
            cDebug("llvmpipe software rendering activated");
        glConfig.profile       = GLConfig::Core;
        glConfig.version.major = 4u;
        glConfig.version.minor = 6u;

        dummy_plug.graphics_config = nlohmann::json();
        dummy_plug.graphics_config["profile"] =
            magic_enum::enum_name(glConfig.profile);
        dummy_plug.graphics_config["major"] = glConfig.version.major;
        dummy_plug.graphics_config["minor"] = glConfig.version.minor;
    } else
    {
        dummy_plug.graphics_config = nlohmann::json();
        dummy_plug.graphics_config["profile"] =
            magic_enum::enum_name(glConfig.profile);
        dummy_plug.graphics_config["major"] = glConfig.version.major;
        dummy_plug.graphics_config["minor"] = glConfig.version.minor;
    }

    struct version_t
    {
        libc_types::u32   major{}, minor{};
        GLConfig::Profile profile{GLConfig::Profile::Core};
        libc_types::u32   depth{32};
    };

    std::vector<version_t> versions;

    auto const& graphics = config["graphics"];
    if(graphics.contains("gl"))
        for(auto const& version : graphics["gl"])
        {
            versions.push_back({
                .major   = version.value("major", 0u),
                .minor   = version.value("minor", 0u),
                .profile = GLConfig::Core,
            });
        }
    if(graphics.contains("gles"))
        for(auto const& version : graphics["gles"])
        {
            versions.push_back({
                .major   = version.value("major", 0u),
                .minor   = version.value("minor", 0u),
                .profile = GLConfig::Embedded,
            });
            if(versions.back().major == 2)
                versions.back().depth = 16;
        }

    const auto apply_version = [&glConfig,
                                &dummy_plug](version_t const& version) {
        if(dummy_plug.swrender == "mesa")
        {
            if(version.profile == GLConfig::Core)
            {
                glConfig.version.major = version.major;
                glConfig.version.minor = version.minor;
            } else
            {
                glConfig.version.major = 4;
                glConfig.version.minor = 5;
            }
            glConfig.depthFmt =
                version.depth == 32 ? pix_fmt::Depth32 : pix_fmt::Depth16;
        } else if(
            dummy_plug.swrender == "llvmpipe" ||
            dummy_plug.swrender == "surfaceless")
        {
            glConfig.profile       = version.profile;
            glConfig.version.major = version.major;
            glConfig.version.minor = version.minor;
            glConfig.depthFmt =
                version.depth == 32 ? pix_fmt::Depth32F : pix_fmt::Depth16F;
            glConfig.depthFmt = pix_fmt::Depth24Stencil8;
        }

        dummy_plug.graphics_config = nlohmann::json();
        dummy_plug.graphics_config["profile"] =
            magic_enum::enum_name(version.profile);
        dummy_plug.graphics_config["major"] = version.major;
        dummy_plug.graphics_config["minor"] = version.minor;
    };

    if(versions.empty())
        return;

    /* Special case: If there's only one config, don't fork */
    if(versions.size() == 1 || dummy_plug.swrender == "none")
    {
        apply_version(versions.at(0));
        return;
    }

#if defined(FEATURE_ENABLE_OSMesaComponent)
    using platform::url::constructors::MkUrl;
    using semantic::RSCA;

    using namespace platform::common::posix;

    // We're gonna do some funny business here; we'll fork the process into X
    // amount of processes, each with their own GL config, all running in
    // software mode. It's gonna be great!
    std::vector<std::tuple<pid_t, version_t, int>> children;
    for(auto const& version : versions)
    {
        cDebug("-------------------------------------------------");
        cDebug("------------ Spawning child ---------------------");
        pid_t    child_pid{};
        posix_ec ec;
        if(auto res = proc::fork(child_pid, ec);
           res == proc::fork_process::error)
        {
            Coffee::Logging::cFatal("Failed to fork: {}", ec.error_message);
            C_BREAK();
        } else if(res == proc::fork_process::child)
        {
            apply_version(version);

            platform::url::overrideSystemPath(
                RSCA::TempFile,
                MkUrl(*MkUrl(fmt::format("{}", getpid()), RSCA::TempFile)));
            platform::url::overrideSystemPath(
                RSCA::CachedFile,
                MkUrl(*MkUrl(fmt::format("{}", getpid()), RSCA::CachedFile)));
            auto* app_data             = platform::state->GetAppData().get();
            app_data->application_name = fmt::format(
                "{} (GL {} {}.{})",
                app_data->application_name,
                magic_enum::enum_name(version.profile),
                version.major,
                version.minor);
            // in the forked process, keep running as usual :)
            return;
        } else
        {
            int result{};
            proc::wait_for(proc::wait_by::child_pid, ec, child_pid, &result);
            cDebug("------------ Returning to parent ------------");
            children.push_back(std::make_tuple(child_pid, version, result));
        }
    }

    if(!children.empty())
    {
        cDebug("-------------------------------------------------");
        cDebug("Child results:");
        for(auto [child, version, result] : children)
        {
            auto indicator = result != 0 ? " <====== !!! ====" : "";
            cDebug(
                " - {}: exit={}, GL {} {}.{}{}",
                child,
                result,
                magic_enum::enum_name(version.profile),
                version.major,
                version.minor,
                indicator);
        }
        // Close the profile.json properly
        if constexpr(compile_info::profiler::enabled)
            Coffee::State::SwapState("jsonProfiler", {});
        std::quick_exit(0);
    }
#endif
}

namespace {
struct FrameCounter : compo::SubsystemBase
{
    using type = FrameCounter;

    virtual void start_frame(ContainerProxy&, time_point const&) final
    {
        frame_counter++;
    }

    libc_types::u64 frame_counter{0};
};

struct DummyPlugDrain : compo::SubsystemBase
{
    using type = DummyPlugDrain;

    DummyPlugDrain(dummy_plug::Config* config, DummyEventBus* bus)
        : m_config(config)
        , m_bus(bus)
    {
        priority = 32;
    }

    virtual void start_frame(ContainerProxy&, time_point const&) final
    {
        if(m_config->screenshot_armed)
            return;
        /* One frame passes between a capture and the next action */
        if(std::exchange(m_config->step_between_captures, false))
            return;
        while(!m_config->pending_actions.empty())
        {
            auto action = m_config->pending_actions.front();
            if(!action.screenshot.empty())
            {
                m_config->screenshot_armed = true;
                return;
            }
            m_config->pending_actions.erase(m_config->pending_actions.begin());
            DummyEvent out{action.event, action.data};
            cDebug(
                "Injecting custom dummy event: {} => {}",
                out.event,
                out.data.dump(2));
            m_bus->process(out, nullptr);
        }
    }

    dummy_plug::Config* m_config;
    DummyEventBus*      m_bus;
};

} // namespace

void insert_dummy_plug(
    AppLoadableService::entity_container& container,
    dummy_plug::Config&                   dummy_plug)
{
    Coffee::DProfContext _;

    auto const& config = dummy_plug.config;

    auto* input_bus =
        container.service<comp_app::BasicEventBus<Coffee::Input::CIEvent>>();
    auto* window_bus =
        container.service<comp_app::BasicEventBus<Coffee::Display::Event>>();
    auto* app_bus = container.service<comp_app::BasicEventBus<AppEvent>>();

    /* Take the ControllerInput service slot before the windowing layer
     * registers its own (AppLoader's service_register skips occupied
     * slots), so controller state polled by the app is synthetic. */
    auto& dummy_controllers =
        DummyControllerInput::register_service<DummyControllerInput>(container);
    dummy_plug.set_pad = [input_bus, &dummy_controllers](
                             libc_types::u32 index, libc_types::u16 buttons,
                             std::array<libc_types::i16, 6> const& axes) {
        apply_pad(input_bus, &dummy_controllers, index, buttons, axes);
    };

    if(config.contains("events"))
    {
        auto emit_events = [&dummy_plug,
                            &config,
                            input_bus,
                            &dummy_controllers,
                            &container,
                            flag         = false,
                            ready_marked = false,
                            setup_done   = false,
                            local_queued = false,
                            segment      = size_t{0},
                            segment_due  = std::optional<
                                std::chrono::steady_clock::time_point>{},
                            session_wait_start =
                                std::optional<std::chrono::steady_clock::
                                                  time_point>{},
                            children_wait_start =
                                std::optional<std::chrono::steady_clock::
                                                  time_point>{}]() mutable {
            using namespace Coffee::resource_literals;
            auto* app_info = container.service<comp_app::AppInfo>();
            if(app_info->state() != comp_app::interfaces::AppInfo::loaded)
            {
                cDebug("Waiting for application to load");
                return;
            }

            /* Lock-step startup: mark this process ready (for any parent
             * that spawned it to see), then wait for our own spawned
             * children (if any) to do the same before scheduling our own
             * scripted events. Without this, a parent whose own load is
             * fast can run its whole scenario and exit while a child
             * still stuck loading (e.g. sound decode under CI's CPU
             * contention) never gets far enough to fire anything. */
            if(!ready_marked)
            {
                auto marker = Coffee::Resource("ready"_tmpfile);
                marker = semantic::BytesConst::ofString(std::string_view("1"));
                Coffee::FileCommit(
                    marker,
                    semantic::RSCA::NewFile | semantic::RSCA::Discard |
                        semantic::RSCA::WriteOnly);
                ready_marked = true;
            }
#if defined(DUMMY_PLUG_CAN_SPAWN)
            if(!spawned_children.empty())
            {
                using namespace std::chrono;
                if(!children_wait_start)
                    children_wait_start = steady_clock::now();
                auto elapsed = steady_clock::now() - *children_wait_start;
                auto timeout = milliseconds(
                    config.value("child_ready_timeout_ms", 300000u));

                for(auto const& child : spawned_children)
                {
                    if(Coffee::FileExists(
                           Coffee::Resource(
                               child.id + "/ready", semantic::RSCA::TempFile)))
                        continue;

                    if(elapsed < timeout)
                        return;
                    /* Give up waiting on this child rather than hang
                     * forever: end_time (below) is only ever scheduled
                     * once this function gets past this gate, so with no
                     * timeout a child that never becomes ready -- stuck,
                     * crashed without writing its marker, or just too
                     * slow -- left the parent with no self-termination
                     * path at all. Found via an actual CI run: server
                     * healthy at 15 FPS, stuck on this wait until GitHub's
                     * own 6-hour job cap killed it. */
                    cWarning(
                        "Spawned child \"{}\" did not finish loading "
                        "within {}ms -- proceeding without it",
                        child.id,
                        timeout.count());
                }
            }
#endif

            /* Sync points cut the timeline: what follows one is queued once
             * the app releases it, timed from then */
            std::vector<std::pair<libc_types::u32, std::string>> syncs;
            for(auto const& event : config["events"])
                if(event.value("type", std::string()) == "sync")
                    syncs.emplace_back(
                        event.value("time", 0u), event.value("name", std::string()));
            std::stable_sort(syncs.begin(), syncs.end(), [](auto const& a, auto const& b) {
                return a.first < b.first;
            });
            auto const window = [&syncs](size_t seg) {
                return std::pair{
                    seg == 0 ? 0u : syncs[seg - 1].first,
                    seg < syncs.size() ? syncs[seg].first : UINT_MAX};
            };
            /* An event belongs to the segment its sync point closes, or that
             * its time falls in */
            auto const in_segment = [&window](nlohmann::json const& event, size_t seg) {
                auto const [lo, hi] = window(seg);
                libc_types::u32 const at = event.value("time", 0u);
                if(event.value("type", std::string()) == "sync")
                    return at == hi && (seg == 0 || at > lo);
                return at >= lo && at < hi;
            };

            if(flag)
            {
                if(segment >= syncs.size())
                    return;
                auto const& [at, name] = syncs[segment];
                using namespace std::chrono;
                bool const timed_out =
                    segment_due &&
                    steady_clock::now() - *segment_due >
                        milliseconds(config.value("sync_timeout_ms", 120000u));
                if(!dummy_plug.sync_released(name) && !timed_out)
                    return;
                if(timed_out)
                    cWarning("Sync point \"{}\" was not released in time, going on", name);
                cDebug("Sync point \"{}\" passed", name);
                segment++;
            }

            const auto type_to_enum = [](nlohmann::json const&   event,
                                         std::string_view const& key) {
                return magic_enum::enum_cast<type_t>(
                           event.value("type", std::string_view()))
                    .value_or(type_t::custom);
            };
            auto& perf_monitor =
                container.subsystem_cast<comp_app::PerformanceMonitor>();
            if(!setup_done)
            {
                perf_monitor.m_screenshot_quality = dummy_plug.screenshot_quality;
                perf_monitor.m_synchronous_screenshots = true;

                if(auto* framebuffer = container.service<GraphicsFramebuffer>())
                {
                    dummy_plug.defer_to_swap = true;
                    framebuffer->add_pre_swap(
                        [&perf_monitor, &container, &dummy_plug]() {
                            if(!dummy_plug.screenshot_armed)
                                return;
                            auto& armed = dummy_plug.pending_actions.front();
                            if(armed.settle > 0)
                            {
                                armed.settle--;
                                return;
                            }
                            auto name = armed.screenshot;
                            dummy_plug.pending_actions.erase(
                                dummy_plug.pending_actions.begin());
                            dummy_plug.screenshot_armed = false;
                            dummy_plug.step_between_captures =
                                !dummy_plug.pending_actions.empty();
                            PerformanceMonitor::proxy_type proxy(container);
                            cDebug("Capturing dummyplug screenshot: {}", name);
                            perf_monitor.capture_screenshot(
                                proxy, name, container.relative_timestamp());
                        });
                }
                auto& dummy_bus = container.subsystem_cast<DummyEventBus>();
                container.register_subsystem_inplace<DummyPlugDrain>(
                    &dummy_plug, &dummy_bus);
                setup_done = true;
            }

            /* Queues the events on one clock: "clock": "local" ones run on
             * this process's own, the rest on the session's when there is
             * one */
            auto const queue_events = [&](bool local, auto const& start_of) {
                /* On a stepped clock, input waits for the app's next tick;
                 * delays count from now, the app's rounding from 0 */
                auto const base = dummy_plug.now();
                std::function<compo::duration(compo::duration)> on_ticks;
                if(config.contains("frame_delta") && dummy_plug.tick_round)
                    on_ticks = [&dummy_plug, base](compo::duration d) {
                        return std::chrono::duration_cast<compo::duration>(dummy_plug.tick_round(base + d) - base);
                    };
                for(auto const& event : config["events"])
                {
                    if(!event.contains("type"))
                        continue;
                    if((event.value("clock", std::string()) == "local") != local)
                        continue;
                    if(!in_segment(event, segment))
                        continue;
                    const auto type = type_to_enum(event, "type");

                    if(type != type_t::cs)
                        cDebug("- {}: {}", magic_enum::enum_name(type), event.dump());

                    switch(type)
                    {
                    case type_t::controller_axis:
                    case type_t::controller_button:
                    case type_t::cs:
                    case type_t::controller_connect:
                    case type_t::key:
                    case type_t::text:
                    case type_t::mouse_button:
                    case type_t::mouse_move: {
                        auto shifted    = event;
                        shifted["time"] = start_of(event).count();
                        queue_input_event(input_bus, &dummy_controllers, type, shifted, on_ticks);
                        break;
                    }
                    case type_t::screenshot: {
                        auto start_time = start_of(event);
                        rq::runtime_queue::QueueShot(
                            rq::runtime_queue::GetCurrentQueue().value(),
                            start_time,
                            [&dummy_plug, &perf_monitor, &container, event]() {
                                auto name = event.value("name", "dummy_screenshot");
                                if(!dummy_plug.defer_to_swap)
                                {
                                    PerformanceMonitor::proxy_type proxy(container);
                                    perf_monitor.capture_screenshot(
                                        proxy,
                                        name,
                                        container.relative_timestamp());
                                    return;
                                }
                                dummy_plug.pending_actions.push_back(
                                    {.screenshot = name,
                                     .settle = event.value("settle_frames", 2u)});
                            })
                            .assume_value();
                        break;
                    }
                    case type_t::custom: {
                        DummyEvent out{};
                        out.event = event.value("type", std::string{});
                        out.data  = event;
                        out.data.erase("type");
                        out.data.erase("time");
                        out.data.erase("clock");
                        auto start_time = start_of(event);
                        rq::runtime_queue::QueueShot(
                            rq::runtime_queue::GetCurrentQueue().value(),
                            start_time,
                            [&dummy_plug, out]() mutable {
                                /* Queued rather than injected here: several events
                                 * can come due in one pass, and one scheduled after
                                 * a screenshot must not land in its frame. */
                                dummy_plug.pending_actions.push_back(
                                    {.event = out.event, .data = out.data});
                            })
                            .assume_value();
                        break;
                    }
                    case type_t::none:
                        break;
                    }
                }
            };

            auto const queue_end = [&](auto const& start_of) {
                if(!config.contains("end_time"))
                    return;
                auto const [lo, hi] = window(segment);
                libc_types::u32 const end = config.value("end_time", 0u);
                if(end < lo || end >= hi)
                    return;
                auto& counter = container.register_subsystem_inplace<FrameCounter>();
                rq::runtime_queue::QueueShot(
                    rq::runtime_queue::GetCurrentQueue().value(),
                    start_of(config, "end_time"),
                    [&container, &counter]() {
                        auto  window  = container.service<Windowing>();
                        auto* appInfo = container.service<comp_app::AppInfo>();
                        appInfo->add(
                            "run:totalFrames",
                            std::to_string(counter.frame_counter));
                        appInfo->add(
                            "run:dummyPlug",
                            platform::url::constructors::MkUrl(
                                platform::env::var("DUMMY_PLUG_CONFIG").value())
                                .path()
                                .fileBasename()
                                .internUrl);
                        window->close();
                    })
                    .assume_value();
            };
            /* Past a sync point, both clocks start over at its release */
            auto const mark_due = [&](auto const& start_of) {
                if(segment < syncs.size())
                    segment_due = std::chrono::steady_clock::now() +
                                  start_of(nlohmann::json{{"time", syncs[segment].first}});
            };
            if(flag)
            {
                libc_types::u32 const base = window(segment).first;
                auto const start_of = [base](nlohmann::json const& event,
                                             std::string_view key = "time") {
                    return std::chrono::milliseconds(event.value(key, base) - base);
                };
                queue_events(false, start_of);
                queue_events(true, start_of);
                queue_end(start_of);
                mark_due(start_of);
                return;
            }

            /* Local events go out at once; they may be what starts the
             * session */
            if(dummy_plug.session && !local_queued)
            {
                queue_events(true, [](nlohmann::json const& event) {
                    return std::chrono::milliseconds(event.value("time", 0u));
                });
                local_queued = true;
            }

            /* Session time: wait for the app to know it, or give up on it */
            if(dummy_plug.session)
            {
                using namespace std::chrono;
                if(!session_wait_start)
                    session_wait_start = steady_clock::now();
                if(!dummy_plug.session_clock || !dummy_plug.session_clock())
                {
                    auto const waited = steady_clock::now() - *session_wait_start;
                    if(waited < milliseconds(config.value("session_wait_ms", 60000u)))
                        return;
                    cWarning("No session clock came up, using frame time");
                    dummy_plug.session = false;
                }
            }
            /* Event times are on the session clock, which has run a while,
             * or on a stepped one from the loaded frame: the frames before
             * queueing would otherwise shift them by the frame rate */
            auto const elapsed =
                dummy_plug.session || config.contains("frame_delta")
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(
                          dummy_plug.now())
                    : std::chrono::milliseconds(0);
            auto const start_of = [elapsed](nlohmann::json const& event,
                                            std::string_view key = "time") {
                auto const at = std::chrono::milliseconds(event.value(key, 0u));
                return at > elapsed ? at - elapsed : std::chrono::milliseconds(0);
            };
            cDebug(
                "Queueing dummy plug events{}",
                dummy_plug.session ? " on the session clock" : "");
            queue_events(false, start_of);
            if(!local_queued)
                queue_events(true, start_of);
            queue_end(start_of);
            mark_due(start_of);
            flag = true;
        };

        rq::runtime_queue::QueuePeriodic(
            rq::runtime_queue::GetCurrentQueue().value(),
            std::chrono::milliseconds(100),
            std::move(emit_events))
            .assume_value();
    }

    if(config.contains("audio"))
    {
        auto  audio_config  = config["audio"];
        auto& output_config = dummy_plug.audio_config;

        output_config.frequency = audio_config.value("frequency", 44100u);
        output_config.channels  = audio_config.value("channels", 2u);
        output_config.bits      = audio_config.value("bits", 16u);
        output_config.format    = magic_enum::enum_cast<audio_format_t>(
                                   audio_config.value("format", std::string()))
                                   .value_or(audio_format_t::pcm);
    }
}

namespace {
/* Writes what the controllers did as dummy plug events: sampled every
 * `interval` ms as whole pad states ("cs"), one event when any button or
 * axis changed since the last written, which stays compact over a long run
 * of small stick moves. Or coarsely: a stick is noted when it crosses a
 * step, a button with how long it was held */
struct InputRecorder
    : compo::SubsystemBase
    , AppLoadableService
{
    using type     = InputRecorder;
    using services = detail::subsystem_list<InputRecorder>;
    using f32      = libc_types::f32;
    using u32      = libc_types::u32;
    using u64      = libc_types::u64;
    using u8       = libc_types::u8;

    InputRecorder(std::string path, f32 step, u32 interval, u8 quantum, dummy_plug::Config const* plug)
        : m_path(std::move(path))
        , m_step(step)
        , m_interval(interval)
        , m_quantum(quantum)
        , m_plug(plug)
    {
        priority = 31;
    }

    void unload(entity_container&, app_error&) final
    {
        write();
    }

    virtual void start_frame(ContainerProxy& p, time_point const& t) final
    {
        auto* controllers = p.service<comp_app::ControllerInput>();
        if(!controllers)
            return;
        /* A replay's clock starts once the app is loaded: so does this one */
        if(auto* app = p.service<comp_app::AppInfo>();
           app && app->state() != comp_app::interfaces::AppInfo::loaded)
            return;
        if(!m_start)
        {
            m_start = t;
            if(m_plug && m_plug->tick_clock)
                m_first_tick = m_plug->tick_clock();
        }
        u32 const now = static_cast<u32>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t - *m_start).count());
        m_end = now;
        if(m_seen.size() < controllers->count())
            m_seen.resize(controllers->count());
        /* Sampled by the app's ticks when it has them: the app hands over
         * the state each tick consumed (tick_input), so nothing here is
         * sampled; else on the interval's grid */
        bool const by_tick = m_interval > 0 && m_plug && m_plug->tick_clock;
        bool       sample  = !by_tick && (m_interval == 0 || !m_next_sample || now >= *m_next_sample);
        if(sample && m_interval > 0)
            m_next_sample = (m_next_sample ? *m_next_sample : now) + m_interval;
        for(u32 i = 0; i < controllers->count(); i++)
        {
            auto const state = controllers->state(i);
            auto&      seen  = m_seen[i];
            if(!seen.connected)
            {
                seen.connected = true;
                m_events.push_back({{"time", now}, {"type", "controller_connect"}, {"index", i}});
            }
            if(m_interval > 0)
            {
                if(sample)
                    sample_pad(i, state, seen, now);
                continue;
            }
            for(u8 a = 0; a < 6; a++)
            {
                f32 const value = quantise(state.axes.d[a] / 32767.f);
                if(value == seen.axes[a])
                    continue;
                seen.axes[a] = value;
                m_events.push_back({
                    {"time", now},
                    {"type", "controller_axis"},
                    {"axis", name_of<CIControllerAxisMapping>(Coffee::Input::CK_AXIS_BASE + a, "CK_AXIS_")},
                    {"value", value},
                    {"index", i},
                });
            }
            for(u8 b = 0; b < 16; b++)
            {
                bool const down = (state.buttons.d >> b) & 1;
                if(down && !seen.pressed[b])
                    seen.pressed[b] = now;
                else if(!down && seen.pressed[b])
                {
                    u32 const at = *std::exchange(seen.pressed[b], std::nullopt);
                    m_events.push_back({
                        {"time", at},
                        {"type", "controller_button"},
                        {"button", name_of<CIControllerButtonMapping>(Coffee::Input::CK_BUTTON_BASE + b, "CK_BUTTON_")},
                        {"duration", std::max(now - at, 1u)},
                        {"index", i},
                    });
                }
            }
        }
    }

  private:
    using CIControllerAxisMapping   = Coffee::Input::CIControllerAxisMapping;
    using CIControllerButtonMapping = Coffee::Input::CIControllerButtonMapping;

    struct controller_t
    {
        bool                                 connected{false};
        std::array<f32, 6>                   axes{};
        std::array<std::optional<u32>, 16>   pressed{};
        /* Sampled mode: what was last written */
        libc_types::u16                      buttons{0};
        std::array<libc_types::i8, 6>        pad{};
        bool                                 written{false};
    };

  public:
    /* The state a tick consumed, from the app */
    void tick_input(u64 tick, u32 index, libc_types::u16 buttons, std::array<libc_types::i16, 6> const& axes)
    {
        if(!m_start || !m_first_tick)
            return;
        if(m_seen.size() <= index)
            m_seen.resize(index + 1);
        Coffee::Input::CIControllerState state{};
        state.buttons.d = buttons;
        for(u8 a = 0; a < 6; a++)
            state.axes.d[a] = axes[a];
        /* Floored on whole microseconds per tick, as the replay's frames are */
        u64 const tick_us = 1'000'000 / std::max<u32>(m_plug ? m_plug->ticks_per_second : 30, 1);
        u32 const stamp   = static_cast<u32>((tick - std::min(tick, *m_first_tick)) * tick_us / 1000);
        sample_pad(index, state, m_seen[index], stamp);
    }

  private:
    /* One pad state as the plug plays it back, a "cs" event: 4 hex digits
     * of buttons then six axis bytes, written only when it differs from
     * the last */
    void sample_pad(u32 index, Coffee::Input::CIControllerState const& state, controller_t& seen, u32 now)
    {
        std::array<libc_types::i8, 6> pad{};
        for(u8 a = 0; a < 6; a++)
        {
            long value = std::lround(state.axes.d[a] / 258.f);
            /* Live sticks jitter; a quantum keeps a held stick to one state */
            if(m_quantum > 1)
                value = std::lround(static_cast<f32>(value) / m_quantum) * m_quantum;
            pad[a] = static_cast<libc_types::i8>(std::clamp(value, -127l, 127l));
        }
        if(seen.written && seen.buttons == state.buttons.d && seen.pad == pad)
            return;
        seen.written = true;
        seen.buttons = state.buttons.d;
        seen.pad     = pad;
        char hex[24];
        std::snprintf(
            hex,
            sizeof(hex),
            "%04x%02x%02x%02x%02x%02x%02x",
            static_cast<unsigned>(state.buttons.d),
            static_cast<unsigned>(static_cast<u8>(pad[0])),
            static_cast<unsigned>(static_cast<u8>(pad[1])),
            static_cast<unsigned>(static_cast<u8>(pad[2])),
            static_cast<unsigned>(static_cast<u8>(pad[3])),
            static_cast<unsigned>(static_cast<u8>(pad[4])),
            static_cast<unsigned>(static_cast<u8>(pad[5])));
        m_events.push_back({{"time", now}, {"type", "cs"}, {"i", index}, {"state", hex}});
    }

    f32 quantise(f32 value) const
    {
        return std::clamp(std::round(value / m_step) * m_step, -1.f, 1.f);
    }

    template<typename E>
    static std::string name_of(int value, std::string_view prefix)
    {
        auto const name = magic_enum::enum_name(static_cast<E>(value));
        return std::string(name.starts_with(prefix) ? name.substr(prefix.size()) : name);
    }

    void write()
    {
        /* Buttons still held at the end are let go there */
        for(u32 i = 0; i < m_seen.size() && m_interval > 0; i++)
            if(m_seen[i].written && (m_seen[i].buttons != 0 || m_seen[i].pad != std::array<libc_types::i8, 6>{}))
                sample_pad(i, {}, m_seen[i], m_end);
        for(u32 i = 0; i < m_seen.size() && m_interval == 0; i++)
            for(u8 b = 0; b < 16; b++)
                if(auto const at = m_seen[i].pressed[b])
                    m_events.push_back({
                        {"time", *at},
                        {"type", "controller_button"},
                        {"button", name_of<CIControllerButtonMapping>(Coffee::Input::CK_BUTTON_BASE + b, "CK_BUTTON_")},
                        {"duration", std::max(m_end - *at, 1u)},
                        {"index", i},
                    });
        std::stable_sort(m_events.begin(), m_events.end(), [](auto const& a, auto const& b) {
            return a["time"].template get<u32>() < b["time"].template get<u32>();
        });
        nlohmann::json out = {
            {"comment", "Recorded with DUMMY_PLUG_RECORD"},
            {"end_time", m_end + 1000},
            {"events", m_events},
        };
        /* Tick-stamped states replay frame-locked, a tick a frame */
        if(m_interval > 0 && m_plug && m_plug->tick_clock)
            out["frame_delta"] = 1000.0 / std::max<u32>(m_plug->ticks_per_second, 1);
        auto file = Coffee::Resource(
            platform::url::constructors::MkUrl(m_path, semantic::RSCA::SystemFile));
        /* One event a line: readable, and a long recording stays small */
        std::string text = "{\n";
        for(auto const& [key, value] : out.items())
            if(key != "events")
                text += "    \"" + key + "\": " + value.dump() + ",\n";
        text += "    \"events\": [\n";
        for(size_t i = 0; i < m_events.size(); i++)
            text += "        " + m_events[i].dump() + (i + 1 < m_events.size() ? ",\n" : "\n");
        text += "    ]\n}\n";
        file = semantic::BytesConst::ofString(std::string_view(text));
        Coffee::FileCommit(
            file, semantic::RSCA::NewFile | semantic::RSCA::Discard | semantic::RSCA::WriteOnly);
        cDebug(
            "Recorded {} input events to {}, ticks from {}",
            m_events.size(),
            m_path,
            m_first_tick.value_or(0));
    }

    std::string                 m_path;
    f32                         m_step;
    u32                         m_interval; /*!< ms between pad samples, 0 = per frame, coarse */
    u8                          m_quantum;  /*!< Sampled axes snap to multiples of this, 8-bit */
    dummy_plug::Config const*   m_plug;
    std::optional<u64>          m_first_tick; /*!< The tick a replay's clock would start on */
    std::optional<u32>          m_next_sample;
    std::optional<time_point>   m_start;
    u32                         m_end{0};
    std::vector<controller_t>   m_seen;
    std::vector<nlohmann::json> m_events;
};
} // namespace

void insert_input_recorder(
    AppLoadableService::entity_container& container, dummy_plug::Config& dummy_plug)
{
    auto const path = platform::env::var("DUMMY_PLUG_RECORD");
    if(!path)
        return;
    /* The stick step: coarse mode's grid, and in sampled mode the 8-bit
     * quantum when given (0.05 = multiples of 6) */
    libc_types::f32 step    = .25f;
    libc_types::u8  quantum = 0;
    if(auto const s = platform::env::var("DUMMY_PLUG_RECORD_STEP"))
    {
        step    = std::max(std::stof(*s), .01f);
        quantum = static_cast<libc_types::u8>(std::clamp(std::lround(step * 127.f), 1l, 64l));
    }
    /* Sampled pad states every so many ms, stamped by tick so a replay
     * lands where the run did; 0 for the coarse wall-clock events */
    libc_types::u32 interval = 33;
    if(auto const s = platform::env::var("DUMMY_PLUG_RECORD_INTERVAL"))
        interval = static_cast<libc_types::u32>(std::max(std::stoi(*s), 0));
    auto& recorder = container.register_subsystem_inplace<InputRecorder>(
        *path, step, interval, quantum, &dummy_plug);
    if(interval > 0)
        dummy_plug.tick_input = [&recorder](
                                    libc_types::u64 tick, libc_types::u32 index, libc_types::u16 buttons,
                                    std::array<libc_types::i16, 6> const& axes) {
            recorder.tick_input(tick, index, buttons, axes);
        };
    container.register_subsystem_services<InputRecorder>(&recorder);
    cDebug("Recording input to {}", *path);
}

#if defined(COFFEE_EMSCRIPTEN)
extern "C" EMSCRIPTEN_KEEPALIVE int coffee_app_loaded()
{
    auto* container = ::comp_app::currentContainer();
    auto* app_info =
        container ? container->service<comp_app::AppInfo>() : nullptr;
    return (app_info &&
            app_info->state() == comp_app::interfaces::AppInfo::loaded)
               ? 1
               : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void coffee_dummy_plug_event(
    const char* json_str)
{
    if(!json_str)
        return;

    nlohmann::json event;
    try
    {
        event = nlohmann::json::parse(json_str);
    } catch(std::exception const& e)
    {
        cDebug("dummy plug live: invalid event JSON: {}", e.what());
        return;
    }

    if(!event.is_object() || !event.contains("type"))
        return;

    auto* current = ::comp_app::currentContainer();
    if(!current)
        return;
    auto&      container = *current;
    const auto type =
        magic_enum::enum_cast<type_t>(event.value("type", std::string_view()))
            .value_or(type_t::custom);
    event["time"] = 0u;

    switch(type)
    {
    case type_t::controller_axis:
    case type_t::controller_button:
    case type_t::cs:
    case type_t::controller_connect:
    case type_t::key:
    case type_t::text:
    case type_t::mouse_button:
    case type_t::mouse_move: {
        if(auto* input_bus =
               container
                   .service<comp_app::BasicEventBus<Coffee::Input::CIEvent>>())
            queue_input_event(
                input_bus,
                C_DCAST<DummyControllerInput>(
                    container.service<comp_app::ControllerInput>()),
                type,
                event);
        break;
    }
    case type_t::custom: {
        DummyEvent out{};
        out.event = event.value("type", std::string{});
        out.data  = event;
        out.data.erase("type");
        out.data.erase("time");
        out.data.erase("clock");
        // cDebug("dummy plug live: custom event {} => {}", out.event,
        //        out.data.dump());
        container.subsystem_cast<DummyEventBus>().process(out, nullptr);
        break;
    }
    case type_t::screenshot:
    case type_t::none:
        break;
    }
}
#endif

} // namespace comp_app::dummy_plug
