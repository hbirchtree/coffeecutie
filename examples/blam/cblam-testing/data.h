#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <string>

#include <blam/volta/blam_mod2.h>
#include <blam/volta/blam_stl.h>
#include <blam/volta/blam_tag_classes.h>
#include <blam/volta/blam_tag_ref.h>
#include <coffee/comp_app/file_mapper.h>
#include <coffee/comp_app/services.h>
#include <coffee/core/debug/formatting.h>
#include <coffee/core/input/standard_input_handlers.h>
#include <peripherals/identify/compiler/unreachable.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/typing/vectors/camera.h>
#include <peripherals/typing/vectors/glm_vector_types.h>
#include <peripherals/typing/vectors/vector_types.h>
#include <platforms/environment.h>

#include "render/materials.h"
#include "game_events.h"
#include "graphics_api.h"

using namespace Coffee::StandardInput;

using libc_types::f32;
using libc_types::i32;
using libc_types::u32;
using libc_types::u64;
using semantic::Span;
struct BSPItem;
using typing::vector_types::Matf4;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

/* The only genuinely fixed reservation in the debug-line buffers: three
 * 2-vertex axis lines, drawn once at load (resource_creation.cpp) and
 * never resized. Everything else — physics body boxes, occluder eye
 * markers, map-load geometry — is allocated dynamically at runtime
 * (DebugMarkers::acquire_strip / create_marker / create_loop), bounded
 * only by the buffers' real capacity instead of hand-picked offsets. */
constexpr u32 debug_axes_verts  = 6;
constexpr u32 debug_axes_colors = 3;

template<typename Version>
struct BlamData
{
    using type = BlamData<Version>;
};

namespace const_config {
const bool supports_splitscreen = !compile_info::platform::is_emscripten;
}

struct BlamResources : compo::SubsystemBase
{
    using type = BlamResources;

    rq::runtime_queue* background_worker{nullptr};

    std::shared_ptr<gfx::buffer_t>       bsp_buf;
    std::shared_ptr<gfx::buffer_t>       bsp_index;
    std::shared_ptr<gfx::buffer_t>       bsp_light_buf;
    std::shared_ptr<gfx::vertex_array_t> bsp_attr;
    /* GL ES 2: the BSP's indices kept on the CPU, so the visible chunks of a
     * material go out as one index list from client memory instead of a
     * draw each */
    std::vector<libc_types::u16>         bsp_indices;
    std::shared_ptr<gfx::vertex_array_t> bsp_merged_attr;

    /* Modern uber shaders, so powerful it needs to be split */
    std::shared_ptr<gfx::program_t> bsp_pipeline_base;
    std::shared_ptr<gfx::program_t> bsp_pipeline_chicago;
    std::shared_ptr<gfx::program_t> bsp_pipeline_sotr;
    std::shared_ptr<gfx::program_t> model_pipeline_base;
    std::shared_ptr<gfx::program_t> model_pipeline_chicago;
    std::shared_ptr<gfx::program_t> model_pipeline_sotr;
    std::shared_ptr<gfx::program_t> model_pipeline_soso; /*!< Only with the full uber shaders */
    std::shared_ptr<gfx::program_t> model_pipeline_tess; /*!< soso, tessellated; only where the GPU can */

    std::shared_ptr<gfx::program_t> camo;
    /* Depth-only object casters; only with the full uber shaders */
    std::shared_ptr<gfx::program_t> shadow_pipeline;
    /* Depth-only BSP, hiding receivers from the sun */
    std::shared_ptr<gfx::program_t> shadow_occluder_pipeline;

    /* ES2 shaders */
    std::shared_ptr<gfx::program_t> bsp_pipeline;
    std::shared_ptr<gfx::program_t> model_pipeline;
    std::shared_ptr<gfx::program_t> chicago_pipeline; /* ES2 schi/scex combiner */
    std::shared_ptr<gfx::program_t> water_pipeline; /* ES2 swat water */

    std::shared_ptr<gfx::program_t> wireframe_pipeline;

    std::shared_ptr<gfx::buffer_t>       model_buf;
    std::shared_ptr<gfx::buffer_t>       model_index;
    std::shared_ptr<gfx::buffer_t>       model_weld; /*!< model_weld::vertex_t; only where the GPU tessellates */
    std::shared_ptr<gfx::vertex_array_t> model_attr;

    std::shared_ptr<gfx::buffer_t>       debug_lines;
    std::shared_ptr<gfx::buffer_t>       debug_line_colors;
    std::shared_ptr<gfx::vertex_array_t> debug_attr;
    std::shared_ptr<gfx::program_t>      debug_lines_pipeline;

    std::shared_ptr<gfx::revolving_buffer_t> model_matrix_store;
    std::shared_ptr<gfx::revolving_buffer_t> material_store;
    std::shared_ptr<gfx::revolving_buffer_t> transparent_store;
    std::shared_ptr<gfx::buffer_t>           world_store;
    /* What world_store holds; it is rewritten whole each frame */
    materials::world_data world{};
    std::shared_ptr<gfx::revolving_buffer_t>
        bone_matrix_buf; /* per-frame bone transforms, separate from static
                            vertex data */

    typing::vector_types::Veci2          offscreen_size{1920, 1080};
    std::shared_ptr<gfx::rendertarget_t> offscreen;
    std::shared_ptr<gfx::texture_2d_t>   color;
    std::shared_ptr<gfx::texture_2d_t>   depth;
    /* Colour attachment 1: the opaque surfaces' world normals (octahedral,
     * rg), the share the fog leaves of them (b), alpha 1 where written */
    std::shared_ptr<gfx::texture_2d_t>   normal;

    struct shader_status_t
    {
        u32 ready{0};
        u32 total{0};
    };

    stl_types::result<shader_status_t, gfx::program_t::compile_error_t>
    check_shaders_ready() const
    {
        shader_status_t status;
        using named_t = std::pair<std::string_view, gfx::program_t*>;
        for(auto [name, program] : {
                named_t{"bsp", bsp_pipeline.get()},
                named_t{"model", model_pipeline.get()},
                named_t{"bsp_base", bsp_pipeline_base.get()},
                named_t{"bsp_chicago", bsp_pipeline_chicago.get()},
                named_t{"bsp_sotr", bsp_pipeline_sotr.get()},
                named_t{"model_base", model_pipeline_base.get()},
                named_t{"model_chicago", model_pipeline_chicago.get()},
                named_t{"model_sotr", model_pipeline_sotr.get()},
                named_t{"model_soso", model_pipeline_soso.get()},
                named_t{"model_tess", model_pipeline_tess.get()},
                named_t{"camo", camo.get()},
                named_t{"chicago", chicago_pipeline.get()},
                named_t{"water", water_pipeline.get()},
                named_t{"wireframe", wireframe_pipeline.get()},
                named_t{"debug_lines", debug_lines_pipeline.get()},
            })
        {
            if(!program)
                continue;
            status.total++;
            /* Never entered async compile (no extension, or already linked),
             * so check_async_ready() would hit its unreachable(). */
            if(!program->m_async_waiting)
            {
                status.ready++;
                continue;
            }
            /* No early exit: check_async_ready() is what advances each
             * program's state machine, so all of them need a call. */
            auto ready = program->check_async_ready();
            if(ready.has_error())
                return stl_types::failure(gfx::program_t::compile_error_t{
                    fmt::format("{}: {}", name, std::get<0>(ready.error()))});
            if(ready.value())
                status.ready++;
        }
        return stl_types::success(status);
    }
};

struct PostProcessParameters : compo::SubsystemBase
{
    using type = PostProcessParameters;

    f32   exposure{2.f};
    f32   gamma{.7f};
    /*! The player's brightness and gamma, over each game's own above */
    f32   user_exposure{1.f};
    f32   user_gamma{1.f};
    /*! On an HDR (scRGB) surface, how far past SDR white the picture may go;
     *  0 draws SDR */
    f32   hdr_headroom{0.f};
    /*! How far near-white brightens toward the headroom, 0 to 1; it cannot
     *  tell bright texels from lights, so it is off unless asked for */
    f32   hdr_highlights{0.f};
    /*! HDR brightening of what emits light, each capped by the headroom */
    f32   hdr_sky{2.f};
    f32   hdr_flares{3.f};
    f32   hdr_effects{2.f}; /*!< Additive particles: flashes, plasma, fire */
    i32   hdr_test{0}; /*!< Draws a brightness ramp to judge the headroom by */
    /* 0: Reinhard, exposure and gamma above; 1: Halo 3's tone curve on
     * linear HDR the renderer already exposed */
    i32   tone_curve{0};
    f32   scale{1.f};
    bool  auto_expose{true};
    bool  tonemap{true};
    f32   blur{0.f};
    Vecf4 rgb_comp{};
    f32   camo_scale{0.05f};
    bool  bloom{true}; /*!< Halo 3 */
    bool  fxaa{false}; /*!< Smooths edges as the world is drawn to the window */
    i32   glow{0};     /*!< Bloom where light stands out: off, weak, medium, strong */

    /*! A scope's radial blur over one local view: its screen effect's
     *  convolution, as strong as its mask's alpha */
    struct zoom_blur_t
    {
        Vecf4 view{0.f, 0.f, 1.f, 1.f}; /*!< min and size in the composite, from the bottom left */
        Vecf4 mask_rect{0.f, 0.f, 1.f, 1.f}; /*!< where in the view the mask lies, from its top left, and its size */
        libc_types::f32 span{0.f}; /*!< how much of the way to the view's centre it smears, at full mask */
        blam::tagref_t const* mask{nullptr};
        libc_types::i16       image{0};
    };
    std::vector<zoom_blur_t> zoom_blurs; /*!< Rebuilt by the HUD every frame */

    /*! Night vision over one local view: brighter, with more contrast */
    struct vision_t
    {
        Vecf4           view{0.f, 0.f, 1.f, 1.f}; /*!< as zoom_blur_t::view */
        libc_types::f32 strength{0.f};            /*!< 0 to 1, as it fades */
    };
    std::vector<vision_t> visions; /*!< Rebuilt by the HUD every frame */

    bool forge_overlay{false};

    bool doom_mode{false};
};

struct RenderingParameters : compo::SubsystemBase
{
    using type = RenderingParameters;

    libc_types::u32 mipmap_bias{compile_info::platform::is_32bit ? 2 : 3};

    /*! HDR output where the display takes it, from the next start; highlights
     *  reach that many times SDR white */
    bool            hdr{false};
    libc_types::f32 hdr_headroom{4.f};

    // Common render flags
    bool only_diffuse{false};
    bool only_normals{false};
    bool only_reflections{false};
    bool render_fog{true};
    bool render_reflection{true};

    // MOD-exclusive
    bool color_changing{true};
    bool only_detail{false};
    bool only_multipurpose{false};
    bool only_multipurpose2{false};
    bool render_model_bones{true};
    bool render_scenery{true};
    bool render_transparent{true}; /*!< Off leaves the opaque world, to judge its cost */
    /* Also place what the scenario leaves to scripts (cutscene actors);
     * changing it reloads a Halo 2 map */
    bool show_scripted_placements{false};

    // ES2 renderer: closer to the main renderer, at a cost
    bool legacy_enhanced{
        platform::env::var("COFFEE_LEGACY_ENHANCED").has_value()};

    // BSP-exclusive
    bool only_aux_channels{false};
    bool only_micro{false};
    bool only_lightmaps{false};
    bool only_normalmaps{false};
    bool render_lightmaps{true};

    std::array<libc_types::f32, 4> object_function{{0.f, 0.f, 0.f, 0.f}};
    libc_types::f32                meter_value{0.f};

    bool  render_ui{false};
    bool  render_hud{true}; /* hidden while a menu is up */
    bool  debug_clear{false}; // sets a different clear color for visibility
    Vecf3 clear_color{0, 0.2f, 0.5f};

    bool structural_change_pending{false};
    bool occluder_update{true};

    bool debug_markers{
        compile_info::debug_mode && !compile_info::platform::is_mobile};
    bool debug_portals{false};
    bool debug_clusters{false};
    bool debug_triggers{false};

    f32 tex_res{0.f};
    f32 draw_distance{500.f};
    f32 lod_scale{1.f};
    libc_types::u32 lod_cap{0};

    /* Cascaded shadows: near cascades per seat, plus one shared */
    bool            shadows{true};
    bool            depth_prepass{true}; /*!< Opaque geometry in depth first, to shade it once */
    libc_types::u32 shadow_resolution{2048}; /* Per tile, halved in splitscreen */
    libc_types::u32 shadow_cascades{3};      /* Per seat, 1-3 */
    f32             shadow_distance{60.f};   /* What the seat's cascades cover */
    f32             shadow_split{.85f};      /* 0 = even splits, 1 = logarithmic */

    /* Screen-space ambient occlusion over the opaque world, one view only */
    bool ssao{false};
    f32  ssao_radius{.25f};  /* wu */
    f32  ssao_strength{1.f}; /* Exponent on the unoccluded fraction */
    /* Screen-space reflections on shader_environment surfaces, core only */
    bool ssr{false};
    f32  render_scale{1.f}; /*!< Share of the window's width and height the world is drawn at */
    libc_types::u32 auto_quality_fps{0}; /*!< Frame rate quality gives way to (FramePressure); 0 for none */
    f32  particle_density{1.f}; /*!< Share of the tags' particles spawned */
    bool legacy_renderer{false}; /*!< GL ES 2 and its renderer from the next start */
    /* Bump maps shade BSP surfaces; off for drivers that sample them wrong */
    bool bump_maps{true};
    /* What TexturePack adds, where it has it */
    bool parallax{true};      /*!< Depth on the ground and walls */
    bool model_normals{true}; /*!< Normal maps on models */
    bool lush_plants{true};   /*!< Trees and bushes with more leaves than the map gives them */
    bool grass{true};         /*!< Blades where the ground is grass */
    f32  grass_distance{14.f}; /*!< wu */
    f32  grass_density{1.f};
    f32  grass_height{.15f};   /*!< wu */
    f32  wind{1.f};           /*!< How far plants sway, 0 for none */
    /* Models up close, on GPUs that tessellate */
    bool tessellation{true};        /*!< Rounded */
    bool model_relief{true};        /*!< and moved by the pack's height maps */
    f32  tessellation_edge{8.f};    /*!< Pixels an edge is cut to */
    f32  tessellation_size{120.f};  /*!< Smallest on screen, in pixels, that is cut */
    bool skin{true};          /*!< Light scattering in flesh, and its sheen */
    bool first_person_legs{true}; /*!< A player's own body below the view */

    libc_types::u32 current_bsp_cluster{
        std::numeric_limits<libc_types::u32>::max()};
    bool interior{false};

    /* Seat 0 seen in a live mirror this frame: the camera reflected through
     * its plane, clipped at it */
    struct mirror_view_t
    {
        typing::vector_types::Matf4 mvp;
        typing::vector_types::Vecf3 eye;
        typing::vector_types::Vecf4 plane;
    };

    std::optional<mirror_view_t> mirror;
    f32 mirror_scale{.5f}; /* Of the screen, its target */

    /*! The debug toggles as the shaders' render_flags bits
     * (fragments/render_flags.glsl) */
    int render_flags() const
    {
        return (render_fog ? 0x1 : 0) | (render_lightmaps ? 0x2 : 0) |
               (render_reflection ? 0x4 : 0) |
               (render_model_bones ? 0x8 : 0) | (only_normals ? 0x10 : 0) |
               (only_normalmaps ? 0x20 : 0) | (only_lightmaps ? 0x40 : 0) |
               (only_reflections ? 0x80 : 0) |
               (only_multipurpose ? 0x100 : 0) |
               (only_multipurpose2 ? 0x200 : 0) | (only_diffuse ? 0x400 : 0) |
               (only_detail ? 0x1000 : 0) | (only_micro ? 0x2000 : 0) |
               (only_aux_channels ? 0x4000 : 0) | (bump_maps ? 0 : 0x80000) |
               (parallax ? 0x100000 : 0) | (model_normals ? 0x200000 : 0) |
               (skin ? 0x400000 : 0);
    }
};

struct NetworkConfig : compo::SubsystemBase
{
    using type = NetworkConfig;

    std::string        gateway_url;
    platform::url::Url key_location;
    /* GNS finds no LAN address in Android builds below API 24 (no getifaddrs),
     * so direct routes cannot form: they host and join through the relay */
    static constexpr bool direct_capable =
        !compile_info::platform::is_android || compile_info::android::api >= 24;
    bool relay_only{!direct_capable}; /*!< Hosting and joining go through the gateway's relay */
    std::string gateway_server_id; /*!< Hosting: the id to register under; else assigned */
    std::string gateway_auth_key;  /*!< Hosting: the key PEM's path */

    /*! A hosted game registers with the gateway its join screen lists */
    template<typename Connect>
    void register_with_gateway(Connect& connect) const
    {
        if(gateway_url.empty())
            return;
        connect.gateway_register_url = gateway_url;
        connect.gateway_server_id    = gateway_server_id;
        connect.gateway_auth_key     = gateway_auth_key;
    }
};

struct LoadingStatus : compo::SubsystemBase
{
    using type = LoadingStatus;

    enum loading_t
    {
        none,
        in_progress,
        loaded,
    };

    comp_app::interfaces::AppInfo* app_info{};
    std::string                    status;
    libc_types::i16                progress;
    std::atomic<bool>              loading{false};
    loading_t                      loaded_map{none};
    loading_t                      loaded_bitmaps{none};
    loading_t                      loaded_sounds{none};
    loading_t                      loaded_shaders{none};
    bool                           init_started{false};
    std::promise<void>             finished{};
    /* The files being downloaded for the map, if any */
    std::shared_ptr<comp_app::FileMapper::FetchSet> download;

    /*! A load outside the Halo 1 steps (Halo 2 and 3): the loading screen
     * shows until end(), following `files` */
    void begin(std::shared_ptr<comp_app::FileMapper::FetchSet> files)
    {
        status   = {};
        progress = 0;
        download = std::move(files);
        finished = std::promise<void>();
        loading  = true;
    }
    void end()
    {
        download.reset();
        progress         = -1;
        bool was_loading = true;
        if(loading.compare_exchange_strong(was_loading, false))
            finished.set_value();
    }

    /*! How far along the load is, 0 to 1: the download fills the first part,
     * the map and shaders (progress) the rest */
    float fraction() const
    {
        constexpr float download_share = .6f;
        float const     rest           = std::max<float>(progress, 0) / 100.f;
        if(!download)
            return rest;
        if(!download->done())
            return download_share * download->progress();
        return download_share + (1.f - download_share) * rest;
    }

    void set_shader_progress(libc_types::u32 ready, libc_types::u32 total)
    {
        using namespace Coffee::Logging;
        loading_t const previous = loaded_shaders;
        loaded_shaders           = ready == total ? loaded : in_progress;
        if(previous != loaded_shaders)
            cDebug("Shader programs linked: {}/{}", ready, total);
        if(loaded_shaders == loaded || loaded_map != loaded)
            return;
        /* Only once the map loader is done with the status line. */
        status = fmt::format("Compiling shaders ({}/{})", ready, total);
        progress =
            static_cast<libc_types::i16>(total ? ready * 100 / total : 0);
    }

    void check_all_loaded(bool quiet = false)
    {
        using namespace Coffee::Logging;
        bool            old_loading  = loading;
        libc_types::i16 old_progress = progress;
        if(loaded_map == loaded && loaded_bitmaps == loaded &&
           loaded_sounds == loaded && loaded_shaders == loaded)
        {
            bool was_loading = true;
            if(loading.compare_exchange_strong(was_loading, false))
                finished.set_value();
            progress = -1;
            app_info->setState(comp_app::interfaces::AppInfo::loaded);
        }
        if(!quiet)
            cDebug(
                "Re-evaluating loading state: loading={} -> {} progress={} -> "
                "{}",
                old_loading,
                loading,
                old_progress,
                progress);
    }
};

