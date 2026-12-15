#include "peripherals/stl/thread_types.h"
#include "platforms/sysinfo.h"
#include <coffee/comp_app/bundle.h>

#include <coffee/comp_app/app_events.h>
#include <coffee/comp_app/eventapp_wrapper.h>
#include <coffee/comp_app/gl_config.h>
#include <coffee/comp_app/performance_monitor.h>
#include <coffee/comp_app/stat_providers.h>

#include <algorithm>
#include <coffee/core/CProfiling>
#include <coffee/core/base_state.h>
#include <coffee/core/coffee.h>
#include <coffee/core/debug/formatting.h>
#include <coffee/core/task_queue/task.h>
#include <coffee/core/types/display/event.h>
#include <coffee/core/types/input/event_types.h>
#include <coffee/strings/format.h>
#include <coffee/image/cimage.h>
#include <peripherals/libc/output_ops.h>
#include <peripherals/libc/signals.h>
#include <peripherals/stl/base64.h>
#include <peripherals/stl/magic_enum.hpp>
#include <peripherals/stl/string_ops.h>
#include <platforms/environment.h>
#include <platforms/stacktrace.h>
#include <utility>

#if !defined(COFFEE_GEKKO)
// Not implementable on Gekko
#include <coffee/comp_app/file_mapper.h>
#include <coffee/comp_app/file_watcher.h>
#endif

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
#include <coffee/comp_app/dummy_plug.h>
#endif

#if defined(COFFEE_EMSCRIPTEN)
#include <emscripten/emscripten.h>
#endif

#if defined(FEATURE_ENABLE_EGLComponent)
#include <coffee/egl/egl_comp.h>
#endif

#if defined(FEATURE_ENABLE_X11Component)
#include <coffee/x11/x11_comp.h>
#endif

#if defined(FEATURE_ENABLE_GLADComponent_Dynamic) ||   \
    defined(FEATURE_ENABLE_GLADComponent_ESDynamic) || \
    defined(FEATURE_ENABLE_GLADComponent_ES2Dynamic)
#include <coffee/glad/glad_comp.h>
#endif

#if defined(FEATURE_ENABLE_SDL3Components)
#include <coffee/sdl3_comp/sdl3_components.h>
#endif

#if defined(FEATURE_ENABLE_GLKitComponent)
#include <coffee/glkit/glkit_comp.h>
#endif

#if defined(FEATURE_ENABLE_ANativeComponent)
#include <coffee/anative/anative_comp.h>
#endif

#if defined(FEATURE_ENABLE_CogComponent)
#include <coffee/cog_comp/cog_comp.h>
#endif

#if defined(FEATURE_ENABLE_UIKitGestures)
#include <coffee/uikit/uikit_comp.h>
#endif

#if defined(FEATURE_ENABLE_EmscriptenComponents)
#include <coffee/emscripten_comp/emscripten_components.h>
#endif

#if defined(FEATURE_ENABLE_DispManXComponent)
#include <coffee/dispmanx/dispmanx_comp.h>
#endif

#if defined(FEATURE_ENABLE_TerminalComponents)
#include <coffee/terminal_comp/terminal_components.h>
#endif

#if defined(FEATURE_ENABLE_NVMLComponents)
#include <nvml_comp/nvml_comp.h>
#endif

#if defined(FEATURE_ENABLE_PVRComponents)
#include <pvr/pvr_components.h>
#endif

#if defined(FEATURE_ENABLE_GLGPUStats_Dynamic) ||    \
    defined(FEATURE_ENABLE_GLGPUStats_ESDynamic) ||  \
    defined(FEATURE_ENABLE_GLGPUStats_ES2Dynamic) || \
    defined(FEATURE_ENABLE_GLGPUStats_ES) ||         \
    defined(FEATURE_ENABLE_GLGPUStats_ES2)
#define USES_GLGPUSTATS 1
#include <glgpustats/glgpustats.h>
#endif

#if defined(FEATURE_ENABLE_GLScreenshot_ES2Dynamic) || \
    defined(FEATURE_ENABLE_GLScreenshot_ESDynamic) ||  \
    defined(FEATURE_ENABLE_GLScreenshot_ES) ||         \
    defined(FEATURE_ENABLE_GLScreenshot_Dynamic)
#define USES_GLSCREENSHOT 1
#include <glscreenshot/screenshot.h>
#endif

#if defined(FEATURE_ENABLE_GLKitComponent) || \
    defined(FEATURE_ENABLE_ANativeComponent) || defined(COFFEE_EMSCRIPTEN)
#define USES_LINKED_GL 1
#endif

#if defined(FEATURE_ENABLE_GLADComponent_Dynamic) ||    \
    defined(FEATURE_ENABLE_GLADComponent_ESDynamic) ||  \
    defined(FEATURE_ENABLE_GLADComponent_ES2Dynamic) || \
    defined(FEATURE_ENABLE_EGLComponent) ||             \
    defined(FEATURE_ENABLE_SDL3Components) || USES_LINKED_GL
#define USES_GL 1
#endif

using Coffee::Logging::cVerbose;

namespace comp_app {

namespace {

constexpr bool enable_screenshots =
    !compile_info::platform::is_emscripten &&
#if !defined(USES_GLSCREENSHOT)
    false
#else
    true
#endif
    ;

[[maybe_unused]] void printConfig(AppLoader& loader)
{
    using Coffee::cDebug;
#if USES_GL
    {
        auto& glConf = loader.config<GLConfig>();
        cDebug(
            "comp_app::GLConfig: version={0}:{1}.{2} ({3}) fmt={4} depth={5}",
            (glConf.profile & GLConfig::Profile::Core) ? "core" : "es",
            glConf.version.major,
            glConf.version.minor,
            glConf.versionIsFixed ? "fixed" : "dynamic",
            magic_enum::enum_name(glConf.framebufferFmt),
            magic_enum::enum_name(glConf.depthFmt));
    }
#endif
    {
        using enum_helpers::feval;
        auto& windowConfig = loader.config<WindowConfig>();
        cDebug(
            "comp_app::WindowConfig: size={0}x{1} title={2} windowed={3} "
            "fullscreen={4} highdpi={5}",
            windowConfig.size.w,
            windowConfig.size.h,
            windowConfig.title,
            feval(windowConfig.flags, window_flags_t::windowed),
            feval(windowConfig.flags, window_flags_t::fullscreen),
            feval(windowConfig.flags, window_flags_t::high_dpi));
    }
}

rq::runtime_queue* loop_main_queue = nullptr;
bool               is_loaded       = false;

} // namespace

void setup_container(detail::EntityContainer& container)
{
    if(is_loaded)
        return;

    using namespace Coffee;
    DProfContext _("Bundle::Setup");

#if defined(COFFEE_EMSCRIPTEN)
    emscripten_set_main_loop_expected_blockers(1);
#endif

    app_error appec;
    auto      services = container.services_with<AppLoadableService>(
        compo::sorter::
            priority_ranked<AppLoadableService, compo::SubsystemBase>);
    cDebug("{0} services to load:", services.size());
    for(auto& service : services)
        cDebug(
            " - {0} : {1}",
            platform::stacktrace::demangle::name(
                dynamic_cast<compo::SubsystemBase*>(service)
                    ->subsystem_name()
                    .data()),
            magic_enum::enum_name(service->current_state()));
    for(auto& service : services)
    {
        if(service->is_loaded())
            continue;
        auto service_name = platform::stacktrace::demangle::name(
            dynamic_cast<compo::SubsystemBase*>(service)
                ->subsystem_name()
                .data());
        cDebug(" - Loading {0}", service_name);
        if(!service->do_load(container, appec))
            Throw(
                std::runtime_error(
                    "failed to start service: " + service_name + ": " +
                    appec.message()));
        C_ERROR_CHECK(appec);
    }

    is_loaded = true;
}

bool loop_container(detail::EntityContainer& container)
{
    auto window = container.service<Windowing>();
    if(!window)
        return true;
    if(window->notifiedClose())
        return false;
    if(!loop_main_queue)
    {
        static bool warned_once = false;
        auto        queue       = rq::runtime_queue::GetCurrentQueue();
        if(queue.has_value())
        {
            using namespace std::chrono_literals;

            loop_main_queue = queue.value();

            C_UNUSED(auto res) = rq::runtime_queue::QueuePeriodic(
                loop_main_queue, 500ms, [&container]() {
                    auto services =
                        container.services_with<AppLoadableService>();
                    for(auto& loadable : services)
                    {
                        if(!loadable->is_loaded())
                        {
                            app_error ec;
                            loadable->do_load(container, ec);
                        }
                    }
                });
        }
    }

    container.exec();
    if(loop_main_queue)
        loop_main_queue->execute_tasks();

    if(auto windowing = container.service<Windowing>();
       windowing && windowing->notifiedClose())
    {
        if(auto* display_bus =
               container
                   .service<comp_app::BasicEventBus<Coffee::Display::Event>>())
        {
            Coffee::Display::Event event;
            event.type = Coffee::Display::Event::TransitionBackground;
            display_bus->inject(event, nullptr);
        }
    }

    return true;
}

void cleanup_container(detail::EntityContainer& container)
{
    using namespace Coffee;
    DProfContext _("Bundle::Cleanup");

    app_error appec;
    auto      services =
        container.services_with<AppLoadableService>(Components::reverse_query);
    for(auto& service : services)
    {
        if(!service->is_loaded())
            continue;
        service->do_unload(container, appec);
    }

    loop_main_queue = nullptr;
    is_loaded       = false;
}

void setup_and_loop_container(detail::EntityContainer& container)
{
    if(!is_loaded)
        setup_container(container);

    loop_container(container);
}

struct DefaultAppInfo
    : interfaces::AppInfo
    , AppService<DefaultAppInfo, AppInfo>
{
    virtual void        add(text_type key, text_type value) final;
    virtual text_type_t get(text_type key) final;

    virtual state_t state() const;
    virtual void    setState(state_t state);

  private:
    state_t m_current_state{state_t::unloaded};
};

struct DefaultHIDPreferences
    : interfaces::HIDPreferences
    , AppService<DefaultHIDPreferences, HIDPreferences>
{
};

void DefaultAppInfo::add(text_type key, text_type value)
{
    Coffee::ExtraData::Add(key, value);
}

text_type_t DefaultAppInfo::get(text_type key)
{
    auto data = Coffee::ExtraData::Get();
    auto it   = data.find(key);

    if(it == data.end())
        return {};

    return it->second;
}

interfaces::AppInfo::state_t DefaultAppInfo::state() const
{
    return m_current_state;
}

void DefaultAppInfo::setState(interfaces::AppInfo::state_t state)
{
    m_current_state = state;
}

void emscripten_loop()
{
    setup_and_loop_container(createContainer());
}

struct app_loadable_matcher
{
    static bool match(Coffee::Components::SubsystemBase* subsys)
    {
        return C_DCAST<AppLoadableService>(subsys) != nullptr;
    }
};

static std::shared_ptr<detail::EntityContainer> container;

detail::EntityContainer* currentContainer()
{
    return container.get();
}

detail::EntityContainer& createContainer()
{
    if(container)
        return *container;

    container = std::make_shared<detail::EntityContainer>();

    if constexpr(
        compile_info::platform::is_unix &&
        !compile_info::platform::is_emscripten)
    {
        auto handler = [](int) {
            if(!container)
                return;
            if(auto windowing = container->service<Windowing>())
                windowing->close();
        };
        libc::signal::install(libc::signal::sig::interrupt, handler);
        libc::signal::install(libc::signal::sig::terminate, handler);
    }

    return *container;
}

void configureDefaults(AppLoader& loader)
{
    Coffee::DProfContext _("comp_app::configureDefaults");

    rq::runtime_queue::CreateNewQueue("Main").assume_value();

    loader.addConfigs<detail::TypeList<
        WindowConfig,
        ControllerConfig,
        TouchConfig,
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
        dummy_plug::Config,
#endif
        GraphicsBindingConfig>>();

#if USES_GL
    loader.addConfigs<detail::TypeList<GLConfig>>();

    auto& glConfig          = loader.config<GLConfig>();
    glConfig.framebufferFmt = pix_fmt::RGBA8;
    glConfig.depthFmt       = pix_fmt::Depth24Stencil8;

#if defined(FEATURE_ENABLE_GLeamCommon_ES2) || \
    defined(FEATURE_ENABLE_GLeamCommon_ES2Dynamic)
    glConfig.framebufferFmt = pix_fmt::RGB565;
    glConfig.depthFmt       = pix_fmt::Depth24Stencil8;
    glConfig.profile        = GLConfig::Embedded;
    glConfig.version.major  = 2;
    glConfig.version.minor  = 0;
#elif defined(FEATURE_ENABLE_GLeamCommon_ES) || \
    defined(FEATURE_ENABLE_GLeamCommon_ESDynamic)
    glConfig.profile        = GLConfig::Embedded;
    glConfig.version.major  = 3;
    glConfig.version.minor  = 2;
#else
    glConfig.profile       = GLConfig::Core;
    glConfig.version.major = 4;
    glConfig.version.minor = 6;

#endif
#endif

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    auto& dummyPlug = loader.config<dummy_plug::Config>();
#if defined(COFFEE_EMSCRIPTEN)
    const bool dummy_has_config = false;
    const bool dummy_live =
        emscripten::args::query_params().contains("dummy_plug");
#else
    const bool dummy_has_config =
        platform::env::var("DUMMY_PLUG_CONFIG").has_value();
    const bool dummy_live = platform::env::var("DUMMY_PLUG_LIVE").has_value();
#endif
    dummyPlug.enabled = dummy_has_config || dummy_live;
    if(dummy_has_config)
    {
        if(dummyPlug.swrender != "none")
        {
            glConfig.framebufferFmt = pix_fmt::RGBA8;
            glConfig.depthFmt       = pix_fmt::Depth32;
        }

        dummy_plug::fork_dummy_plugs(createContainer(), dummyPlug);
    }
#endif

    /*
     * We *can* enable sRGB on desktop, and on Android
     * On iOS we don't have as much control over the colorspace used
     */
    // if(compile_info::platform::is_android ||
    //    (compile_info::platform::is_linux && !compile_info::platform::is_iot)
    //    || compile_info::platform::is_macos ||
    //    compile_info::platform::is_windows)
    //     glConfig.framebufferFmt = pix_fmt::SRGB8;

#if defined(FEATURE_ENABLE_X11Component)
    loader.addConfigs<detail::TypeList<x11::X11Config>>();
#if defined(COFFEE_MAEMO)
    /* The N900's screen; its GPU has no config with alpha that can be shown */
    glConfig.framebufferFmt = pix_fmt::RGB565;
    auto& x11Config  = loader.config<x11::X11Config>();
    x11Config.hildon = true;
#endif
#endif

    auto& window = loader.config<WindowConfig>();

    window.title = Coffee::State::GetAppData()->application_name;
    window.size  = {1280, 720};
    if(compile_info::platform::is_macos || compile_info::platform::is_ios ||
       compile_info::platform::is_android || compile_info::platform::is_windows)
        window.flags |= window_flags_t::high_dpi;
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    if(dummyPlug.enabled)
    {
        auto const& config = dummyPlug.config;
        if(config.contains("graphics"))
            if(config["graphics"].contains("window"))
            {
                auto const& window_config = config["graphics"]["window"];
                window.size               = {
                    window_config.value("width", 0),
                    window_config.value("height", 0),
                };
            }
    }
#endif
}

void addDefaults(
    AppLoadableService::entity_container& container,
    AppLoader&                            loader,
    app_error&                            ec)
{
    enum SelectedWindowLibrary
    {
        Windower_Default,
        Windower_SDL3,    // The standard
        Windower_UIKit,   // iOS
        Windower_ANative, // Android Native
        Windower_X11,     // Simplified X11 client, aimed at Maemo
        Windower_EGL,     // EGL-based platforms, eg. NullWS on BeagleBone
        Windower_COG,     // GameCube/DevkitPro
        Windower_DispManX,
    } selected_windowing{Windower_Default};

    Coffee::ProfContext _("comp_app::addDefaults");

    if constexpr(compile_info::debug_mode)
    {
        if(auto loader = container.service<AppLoader>())
            printConfig(*loader);
    }

    cVerbose(10, "Loading event bus: InputEvent, DisplayEvent, AppEvent");
    loader.loadAll<subsystem_list<
        BasicEventBus<Coffee::Input::CIEvent>,
        BasicEventBus<Coffee::Display::Event>,
        BasicEventBus<AppEvent>,
        DefaultHIDPreferences,
        DefaultAppInfo>>(container, ec);
#if !defined(COFFEE_GEKKO)
    container.register_subsystem_inplace<FileMapper>();
    container.register_subsystem_inplace<FileWatcher>();
#endif

#if defined(FEATURE_ENABLE_ANativeComponent)
    loader.loadAll<subsystem_list<anative::AndroidEventBus>>(container, ec);
#endif

    BasicEventBus<AppEvent>* app_bus =
        container.service<BasicEventBus<AppEvent>>();
    app_bus->addEventFunction<LifecycleEvent>(
        2048, [&container](AppEvent&, LifecycleEvent* event) {
            switch(event->lifecycle_type)
            {
                //        case LifecycleEvent::Startup:
                //            break;
            case LifecycleEvent::Foreground:
                setup_container(container);
                break;
            case LifecycleEvent::FrameRequested:
                loop_container(container);
                break;
#if defined(COFFEE_APPLE_MOBILE)
            case LifecycleEvent::Background:
#endif
            case LifecycleEvent::ResourcesLost:
            case LifecycleEvent::Terminate:
                cleanup_container(container);
                break;
            default:
                break;
            }
        });

    auto& appInfo = *container.service<AppInfo>();

    if constexpr(/*compile_info::debug_mode && compile_info::profiler::enabled*/
                 true)
    {
        Coffee::cDebug("PerformanceMonitor service enabled");
        loader.registerAll<type_safety::type_list_t<PerformanceMonitor>>(
            container, ec);
        C_ERROR_CHECK(ec);
    } else
    {
        Coffee::cDebug(
            "PerformanceMonitor service disabled: debug_mode={} profiler={}",
            compile_info::debug_mode,
            compile_info::profiler::enabled);
    }

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    auto& dummyPlug = loader.config<dummy_plug::Config>();

    if(dummyPlug.enabled)
    {
        auto& container = createContainer();
        dummy_plug::insert_dummy_plug(container, dummyPlug);
        app_error ec;
        loader.loadAll<subsystem_list<dummy_plug::DummyEventBus>>(
            container, ec);
    }
    dummy_plug::insert_input_recorder(createContainer(), dummyPlug);
#endif

    /* Selection of window/event manager */
    cVerbose(10, "Loading windowing library");
#if defined(FEATURE_ENABLE_EGLComponent) && \
    defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    if(dummyPlug.enabled && (dummyPlug.swrender == "llvmpipe" ||
                             dummyPlug.swrender == "surfaceless"))
    {
        loader.registerAll<egl::SurfacelessServices>(container, ec);
        C_ERROR_CHECK(ec);
        appInfo.add(
            "window:library", "EGL Surfaceless (" + dummyPlug.swrender + ")");
        selected_windowing = Windower_EGL;
        cVerbose(10, "Selecting surfaceless EGL backend");
    } else
#endif
    {
        std::map<SelectedWindowLibrary, std::function<void()>>
            windowingCandidates = {
#if defined(FEATURE_ENABLE_SDL3Components)
                {Windower_SDL3,
                 [&] -> void {
                     loader.registerAll<sdl3::Services>(container, ec);
                     C_ERROR_CHECK(ec);
                     /* Unlike SDL2, the SDL3 Emscripten port builds the
                      * joystick backend, so this is registered everywhere */
                     loader.registerAll<
                         type_safety::type_list_t<sdl3::ControllerInput>>(
                         container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add(
                         "window:library",
                         "SDL3 " + appInfo.get("sdl3:version"));
                 }},
#endif
#if defined(FEATURE_ENABLE_X11Component)
                {Windower_X11,
                 [&] -> void {
                     loader.registerAll<x11::Services>(container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add("window:library", "X11");
                 }},
#endif
#if defined(FEATURE_ENABLE_GLKitComponent)
                {Windower_UIKit,
                 [&] -> void {
                     loader.registerAll<glkit::Services>(container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add("window:library", "Apple GLKit");
                 }},
#endif
#if defined(FEATURE_ENABLE_ANativeComponent)
                {Windower_UIKit,
                 [&] -> void {
                     loader.registerAll<anative::Services>(container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add("window:library", "Android NativeActivity");
                 }},
#endif
#if defined(FEATURE_ENABLE_CogComponent)
                {Windower_COG,
                 [&] -> void {
                     /* There is no window */
                 }},
#endif
#if defined(FEATURE_ENABLE_DispManXComponent)
                {Windower_DispManX,
                 [&] -> void {
                     loader.registerAll<type_safety::type_list_t<
                         comp_app::PtrNativeWindowInfoService,
                         dispmanx::Windowing>>(container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add("window:library", "DispManX");
                 }},
#endif
#if defined(FEATURE_ENABLE_EGLComponent)
                {Windower_EGL,
                 [&] -> void {
                     // For when there's no window creation necessary
                     // For example NullWS on SGX
                     loader
                         .registerAll<type_safety::type_list_t<egl::Windowing>>(
                             container, ec);
                     C_ERROR_CHECK(ec);
                     appInfo.add("window:library", "EGL Headless");
                 }},
#endif
            };

        if(selected_windowing != Windower_Default)
            windowingCandidates[selected_windowing]();
        else
        {
            for(auto const& [_, activator] : windowingCandidates)
            {
                activator();
                break;
            }
        }

#if defined(FEATURE_ENABLE_TerminalComponents)
        if(libc::io::terminal::interactive())
        {
            loader.registerAll<terminal::Services>(container, ec);
            C_ERROR_CHECK(ec);
            appInfo.add("input:terminal", "enabled");
        }
#endif

#if !defined(FEATURE_ENABLE_SDL3Components) &&    \
    !defined(FEATURE_ENABLE_X11Component) &&      \
    !defined(FEATURE_ENABLE_GLKitComponent) &&    \
    !defined(FEATURE_ENABLE_ANativeComponent) &&  \
    !defined(FEATURE_ENABLE_DispManXComponent) && \
    !defined(FEATURE_ENABLE_CogComponent) &&      \
    !defined(FEATURE_ENABLE_EGLComponent)
#error No window manager
#endif
    }

    cVerbose(10, "Loading graphics context");
#if defined(SELECT_API_OPENGL)
    appInfo.add("graphics:library", "OpenGL");

/* Selection of (E)GL context */
#if defined(FEATURE_ENABLE_EGLComponent) && \
    defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    if(dummyPlug.enabled && (dummyPlug.swrender == "llvmpipe" ||
                             dummyPlug.swrender == "surfaceless"))
    {
        appInfo.add("gl:context", "EGL (" + dummyPlug.swrender + ")");
    } else
#endif
    {
#if defined(FEATURE_ENABLE_SDL3Components)
        loader.registerAll<sdl3::GLServices>(container, ec);
        appInfo.add("gl:context", "SDL3");
#elif defined(FEATURE_ENABLE_EGLComponent)
        loader.registerAll<egl::Services>(container, ec);
        C_ERROR_CHECK(ec);
        appInfo.add("gl:context", "EGL");
#else
#error No context manager
#endif
    }

    cVerbose(10, "Loading graphics binding");
    /* Selection of GL binding */
#if GLEAM_USE_LINKED
    appInfo.add("gl:loader", "Linked");
#elif defined(FEATURE_ENABLE_GLADComponent_Dynamic) || \
    defined(FEATURE_ENABLE_GLADComponent_ESDynamic) || \
    defined(FEATURE_ENABLE_GLADComponent_ES2Dynamic)
    loader.registerAll<glad::Services>(container, ec);
    C_ERROR_CHECK(ec);
    appInfo.add("gl:loader", "GLAD");
#else
#error No OpenGL/ES binding
#endif

#elif defined(FEATURE_ENABLE_CogComponent)
    loader.registerAll<cog::Services>(container, ec);
    cVerbose(10, "COG components loaded, error={}", ec.message());
    C_ERROR_CHECK(ec);
#else
#error No graphics
#endif

#if defined(FEATURE_ENABLE_UIKitGestures)
    loader.registerAll<uikit::Services>(container, ec);
    C_ERROR_CHECK(ec);
#endif

#if defined(COFFEE_LINUX) && !defined(COFFEE_ANDROID)
    loader.registerAll<detail::subsystem_list<comp_app::SysCaptureDetection>>(container, ec);
    C_ERROR_CHECK(ec);
#endif

    if constexpr(compile_info::debug_mode)
    {
        /* TODO: Conditionally load based on availability */
        loader.registerAll<detail::subsystem_list<
            comp_app::SysMemoryStats,
            comp_app::SysCPUClock,
#if defined(COFFEE_LINUX)
            comp_app::SysHWMonStats,
#endif
            comp_app::SysGPUStats>>(container, ec);
        C_ERROR_CHECK(ec);
    }
#if defined(FEATURE_ENABLE_GLScreenshot_ES2Dynamic) || \
    defined(FEATURE_ENABLE_GLScreenshot_Dynamic) ||    \
    defined(FEATURE_ENABLE_GLScreenshot_ESDynamic) ||  \
    defined(FEATURE_ENABLE_GLScreenshot_ES)
    if constexpr(enable_screenshots)
    {
        loader.registerAll<
            detail::subsystem_list<glscreenshot::ScreenshotProvider>>(
            container, ec);
        auto& provider =
            container.subsystem_cast<glscreenshot::ScreenshotProvider>();

        provider.m_config = &loader.config<GLConfig>();
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
        provider.m_dummy_config = &loader.config<dummy_plug::Config>();
#endif
    }
#endif

#if defined(FEATURE_ENABLE_EmscriptenComponents)
    loader.registerAll<detail::subsystem_list<emscripten::BatteryProvider>>(
        container, ec);
    C_ERROR_CHECK(ec);
#endif
#if defined(FEATURE_ENABLE_PVRComponents)
    loader.registerAll<detail::subsystem_list<pvr::PVRGPUStats>>(container, ec);
    C_ERROR_CHECK(ec);
#endif
#if defined(USES_GLGPUSTATS)
    loader.registerAll<detail::subsystem_list<glgpustats::GLGPUStatsProvider>>(
        container, ec);
    C_ERROR_CHECK(ec);
#endif
#if defined(FEATURE_ENABLE_NVMLComponents)
    nvml_comp::try_load_nvml(container);
#endif

#if !defined(FEATURE_ENABLE_CogComponent)
    rq::runtime_queue::QueueImmediate(
        rq::runtime_queue::GetCurrentQueue().value(),
        std::chrono::seconds(0),
        [&container, &appInfo]() {
            if(auto dinfo = container.service<DisplayInfo>())
                for(auto i : stl_types::Range<>(dinfo->count()))
                {
                    auto idx = std::to_string(i);
                    appInfo.add(
                        "display:size:" + idx,
                        std::to_string(
                            static_cast<int>(std::round(dinfo->diagonal(i)))));
                    appInfo.add(
                        "display:dpi:" + idx,
                        std::to_string(
                            static_cast<int>(std::round(dinfo->dpi(i)))));
                    auto res = dinfo->size(i);
                    appInfo.add(
                        "display:resolution:" + idx,
                        fmt::format("{}x{}", res.w, res.h));
                }
            if(auto winfo = container.service<Windowing>())
                if(auto size = winfo->size(); size.w != 0)
                    appInfo.add(
                        "window:size", fmt::format("{}x{}", size.w, size.h));
        })
        .assume_value();
#endif
}

} // namespace comp_app

#include <coffee/core/printing/verbosity_level.h>
#include <platforms/profiling/jsonprofile.h>

namespace comp_app {

void PerformanceMonitor::start_restricted(proxy_type& p, time_point const&)
{
    using namespace platform::profiling;
    using namespace std::chrono_literals;

    auto time = compo::clock::now();

    auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        time.time_since_epoch());

    auto frametime = std::chrono::duration_cast<stl_types::chrono::seconds_f32>(
        time - m_prevFrame);

    if constexpr(compile_info::release_mode)
        return;

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    auto& dummy = p.service<AppLoader>()->config<dummy_plug::Config>();
#else
    constexpr struct dummy_the_dummy_t
    {
        const bool enabled = false;
    } dummy;
#endif

    // TODO: Something in here is very expensive on Freedreno driver

    if(frametime > 200ms && !dummy.enabled)
    {
        Coffee::Logging::cWarning(
            "Frame hitch detected! {}ms", frametime.count() * 1000.f);
        json::CaptureMetrics(
            "Frame hitch", MetricVariant::Marker, 0, timestamp);
    }

    json::CaptureMetrics(
        "Frametime",
        MetricVariant::Value,
        frametime.count() * 1000.f,
        timestamp);
    m_prevFrame = time;

    if(time < m_nextTime)
        return;

    m_nextTime = time + std::chrono::seconds(1);

    auto clock    = p.service<CPUClockProvider>();
    auto cpu_temp = p.service<CPUTempProvider>();
    auto gpu_temp = p.service<GPUTempProvider>();
    auto mem      = p.service<MemoryStatProvider>();
    auto battery  = p.service<BatteryProvider>();
    auto network  = p.service<NetworkStatProvider>();
    auto gpustats = p.services_with<interfaces::GPUStatProvider>();
    auto sensors  = p.service<SensorStatProvider>();

    m_last_results.clear();

    if(clock)
    {
        Coffee::DProfContext _(
            "compo::PerformanceMonitor::start_restricted: CPU clock query");
        u32 metric_i = 0;
        for(auto i : Range<u32>(clock->cpus()))
        {
            for(auto j : range<u32>(clock->cores(i)))
            {
                json::CaptureMetrics(
                    "CPU frequency",
                    MetricVariant::Value,
                    C_FCAST<f32>(clock->frequency(i, j)),
                    timestamp,
                    metric_i);
                metric_i++;
            }
            json::CaptureMetrics(
                "CPU governor",
                MetricVariant::Value,
                C_CAST<u32>(clock->governor(i)),
                timestamp,
                i,
                platform::info::proc::model(i)
                    .value_or(std::make_pair(std::string(), std::string()))
                    .second);
        }
        f32 load = clock->processCpuLoad();
        json::CaptureMetrics(
            "CPU process load",
            MetricVariant::Value,
            load,
            timestamp);
        m_last_results["CPU load"] = fmt::format("{:.1f}%", load);
        Coffee::DProfContext __(
            "compo::PerformanceMonitor::start_restricted: CPU thread load "
            "query");
        u32 top3{};
        auto thread_loads = clock->threadCpuLoads();
        std::ranges::sort(thread_loads, [](auto const& l1, auto const& l2) {
            return l1.cpu_load > l2.cpu_load;
        });
        for(auto const& tl : thread_loads)
        {
            json::CaptureMetrics(
                "CPU thread load",
                MetricVariant::Value,
                tl.cpu_load,
                timestamp,
                tl.tid,
                tl.name);
            if(top3++ < 3)
                m_last_results[fmt::format("Thread \"{}\"", tl.name)] =
                    fmt::format("{:.1f}%", tl.cpu_load);
        }
    }

    if(cpu_temp)
    {
        Coffee::DProfContext _(
            "compo::PerformanceMonitor::start_restricted: CPU temp query");
        json::CaptureMetrics(
            "CPU temperature",
            MetricVariant::Value,
            cpu_temp->value(),
            timestamp);
        m_last_results["CPU temp"] = fmt::format("{:.1f}C", cpu_temp->value());
    }
    if(gpu_temp)
    {
        Coffee::DProfContext _(
            "compo::PerformanceMonitor::start_restricted: GPU temp query");
        json::CaptureMetrics(
            "GPU temperature",
            MetricVariant::Value,
            gpu_temp->value(),
            timestamp);
        m_last_results["GPU temp"] = fmt::format("{:.1f}C", gpu_temp->value());
    }

    if(mem)
    {
        Coffee::DProfContext _(
            "compo::PerformanceMonitor::start_restricted: mem query");
        json::CaptureMetrics(
            "Memory consumption",
            MetricVariant::Value,
            mem->resident(),
            timestamp);
        m_last_results["Memory"] = fmt::format("{}MB", mem->resident() / (1024 * 1024));
    }
    if(battery)
    {
        using PowerSource = interfaces::BatteryProvider::PowerSource;

        json::CaptureMetrics(
            "Battery level",
            MetricVariant::Value,
            battery->percentage(),
            timestamp);
        json::CaptureMetrics(
            "Power state",
            MetricVariant::Symbolic,
            battery->source() == PowerSource::Battery ? 1 : 0,
            timestamp);
        m_last_results["Battery"] = fmt::format("{}%", battery->percentage());
    }

    if(network)
    {
        json::CaptureMetrics(
            "Network RX", MetricVariant::Value, network->received(), timestamp);
        json::CaptureMetrics(
            "Network TX",
            MetricVariant::Value,
            network->transmitted(),
            timestamp);
        json::CaptureMetrics(
            "Network connections",
            MetricVariant::Value,
            network->connections(),
            timestamp);
        network->reset_counters();
    }

    /* Multiple GPUStatProviders can be active at once (e.g. a GL-extension
     * provider plus the sysfs one); index per-provider so their shared metrics
     * don't collide in the report. */
    {
        // Coffee::DProfContext _("GPU data");
        u32 gpu_idx = 0;
        for(auto* provider : gpustats)
        {
            if(auto resident = provider->mem_resident())
                json::CaptureMetrics(
                    "GPU memory",
                    MetricVariant::Value,
                    *resident,
                    timestamp,
                    gpu_idx,
                    "Used");
            if(auto total = provider->mem_total())
                json::CaptureMetrics(
                    "GPU memory",
                    MetricVariant::Value,
                    *total,
                    timestamp,
                    gpu_idx + 1,
                    "Total");
            if(auto usage = provider->usage())
                json::CaptureMetrics(
                    "GPU usage",
                    MetricVariant::Value,
                    *usage,
                    timestamp,
                    gpu_idx);
            for(auto const& [label, reading] : provider->stats_numeric())
                json::CaptureMetrics(
                    label,
                    MetricVariant::Value,
                    reading.value,
                    timestamp,
                    reading.index,
                    reading.index_label);
            gpu_idx += 2;
        }
    }

    if(sensors)
    {
        Coffee::DProfContext _(
            "compo::PerformanceMonitor::start_restricted: sensors query");
        for(auto const& [label, reading] : sensors->stats_numeric())
            json::CaptureMetrics(
                "HWMON",
                MetricVariant::Value,
                reading.value,
                timestamp,
                reading.index,
                label);
    }
}

void PerformanceMonitor::end_restricted(proxy_type& p, const time_point& time)
{
    using namespace platform::profiling;
    if(time > m_nextScreenshot)
    {
        capture_screenshot(p, "screenshot", time);
        json::CaptureMetrics(
            "VSYNC",
            MetricVariant::Marker,
            0,
            std::chrono::duration_cast<std::chrono::microseconds>(
                platform::profiling::PClock::now().time_since_epoch()));
        m_nextScreenshot = time + std::chrono::seconds(10);
    }
}

void PerformanceMonitor::capture_screenshot(
    proxy_type& p, std::string const& name, time_point const& time)
{
    using namespace platform::profiling;
    using namespace Coffee::resource_literals;
    using namespace platform::url::constructors;
    using semantic::RSCA;

    auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        compo::clock::now().time_since_epoch());

    /* Disable screenshots on Emscripten,
     * there's better ways to debug framebuffers there */
    if constexpr(enable_screenshots)
        do
        {
            using dump_t = interfaces::ScreenshotProvider::dump_t;
            using namespace Coffee;

            auto screenshot = p.service<ScreenshotProvider>();

            if(!screenshot)
                break;

            screenshot->set_worker(m_worker_queue);

            cDebug("Capturing screenshot...");

            /* JPG encoding + export to file and profiling */
            auto encode = [screenshot_quality =
                               m_screenshot_quality](dump_t* dump) {
                semantic::Bytes  encoded;
                stb::stb_error   ec;
                stb::image_const source = stb::image_const::From(
                    gsl::span(dump->data.data(), dump->data.size()),
                    dump->size,
                    4);

                if(!stb::SaveJPG(encoded, source, ec, screenshot_quality))
                {
                    cWarning("Failed to dump screenshot: {0}", ec.message());
                    return semantic::Bytes();
                }
                return encoded;
            };
            auto export_file = [name](semantic::Bytes const* data) {
                DProfContext _("PerfMonitor::Dumping screenshot to file");
                auto         screenshot_file =
                    Resource(MkUrl(name + ".jpg", RSCA::TempFile));
                screenshot_file.data_ro =
                    semantic::BytesConst::ofBytes(data->data, data->size);
                FileCommit(
                    screenshot_file,
                    RSCA::WriteOnly | RSCA::Discard | RSCA::NewFile);
            };

            auto export_profile = [timestamp](semantic::Bytes const* data) {
                DProfContext _("PerfMonitor::Export profile point");
                json::CaptureMetrics(
                    "Screenshots",
                    MetricVariant::Image,
                    b64::encode<byte_t>(data->view),
                    timestamp);
            };

            if(m_synchronous_screenshots)
            {
                dump_t dump = screenshot->capture_sync();
                if(dump.data.empty())
                    break;
                auto encoded = encode(&dump);
                if(!encoded.empty())
                {
                    export_file(&encoded);
                    export_profile(&encoded);
                }
                break;
            }

            auto pixels = screenshot->pixels();

            /* If we're still waiting for the previous one, don't proceed */
            if(!pixels.valid())
                break;

            auto encoder =
                rq::dependent_task<dump_t, semantic::Bytes>::CreateProcessor(
                    std::move(pixels), std::move(encode));
            auto encoder_future =
                std::shared_future(encoder->output.get_future());
            auto file_exporter =
                rq::dependent_task<semantic::Bytes, void>::CreateSink(
                    encoder_future, std::move(export_file));
            auto profile_exporter =
                rq::dependent_task<semantic::Bytes, void>::CreateSink(
                    encoder_future, std::move(export_profile));

            /* JPG encoding + file export is put off-thread */
            auto current = rq::runtime_queue::GetCurrentQueue().value();
            rq::runtime_queue::Queue(m_worker_queue, std::move(encoder))
                .assume_value();
            rq::runtime_queue::Queue(m_worker_queue, std::move(file_exporter))
                .assume_value();
            rq::runtime_queue::Queue(current, std::move(profile_exporter))
                .assume_value();
        } while(false);

    json::CaptureMetrics(
        "VSYNC",
        MetricVariant::Marker,
        0,
        std::chrono::duration_cast<std::chrono::microseconds>(
            platform::profiling::PClock::now().time_since_epoch()));
}

void PerformanceMonitor::load(
    AppLoadableService::entity_container& e, app_error&)
{
    m_nextScreenshot = m_prevFrame = e.relative_timestamp();
    if constexpr(enable_screenshots)
        m_worker_queue =
            rq::runtime_queue::CreateNewThreadQueue("Profiling worker")
                .value();
}

void PerformanceMonitor::unload(
    AppLoadableService::entity_container&, app_error&)
{
    /* Joined before exit, as its tasks write into profiler state */
    if(m_worker_queue)
        rq::runtime_queue::TerminateThread(m_worker_queue);
    m_worker_queue = nullptr;
}

} // namespace comp_app
