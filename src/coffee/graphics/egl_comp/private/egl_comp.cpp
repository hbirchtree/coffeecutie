#include <coffee/egl/egl_comp.h>

#include <algorithm>
#include <array>
#include <span>
#include <dlfcn.h>

#include <coffee/comp_app/gl_config.h>
#include <coffee/comp_app/subsystems.h>
#include <coffee/core/CProfiling>
#include <glw/texture_formats.h>
#include <peripherals/error/result.h>
#include <peripherals/stl/string_casting.h>

#include <coffee/core/debug/formatting.h>

#if defined(FEATURE_ENABLE_CEAGL)
#include <CEAGL/eagl.h>
#elif defined(EGL_USE_DYNAMIC)
#include <glad/egl.h>
#elif defined(EGL_USE_LINKED) || defined(EGL_USE_STATIC)
#include <EGL/egl.h>
#if __has_include(<EGL/eglext.h>)
#include <EGL/eglext.h>
#endif
#endif

#if defined(EGL_USE_ANGLE)
#include <EGL/eglext_angle.h>
#endif

#if !defined(EGL_VERSION_1_3)
#error EGL version 1.3 is required for OpenGL ES 2.0
#endif

namespace egl {

using Coffee::cDebug;
using Coffee::cWarning;
using Coffee::DProfContext;
using Coffee::Profiler;
using stl_types::str::fmt::hexify;

/* EGLNativeDisplayType is an int on some platforms, eg. ANGLE on Apple */
template<typename D = EGLNativeDisplayType>
inline void* native_display_ptr(D display)
{
    if constexpr(std::is_pointer_v<D>)
        return (void*)display;
    else
        return reinterpret_cast<void*>(static_cast<std::intptr_t>(display));
}

template<typename D = EGLNativeDisplayType>
inline D native_display(void* display)
{
    if constexpr(std::is_pointer_v<D>)
        return static_cast<D>(display);
    else
        return static_cast<D>(reinterpret_cast<std::intptr_t>(display));
}

namespace detail {

struct EGLData
{
    EGLDisplay display;
};

void EGLDataDeleter::operator()(EGLData* data)
{
    delete data;
}

#if defined(EGL_COMP_DOUBLE_GETPROC)
static void* gles2_dl{};
#endif

} // namespace detail

// For some reason, 32-bit ARM Android does not support the egl*Platform* APIs
// But it's happy to say it supports EGL 1.5
#if defined(COFFEE_ANDROID) && (defined(COFFEE_ARCH_ARM32) || ANDROID_API_LEVEL <= 25)
#define SUPPORTS_PLATFORM_DISPLAY_API 0
#else
#define SUPPORTS_PLATFORM_DISPLAY_API 1
#endif

static std::string egl_to_error()
{
    using namespace std::string_view_literals;

    auto error = eglGetError();
#define ERROR_MAP(code) \
    if(error == code)   \
        return #code;

    ERROR_MAP(EGL_SUCCESS)
    ERROR_MAP(EGL_BAD_ACCESS)
    ERROR_MAP(EGL_BAD_ALLOC)
    ERROR_MAP(EGL_BAD_ATTRIBUTE)
    ERROR_MAP(EGL_BAD_CONFIG)
    ERROR_MAP(EGL_BAD_CONTEXT)
    ERROR_MAP(EGL_BAD_CURRENT_SURFACE)
    ERROR_MAP(EGL_BAD_DISPLAY)
    ERROR_MAP(EGL_BAD_MATCH)
    ERROR_MAP(EGL_BAD_NATIVE_PIXMAP)
    ERROR_MAP(EGL_BAD_NATIVE_WINDOW)
    ERROR_MAP(EGL_BAD_PARAMETER)
    ERROR_MAP(EGL_BAD_SURFACE)
    ERROR_MAP(EGL_NOT_INITIALIZED)

#if defined(EGL_CONTEXT_LOST)
    ERROR_MAP(EGL_CONTEXT_LOST) // IMG_power_management
#endif

#undef ERROR_MAP

    return "0x" + hexify(error);
}

void DisplayHandle::load(entity_container& e, comp_app::app_error& ec)
{
    DProfContext _("EGL::DisplayHandle::load");
    auto&        config  = comp_app::AppLoader::config<comp_app::GLConfig>(e);
    auto&        appInfo = *e.service<comp_app::AppInfo>();

    m_data = stl_types::
        make_unique_with_destructor<detail::EGLData, detail::EGLDataDeleter>();

    Profiler::DeepPushContext("Query extensions");
    std::string_view extensions;
    auto             supportsExtension = [&extensions](std::string_view ext) {
        return extensions.find(ext) != std::string_view::npos;
    };
    // std::string_view does not like nullptrs
    // PowerVR SGX driver also does not return anything in this case
    if(auto exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS))
    {
        extensions = std::string_view(exts);
        cDebug("EGL extensions: {}", exts);
    }
    Profiler::DeepPopContext();

    Profiler::DeepPushContext("Get display");
#if defined(EGL_VERSION_1_5) && SUPPORTS_PLATFORM_DISPLAY_API
    auto& windowInfo = *e.service<comp_app::PtrNativeWindowInfo>();
    using ws_t = comp_app::interfaces::PtrNativeWindowInfo::window_system_t;
    if(windowInfo.window_system != ws_t::nullws)
    {
        std::vector<EGLAttrib> attributes;
        bool                   use_default_display = false;
        auto                   platform            = [&]() {
            switch(windowInfo.window_system)
            {
            case ws_t::android:
                if(!supportsExtension("EGL_KHR_platform_android"))
                    throw std::runtime_error(
                        "EGL_KHR_platform_android not supported");
                windowInfo.display = native_display_ptr(EGL_DEFAULT_DISPLAY);
                cDebug("Selecting ANDROID_KHR as EGL backend");
                return EGL_PLATFORM_ANDROID_KHR;
            case ws_t::wayland:
                if(!supportsExtension("EGL_KHR_platform_wayland"))
                    throw std::runtime_error(
                        "EGL_KHR_platform_wayland not supported");
                cDebug("Selecting WAYLAND_KHR as EGL backend");
                return EGL_PLATFORM_WAYLAND_KHR;
            case ws_t::x11:
                if(!supportsExtension("EGL_KHR_platform_x11"))
                    throw std::runtime_error(
                        "EGL_KHR_platform_x11 not supported");
                cDebug("Selecting X11_KHR as EGL backend");
                return EGL_PLATFORM_X11_KHR;
            case ws_t::surfaceless:
                if(!supportsExtension("EGL_MESA_platform_surfaceless"))
                {
                    cWarning(
                        "EGL_MESA_platform_surfaceless not supported, "
                                                     "falling back to default display");
                    use_default_display = true;
                    return EGL_NONE;
                }
                cDebug("Selecting SURFACELESS_MESA as EGL backend");
                windowInfo.display = native_display_ptr(EGL_DEFAULT_DISPLAY);
                return EGL_PLATFORM_SURFACELESS_MESA;
            default:
                throw std::out_of_range("no window system defined");
            }
        }();
        attributes.push_back(EGL_NONE);
        if(!use_default_display)
            m_data->display =
                eglGetPlatformDisplay(platform, windowInfo.display, nullptr);
        else
            m_data->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    } else
        m_data->display = eglGetDisplay(
            windowInfo.display ? native_display(windowInfo.display)
                               : EGL_DEFAULT_DISPLAY);

    if(m_data->display == EGL_NO_DISPLAY)
    {
        cWarning("Failed to get display on first try: {}", egl_to_error());
        cWarning("Falling back to eglGetDisplay(EGL_DEFAULT_DISPLAY)");
        m_data->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
#else
    /* The window's connection, if there is one */
    auto windowInfo = e.service<comp_app::PtrNativeWindowInfo>();
    m_data->display = eglGetDisplay(
        windowInfo && windowInfo->display ? native_display(windowInfo->display)
                                          : EGL_DEFAULT_DISPLAY);
#endif
    if(auto vendor = eglQueryString(EGL_NO_DISPLAY, EGL_VENDOR))
    {
        cDebug("EGL vendor: {}", std::string_view(vendor));
    }

    if(m_data->display == EGL_NO_DISPLAY)
    {
        ec = "eglGetDisplay:" + egl_to_error();
        ec = comp_app::AppError::NoDisplay;
        return;
    }
    Profiler::DeepPopContext();

    Profiler::DeepPushContext("Initialize display");
    if(eglInitialize(m_data->display, &m_major, &m_minor) == EGL_FALSE)
    {
        ec = comp_app::AppError::ContextNotAvailable;
        ec = "eglInitialize:" + egl_to_error();
        return;
    }
    Profiler::DeepPopContext();

    appInfo.add("egl:vendor", eglQueryString(m_data->display, EGL_VENDOR));
    appInfo.add("egl:version", eglQueryString(m_data->display, EGL_VERSION));

    cDebug("EGL vendor: {}", eglQueryString(m_data->display, EGL_VENDOR));

    if(auto extensions = eglQueryString(m_data->display, EGL_EXTENSIONS))
    {
        appInfo.add("egl:extensions", extensions);
    }
    if(auto apis = eglQueryString(m_data->display, EGL_CLIENT_APIS))
    {
        appInfo.add("egl:apis", apis);
    }

#if defined(EGL_VERSION_1_2)
#if !defined(COFFEE_APPLE)
    if(config.profile & comp_app::GLConfig::Core)
    {
#if defined(EGL_VERSION_1_4)
        if(eglBindAPI(EGL_OPENGL_API) == EGL_FALSE)
        {
            Profiler::DeepProfile("Failed to bind OpenGL");
            ec = "failed to bind EGL API OpenGL";
            ec = comp_app::AppError::ContextFailedBind;
            return;
        }
#else
        Throw(undefined_behavior("OpenGL is not supported on this target"));
#endif
    } else if(config.profile & comp_app::GLConfig::Embedded)
    {
        if(eglBindAPI(EGL_OPENGL_ES_API) == EGL_FALSE)
        {
            Profiler::DeepProfile("Failed to bind OpenGL ES");
            ec = "failed to bind EGL API OpenGLES";
            ec = comp_app::AppError::ContextFailedBind;
            return;
        }
    }
#endif
#else
    static_assert(false, "unsupported EGL");
#endif

    /* Set up dynamic loader function for the binding */
    {
        auto& config = e.service<comp_app::AppLoader>()
                           ->config<comp_app::GraphicsBindingConfig>();
        void* (*loader)(const char*) = [](const char* name) {
            return reinterpret_cast<void*>(eglGetProcAddress(name));
        };
        config.loader = loader;
#if defined(EGL_COMP_DOUBLE_GETPROC)
        config.loader = [](const char* name) -> void* {
            if(!detail::gles2_dl)
                detail::gles2_dl = dlopen("libGLESv2.so", RTLD_NOW);
            if(!detail::gles2_dl)
                Throw(implementation_error("failed to open libGLESv2.so.2"));
            if(auto core_sym = dlsym(detail::gles2_dl, name))
                return core_sym;
            if(auto egl_sym = reinterpret_cast<void*>(eglGetProcAddress(name)))
                return egl_sym;
            fprintf(stderr, "Symbol %s not found\n", name);
            return nullptr;
        };
#endif
    }
}

void DisplayHandle::unload(entity_container& /*e*/, comp_app::app_error& /*ec*/)
{
    DProfContext _("EGL::DisplayHandle::unload");
    eglTerminate(m_data->display);
}

detail::EGLData& DisplayHandle::context()
{
    return *m_data;
}

static stl_types::result<EGLConfig, std::string> eglTryConfig(
    EGLDisplay                                         display,
    comp_app::GLConfig const&                          config,
    gl::tex::texture_format_t::bit_layout_t const&     color,
    gl::tex::texture_format_t::bit_layout_t const&     depth,
    [[maybe_unused]] std::set<std::string_view> const& extensions,
    bool                                               surfaceless,
    unsigned long                                      visual = 0)
{
    using Profile = comp_app::GLConfig::Profile;
    using namespace typing::pixels;

    auto render_type =
#if defined(EGL_VERSION_1_4)
        (config.profile & Profile::Core) ? EGL_OPENGL_BIT :
#endif
#if defined(EGL_VERSION_1_5) && defined(EGL_OPENGL_ES3_BIT)
//        config.version.major == 3 ? EGL_OPENGL_ES3_BIT
//                                  :
#endif
                                         EGL_OPENGL_ES2_BIT;

    // clang-format off
    std::vector<std::pair<EGLint, EGLint>> surfaceConfig = {
#if defined(EGL_USE_CEAGL)
        /* CEAGL only does window surfaces */
        {EGL_SURFACE_TYPE, EGL_WINDOW_BIT},
#else
        {EGL_SURFACE_TYPE, surfaceless ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT},
#endif

        {EGL_COLOR_BUFFER_TYPE, EGL_RGB_BUFFER},
        {EGL_RENDERABLE_TYPE, render_type},
        // {EGL_CONFORMANT, render_type},

        {EGL_DEPTH_SIZE, depth.depth},

        {EGL_STENCIL_SIZE, depth.stencil},

        {EGL_RED_SIZE, color.r},
        {EGL_GREEN_SIZE, color.g},
        {EGL_BLUE_SIZE, color.b},
        {EGL_ALPHA_SIZE, color.a},
    };
    // clang-format on


#if defined(EGL_VERSION_1_5) && defined(EGL_EXT_pixel_format_float)
    if(gl::tex::format_of(config.framebufferFmt).raw_format->floating_point &&
       extensions.contains("EGL_EXT_pixel_format_float"))
    {
        surfaceConfig.push_back(
            {EGL_COLOR_COMPONENT_TYPE_EXT, EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT});
    }
#endif
    surfaceConfig.push_back({EGL_NONE, EGL_NONE});

    auto* configPtr = reinterpret_cast<EGLint const*>(surfaceConfig.data());

    EGLConfig outConfig;
    EGLint    numConfig = 0;
    eglChooseConfig(display, configPtr, &outConfig, 1, &numConfig);

    auto find_attrib = [&](EGLint key) {
        return std::find_if(
            surfaceConfig.begin(), surfaceConfig.end(), [key](auto const& kv) {
                return kv.first == key;
            });
    };

    while(numConfig == 0)
    {
        /* If we fail to find a config, try trimming down the color buffer
         * preferences, but make sure we have a depth buffer */
        find_attrib(EGL_RED_SIZE)->first = EGL_NONE;

        eglChooseConfig(display, configPtr, &outConfig, 1, &numConfig);

        if(numConfig > 0)
            break;

        /* Trim down depth buffer if possible, if 32-bit was selected, try
         * 24-bit, if 24-bit was selected, try 16-bit. */
        find_attrib(EGL_DEPTH_SIZE)->second = depth.depth == 32 ? 24 : 16;
        eglChooseConfig(display, configPtr, &outConfig, 1, &numConfig);
        break;
    }

    if(numConfig == 0)
    {
        return stl_types::failure(
            "eglChooseConfig:no config selected:" + egl_to_error());
    }

    /* EGL_WINDOW_BIT only promises windows of the config's own visual, and
     * the deepest configs come first */
    if(visual)
    {
        std::array<EGLConfig, 64> candidates{};
        eglChooseConfig(
            display, configPtr, candidates.data(), candidates.size(), &numConfig);
        for(auto const& candidate : std::span(candidates).first(numConfig))
        {
            EGLint id{};
            eglGetConfigAttrib(display, candidate, EGL_NATIVE_VISUAL_ID, &id);
            if(static_cast<unsigned long>(id) == visual)
            {
                outConfig = candidate;
                break;
            }
        }
    }

    return stl_types::success(outConfig);
}

using attrib_list = std::vector<std::pair<EGLint, EGLint>>;

static attrib_list create_context_attribs(
    [[maybe_unused]] comp_app::GLConfig&               config,
    [[maybe_unused]] DisplayHandle const&              handle,
    [[maybe_unused]] std::set<std::string_view> const& extensions)
{
    std::vector<std::pair<EGLint, EGLint>> attribs = {};

#if defined(EGL_VERSION_1_5)
    if(handle.m_major > 1 || (handle.m_major == 1 && handle.m_minor >= 5))
    {
        attribs.push_back({EGL_CONTEXT_MAJOR_VERSION, config.version.major});
        attribs.push_back({EGL_CONTEXT_MINOR_VERSION, config.version.minor});

        if(config.profile & comp_app::GLConfig::Core)
            attribs.push_back(
                {EGL_CONTEXT_OPENGL_PROFILE_MASK,
                 EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT});

        attribs.push_back(
            {EGL_CONTEXT_OPENGL_DEBUG,
             (config.profile & comp_app::GLConfig::Debug) ? EGL_TRUE
                                                          : EGL_FALSE});
    } else
#endif
    {
        /* Set client version to 3 on iOS to indicate we want GL ES 3.0
         * On Android we still set it to 2 if we want to use GL ES 3.x+
         */
        attribs.push_back(
            {EGL_CONTEXT_CLIENT_VERSION,
             compile_info::platform::is_ios ? 3 : 2});
        config.version.major = attribs.back().second;
        config.version.minor = 0;
    }
#if defined(EGL_IMG_context_priority)
    if(extensions.contains("EGL_IMG_context_priority"))
    {
        //        attribs.push_back(
        //            {EGL_CONTEXT_PRIORITY_LEVEL_IMG,
        //            EGL_CONTEXT_PRIORITY_HIGH_IMG});
    }
#endif

    attribs.push_back({EGL_NONE, EGL_NONE});

    return attribs;
}

inline auto layout_of(comp_app::pix_fmt fmt)
{
    return gl::tex::format_of(fmt).raw_format->bit_layout;
}

void GraphicsContext::load(entity_container& e, comp_app::app_error& ec)
{
    using namespace typing::pixels;

    auto&          config  = comp_app::AppLoader::config<comp_app::GLConfig>(e);
    DisplayHandle& handle  = *e.service<DisplayHandle>();
    auto           color   = layout_of(config.framebufferFmt);
    auto           depth   = layout_of(config.depthFmt);
    auto           display = handle.context().display;

    std::set<std::string_view> extensions;
    if(auto display_extensions = eglQueryString(display, EGL_EXTENSIONS))
    {
        using spliterator = stl_types::str::split::spliterator<char>;

        spliterator extension_list(display_extensions, ' ');
        while(extension_list != spliterator())
        {
            auto ext_name = *extension_list;
            if(!ext_name.empty())
                extensions.insert(ext_name);
            ++extension_list;
        }
#if defined(EGL_VERSION_1_5)
        if(handle.m_major > 1 || (handle.m_major == 1 && handle.m_minor >= 5))
        {
            auto client_extensions =
                eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
            extension_list = spliterator(client_extensions, ' ');
            while(extension_list != spliterator())
            {
                auto ext_name = *extension_list;
                if(!ext_name.empty())
                    extensions.insert(ext_name);
                ++extension_list;
            }
        }
#endif
    }

    if(extensions.contains("EGL_KHR_gl_colorspace"))
    {
        handle.ext.colorspaces.linear = true;
        handle.ext.colorspaces.srgb   = true;
    }
    handle.ext.surface_SMPTE2086_metadata =
        extensions.contains("EGL_EXT_surface_SMPTE2086_metadata");
    handle.ext.colorspaces.bt2020_hlg =
        extensions.contains("EGL_EXT_gl_colorspace_bt2020_hlg");
    handle.ext.colorspaces.bt2020_linear =
        extensions.contains("EGL_EXT_gl_colorspace_bt2020_linear");
    handle.ext.colorspaces.bt2020_pq =
        extensions.contains("EGL_EXT_gl_colorspace_bt2020_pq");
    handle.ext.colorspaces.display_p3 =
        extensions.contains("EGL_EXT_gl_colorspace_display_p3");
    handle.ext.colorspaces.display_p3_linear =
        extensions.contains("EGL_EXT_gl_colorspace_display_p3_linear");
    handle.ext.colorspaces.display_p3_passthrough =
        extensions.contains("EGL_EXT_gl_colorspace_display_p3_passthrough");
    handle.ext.colorspaces.scrgb = extensions.contains("EGL_EXT_gl_colorspace_scrgb");


#if defined(EGL_VERSION_1_5) && defined(EGL_EXT_pixel_format_float)
    if(gl::tex::format_of(config.framebufferFmt).raw_format->floating_point)
    {
        if(extensions.contains("EGL_EXT_pixel_format_float"))
        {
            // Leave the color struct as is
        } else
        {
            /* Unsupported */
            config.framebufferFmt = pix_fmt::RGB565;
            color                 = layout_of(config.framebufferFmt);
        }
    }
#endif
    using ws_t = comp_app::interfaces::PtrNativeWindowInfo::window_system_t;
    auto window_info = e.service<comp_app::PtrNativeWindowInfo>();
    bool surfaceless = window_info->window_system == ws_t::surfaceless;

    /* HDR as scRGB: half floats, encoded as sRGB is, past 1.0 for highlights */
    if(config.hdr && !surfaceless)
    {
        bool const has_float = extensions.contains("EGL_EXT_pixel_format_float");
        auto const sdr_fmt   = config.framebufferFmt;
        config.framebufferFmt = pix_fmt::RGBA16F;
        /* eglTryConfig's retries drop the colour attributes: check what it chose */
        auto const is_fp16 = [&](EGLConfig chosen) {
            EGLint red{}, type{};
            eglGetConfigAttrib(display, chosen, EGL_RED_SIZE, &red);
#if defined(EGL_COLOR_COMPONENT_TYPE_EXT)
            eglGetConfigAttrib(display, chosen, EGL_COLOR_COMPONENT_TYPE_EXT, &type);
            return red == 16 && type == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT;
#else
            return false;
#endif
        };
        auto fp16 = handle.ext.colorspaces.scrgb && has_float
                        ? eglTryConfig(display, config, layout_of(pix_fmt::RGBA16F), depth, extensions, false)
                        : stl_types::failure(std::string("unsupported"));
        if(fp16.has_error() || !is_fp16(fp16.value()))
        {
            cDebug("HDR: no RGBA16F scRGB config (scRGB: {}, float formats: {})", handle.ext.colorspaces.scrgb, has_float);
#if defined(EGL_COLOR_COMPONENT_TYPE_EXT)
            std::array<EGLint, 3> float_only{{EGL_COLOR_COMPONENT_TYPE_EXT, EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT, EGL_NONE}};
            std::array<EGLConfig, 32> found{};
            EGLint count{};
            eglChooseConfig(display, float_only.data(), found.data(), found.size(), &count);
            for(auto const& candidate : std::span(found.data(), static_cast<size_t>(count)))
            {
                EGLint red{}, alpha{}, depth_bits{}, stencil{}, surfaces{}, renderable{};
                eglGetConfigAttrib(display, candidate, EGL_RED_SIZE, &red);
                eglGetConfigAttrib(display, candidate, EGL_ALPHA_SIZE, &alpha);
                eglGetConfigAttrib(display, candidate, EGL_DEPTH_SIZE, &depth_bits);
                eglGetConfigAttrib(display, candidate, EGL_STENCIL_SIZE, &stencil);
                eglGetConfigAttrib(display, candidate, EGL_SURFACE_TYPE, &surfaces);
                eglGetConfigAttrib(display, candidate, EGL_RENDERABLE_TYPE, &renderable);
                cDebug(
                    "HDR: float config R{} A{} D{} S{} surfaces={:#x} renderable={:#x}",
                    red, alpha, depth_bits, stencil, surfaces, renderable);
            }
#endif
            config.framebufferFmt = sdr_fmt;
            config.hdr            = false;
        } else
            color = layout_of(config.framebufferFmt);
    }

    if(auto res =
           eglTryConfig(display, config, color, depth, extensions, surfaceless, window_info->visual);
       res.has_error())
    {
        std::vector<EGLConfig> configs(100);
        EGLint                 num_configs = 0;
#if !defined(EGL_USE_CEAGL)
        /* CEAGL cannot enumerate configs */
        eglGetConfigs(display, configs.data(), configs.size(), &num_configs);
#endif
        configs.resize(num_configs);
        cWarning("No config selected, enumerating:");
        for(auto const& config : configs)
        {
            struct config_t
            {
                EGLint red{}, green{}, blue{}, alpha{};
                EGLint depth{}, stencil{};
                EGLint renderable_type{}, color_buffer_type{};
            } config_values;

            eglGetConfigAttrib(
                display, config, EGL_RED_SIZE, &config_values.red);
            eglGetConfigAttrib(
                display, config, EGL_GREEN_SIZE, &config_values.green);
            eglGetConfigAttrib(
                display, config, EGL_BLUE_SIZE, &config_values.blue);
            eglGetConfigAttrib(
                display, config, EGL_ALPHA_SIZE, &config_values.alpha);
            eglGetConfigAttrib(
                display, config, EGL_DEPTH_SIZE, &config_values.depth);
            eglGetConfigAttrib(
                display, config, EGL_STENCIL_SIZE, &config_values.stencil);
            eglGetConfigAttrib(
                display,
                config,
                EGL_RENDERABLE_TYPE,
                &config_values.renderable_type);
            eglGetConfigAttrib(
                display,
                config,
                EGL_COLOR_BUFFER_TYPE,
                &config_values.color_buffer_type);

            cWarning(
                " - {} : R{}G{}B{}A{} D{}S{} renderable={} color_buffer={}",
                config,
                config_values.red,
                config_values.green,
                config_values.blue,
                config_values.alpha,
                config_values.depth,
                config_values.stencil,
                reinterpret_cast<void*>(config_values.renderable_type),
                reinterpret_cast<void*>(config_values.color_buffer_type));
        }
        ec = res.error();
        ec = comp_app::AppError::FramebufferMismatch;
        return;
    } else
        m_config = res.value();

    auto attribs   = create_context_attribs(config, handle, extensions);
    auto configPtr = reinterpret_cast<EGLint const*>(attribs.data());

    m_context = eglCreateContext(display, m_config, EGL_NO_CONTEXT, configPtr);
    while(!m_context)
    {
        /* Try to downgrade the GL version */
        bool can_downgrade = true;
        if(config.profile & comp_app::GLConfig::Core)
        {
            if(config.version.major == 4 && config.version.minor == 0)
            {
                config.version.major = 3;
                config.version.minor = 3;
            } else if(
                (config.version.major == 4 || config.version.major == 3) &&
                config.version.minor >= 1)
                config.version.minor--;
            else
                can_downgrade = false;
        } else
        {
            if(config.version.major == 3 && config.version.minor == 0)
            {
                config.version.major = 2;
            } else if(config.version.major == 3 && config.version.minor >= 1)
                config.version.minor--;
            else
                can_downgrade = false;
        }
        if(!can_downgrade)
            break;
        attribs   = create_context_attribs(config, handle, extensions);
        configPtr = reinterpret_cast<EGLint const*>(attribs.data());
        m_context =
            eglCreateContext(display, m_config, EGL_NO_CONTEXT, configPtr);
    }

    if(!m_context)
    {
        ec = "eglCreateContext:" + egl_to_error();
        ec = comp_app::AppError::NoContext;
        return;
    }

    m_container = &e;
}

void GraphicsContext::unload(entity_container& c, comp_app::app_error&)
{
    eglDestroyContext(c.service<DisplayHandle>()->context().display, m_context);
}

void GraphicsFramebuffer::swapBuffers(comp_app::app_error& ec)
{
    if constexpr(compile_info::debug_mode)
        Coffee::Profiler::PushContext("egl::GraphicsFramebuffer::swapBuffers");

    using ws_t = comp_app::interfaces::PtrNativeWindowInfo::window_system_t;
    if(m_container->service<comp_app::PtrNativeWindowInfo>()->window_system ==
       ws_t::surfaceless)
    {
#if !defined(COFFEE_IOS)
        /* iOS never has a surfaceless window */
        glFinish();
#endif
    } else
    {
        auto display = m_container->service<DisplayHandle>()->context().display;
        if(!eglSwapBuffers(display, m_surface))
        {
            ec = "eglSwapBuffers:" + egl_to_error();
            ec = comp_app::AppError::SwapBuffersFailed;
        }
    }

    if constexpr(compile_info::debug_mode)
        Coffee::Profiler::PopContext();
}

void GraphicsFramebuffer::end_frame(ContainerProxy&, const time_point&)
{
    defaultSwap();
}

void GraphicsFramebuffer::load(entity_container& e, comp_app::app_error& ec)
{
    using comp_app::pix_fmt;

    m_container = &e;

    auto  display  = e.service<DisplayHandle>()->context().display;
    auto  ptr_info = e.service<comp_app::PtrNativeWindowInfo>();
    auto  context  = e.service<egl::GraphicsContext>();
    auto& config   = comp_app::AppLoader::config<comp_app::GLConfig>(e);
#if defined(EGL_VERSION_1_5)
    std::vector<std::pair<EGLAttrib, EGLAttrib>> attribs;
    DisplayHandle& handle = *e.service<DisplayHandle>();

    const bool srgb_requested = config.framebufferFmt == pix_fmt::SRGB8A8 ||
                                config.framebufferFmt == pix_fmt::SRGB8;
    const bool egl_15_supported =
        handle.m_major > 1 || (handle.m_major == 1 && handle.m_minor >= 5);
#if !defined(EGL_GL_COLORSPACE_SCRGB_EXT)
#define EGL_GL_COLORSPACE_SCRGB_EXT 0x3351
#endif
    const bool scrgb = config.hdr && egl_15_supported && handle.ext.colorspaces.scrgb &&
                       config.framebufferFmt == pix_fmt::RGBA16F;
    config.hdr_active = false;

    if(scrgb)
        attribs.push_back({EGL_GL_COLORSPACE, EGL_GL_COLORSPACE_SCRGB_EXT});
    else if(srgb_requested && egl_15_supported)
    {
        EGLAttrib colorspace{EGL_GL_COLORSPACE_LINEAR};
        if(false)
            colorspace = EGL_NONE;
        // else if(handle.ext.colorspaces.bt2020_linear)
        //     colorspace = EGL_GL_COLORSPACE_BT2020_LINEAR_EXT;
        // else if(handle.ext.colorspaces.display_p3)
        //     colorspace = EGL_GL_COLORSPACE_DISPLAY_P3_EXT;
        // else if(handle.ext.colorspaces.display_p3_linear)
        //     colorspace = EGL_GL_COLORSPACE_DISPLAY_P3_LINEAR_EXT;
#if defined(EGL_GL_COLORSPACE_BT2020_PQ_EXT)
        // else if(handle.ext.colorspaces.bt2020_pq)
        //     colorspace = EGL_GL_COLORSPACE_BT2020_PQ_EXT;
#endif // defined(EGL_GL_COLORSPACE_BT2020_PQ_EXT)
#if defined(EGL_GL_COLORSPACE_BT2020_HLG_EXT)
        else if(handle.ext.colorspaces.bt2020_hlg)
            colorspace = EGL_GL_COLORSPACE_BT2020_HLG_EXT;
#endif // defined(EGL_GL_COLORSPACE_BT2020_HLG_EXT)

        attribs.push_back({EGL_GL_COLORSPACE, colorspace});
    }

    attribs.push_back({EGL_NONE, EGL_NONE});
#endif // defined(EGL_VERSION_1_5)

    m_surface = {};

    using ws_t = comp_app::interfaces::PtrNativeWindowInfo::window_system_t;
    if(ptr_info->window_system == ws_t::surfaceless)
    {
#if !defined(EGL_USE_CEAGL)
        auto const& windowConfig =
            comp_app::AppLoader::config<comp_app::WindowConfig>(e);
        std::array<EGLint, 5> pbufattrs = {{
            EGL_WIDTH,
            windowConfig.size.w,
            EGL_HEIGHT,
            windowConfig.size.h,
            EGL_NONE,
        }};
        m_surface                       = eglCreatePbufferSurface(
            display,
            e.service<egl::GraphicsContext>()->m_config,
            pbufattrs.data());
#endif
    } else
    {
#if defined(EGL_VERSION_1_5) && SUPPORTS_PLATFORM_DISPLAY_API
        if(egl_15_supported)
        {
            m_surface = eglCreatePlatformWindowSurface(
                display,
                context->m_config,
                ptr_info->window,
                C_RCAST<EGLAttrib*>(attribs.data()));
            config.hdr_active = scrgb && m_surface != EGL_NO_SURFACE;
            if(scrgb && config.hdr_active)
            {
                EGLint red{}, type{}, space{};
                eglGetConfigAttrib(display, context->m_config, EGL_RED_SIZE, &red);
#if defined(EGL_COLOR_COMPONENT_TYPE_EXT)
                eglGetConfigAttrib(display, context->m_config, EGL_COLOR_COMPONENT_TYPE_EXT, &type);
#endif
                eglQuerySurface(display, m_surface, EGL_GL_COLORSPACE, &space);
                cDebug(
                    "HDR: scRGB surface made: {}-bit {} channels, colour space {:#x}",
                    red,
                    type == 0x333B /* EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT */ ? "float" : "fixed",
                    space);
            } else if(scrgb)
                cDebug("HDR: scRGB surface refused, falling back");
        } else
#endif // defined(EGL_VERSION_1_5)
            m_surface = eglCreateWindowSurface(
                display,
                context->m_config,
                C_RCAST<EGLNativeWindowType>(ptr_info->window),
                nullptr);

        if(m_surface == EGL_NO_SURFACE)
        {
            cWarning(
                "Failed to create surface on first try: {}", egl_to_error());
            m_surface = eglCreateWindowSurface(
                display,
                context->m_config,
                C_RCAST<EGLNativeWindowType>(ptr_info->window),
                nullptr);
            cWarning("Falling back to default window configuration");
        }
    } // end non-surfaceless block

    if(m_surface == EGL_NO_SURFACE)
    {
        ec = "eglCreateWindowSurface:" + egl_to_error();
        ec = comp_app::AppError::FramebufferMismatch;
        return;
    }

    if(!eglMakeCurrent(display, m_surface, m_surface, context->m_context))
    {
        ec = "eglMakeCurrent:" + egl_to_error();
        ec = comp_app::AppError::ContextNotAvailable;
        return;
    }

    EGLint swap_min{}, swap_max{};
    eglGetConfigAttrib(
        display, context->m_config, EGL_MIN_SWAP_INTERVAL, &swap_min);
    eglGetConfigAttrib(
        display, context->m_config, EGL_MAX_SWAP_INTERVAL, &swap_max);
    if(config.swapInterval >= swap_min && config.swapInterval <= swap_max)
    {
        cDebug("egl_comp: Setting swap interval {}", config.swapInterval);
        eglSwapInterval(display, config.swapInterval);
    } else
        cWarning(
            "egl_comp: Cannot set swap interval {}, min={} max={}",
            config.swapInterval,
            swap_min,
            swap_max);

#if defined(EGL_ANDROID_get_frame_timestamps)
//    auto& feature_flags = e.service<GraphicsContext>()->feature_flags;

//    android_egl::GetCompositorTimingSupported
//        = reinterpret_cast<PFNEGLGETCOMPOSITORTIMINGSUPPORTEDANDROIDPROC>(
//            eglGetProcAddress("eglGetCompositorTimingSupportedANDROID"));
//    android_egl::GetCompositorTiming
//        = reinterpret_cast<PFNEGLGETCOMPOSITORTIMINGANDROIDPROC>(
//            eglGetProcAddress("eglGetCompositorTimingANDROID"));

//    if(android_egl::GetCompositorTimingSupported)
//    {
//        feature_flags.android_composite_deadline
//            = android_egl::GetCompositorTimingSupported(
//                display, m_surface, EGL_COMPOSITE_DEADLINE_ANDROID);
//        feature_flags.android_present_latency
//            = android_egl::GetCompositorTimingSupported(
//                display, m_surface, EGL_COMPOSITE_TO_PRESENT_LATENCY_ANDROID);
//    }
#endif
}

void GraphicsFramebuffer::unload(entity_container& e, comp_app::app_error& ec)
{
    auto display = e.service<DisplayHandle>()->context().display;

    if(!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
    {
        ec = "eglMakeCurrent:" + egl_to_error();
        ec = comp_app::AppError::FramebufferTeardownFail;
        return;
    }

    if(!eglDestroySurface(display, m_surface))
    {
        ec = "eglDestroySurface:" + egl_to_error();
        ec = comp_app::AppError::FramebufferTeardownFail;
    }
}

libc_types::f32 GraphicsFramebuffer::hdr_headroom() const
{
    auto const& config = comp_app::AppLoader::config<comp_app::GLConfig>(*m_container);
    if(!config.hdr_active)
        return 1.f;
    return config.hdr_granted ? config.hdr_granted() : config.hdr_headroom;
}

comp_app::size_2d_t GraphicsFramebuffer::size() const
{
    comp_app::size_2d_t out;
    auto display = m_container->service<DisplayHandle>()->context().display;
    eglQuerySurface(display, m_surface, EGL_WIDTH, &out.w);
    eglQuerySurface(display, m_surface, EGL_HEIGHT, &out.h);
    return out;
}

void GraphicsSwapControl::load(entity_container& p, comp_app::app_error&)
{
    m_container = &p;
}

libc_types::i32 GraphicsSwapControl::swapInterval() const
{
    return 0;
}

void GraphicsSwapControl::setSwapInterval(libc_types::i32 interval)
{
    auto display = m_container->service<DisplayHandle>()->context().display;

    if(!eglSwapInterval(display, interval))
    {
        comp_app::app_error ec;
        ec = "eglSwapInterval:" + egl_to_error();
        ec = comp_app::AppError::InvalidSwapInterval;
    }
}

void Windowing::load(entity_container& e, comp_app::app_error&)
{
    m_container = &e;
}

comp_app::size_2d_t Windowing::size() const
{
    return m_container->service<GraphicsFramebuffer>()->size();
}

comp_app::window_flags_t Windowing::state() const
{
    using W = comp_app::window_flags_t;
    return W::maximized | W::fullscreen | W::focused | W::undecorated;
}

void Windowing::setState(comp_app::window_flags_t)
{
}

void SurfacelessWindowing::load(entity_container& e, comp_app::app_error&)
{
    using ws_t = comp_app::interfaces::PtrNativeWindowInfo::window_system_t;
    e.service<comp_app::PtrNativeWindowInfo>()->window_system =
        ws_t::surfaceless;
    m_container = &e;
}

comp_app::size_2d_t SurfacelessWindowing::size() const
{
    return m_container->service<GraphicsFramebuffer>()->size();
}

comp_app::window_flags_t SurfacelessWindowing::state() const
{
    using W = comp_app::window_flags_t;
    return W::maximized | W::fullscreen | W::focused | W::undecorated;
}

void SurfacelessWindowing::setState(comp_app::window_flags_t)
{
}

} // namespace egl
