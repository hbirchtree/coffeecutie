#pragma once

#include "caching/bitmap_cache.h"
#include "ui/hud.h"
#include "render/performance.h"
#include "loading/blam_files.h"
#include "caching/caching.h"
#include "render/texture_pack.h"
#include <coffee/graphics/apis/gleam/rhi_buffer.h>
#include <coffee/graphics/apis/gleam/rhi_draw_command.h>
#include <coffee/graphics/apis/gleam/rhi_program.h>
#include <coffee/graphics/apis/gleam/rhi_rendertarget.h>
#include <coffee/graphics/apis/gleam/rhi_texture.h>
#include <coffee/graphics/apis/gleam/rhi_vertex.h>
#include "components.h"
#include "data.h"
#include "render/effects.h"
#include "selected_version.h"

#include <coffee/components/subsystem.h>
#include <coffee/graphics/apis/gleam/rhi_system.h>
#include <coffee/image/ktx_load.h>
#include <peripherals/stl/type_list.h>

using ScreenClearManifest = compo::SubsystemManifest<
    type_list_t<
        const PlayerCamera,
        const PlayerInfo,
        const PlayerInput,
        const PhysicsData>,
    type_list_t<gfx::system, BlamResources, PostProcessParameters, BitmapCache<halo_version>, const RenderingParameters,
                const FramePressure, GameEventBus>,
    type_list_t<comp_app::GraphicsFramebuffer>>;

struct ScreenClear
    : compo::RestrictedSubsystem<ScreenClear, ScreenClearManifest>
{
    using type  = ScreenClear;
    using Proxy = compo::proxy_of<ScreenClearManifest>;

    ScreenClear()
    {
        priority = 899;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& e, time_point const&);

    void end_restricted(Proxy& e, time_point const&);

    void load_resources(gfx::system& api, BlamResources& resources);
    void load_quad(gfx::system& api);

    /* GL ES 2 draws to the window; a scaled world gets a target of its own,
     * stretched over the window before the UI */
    bool scaled_es2(Proxy& e, gfx::system& api, BlamResources& resources);
    void present_es2(gfx::system& api);
    /* render_scale, lowered while frames run long of auto_quality_fps */
    f32 world_scale(Proxy& e);
    struct auto_scale_t
    {
        f32  factor{1.f};
        f32  since{0.f};     /*!< s since the last look */
        f32  hold{0.f};      /*!< s before it may lower again */
        f32  calm{0.f};      /*!< s at nominal pressure since the last change */
        f32  before_ms{0.f}; /*!< Frame time before the last step down */
        bool tried{false};   /*!< Stepped down at the last look */
        std::chrono::steady_clock::time_point last{};
    } m_auto;
    std::shared_ptr<gfx::rendertarget_t> es2_target;
    std::shared_ptr<gfx::texture_t>      es2_color;
    std::shared_ptr<gfx::sampler_t>      es2_sampler;
    std::shared_ptr<gfx::program_t>      es2_program;
    Veci2                                es2_size{};
    Veci2                                es2_window{};
    bool                                 es2_failed{false};

    std::shared_ptr<gfx::buffer_t>       quad_vbo;
    std::shared_ptr<gfx::vertex_array_t> quad_vao;
    std::shared_ptr<gfx::program_t>      quad_program;
    std::shared_ptr<gfx::sampler_t>      offscreen_sampler;

    static constexpr std::size_t blur_max_levels = 4;
    std::array<std::shared_ptr<gfx::texture_t>, blur_max_levels> blur_chain;
    std::array<std::shared_ptr<gfx::sampler_t>, blur_max_levels>
                                    blur_chain_samplers;
    std::shared_ptr<gfx::program_t> blur_down_program;
    std::shared_ptr<gfx::program_t> blur_up_program;

    /* Bloom: the world at 1/2 to 1/32 size, then what blooms at 1/4 to 1/32 */
    struct level_t
    {
        std::shared_ptr<gfx::texture_t>      texture;
        std::shared_ptr<gfx::rendertarget_t> target;
        std::shared_ptr<gfx::sampler_t>      sampler;
        Veci2                                size{};
    };
    std::shared_ptr<gfx::sampler_t> bloom_pass(gfx::system& api, BlamResources& resources, f32 exposure);
    std::array<level_t, 5>          bloom_scene;
    std::array<level_t, 4>          bloom_chain;
    std::shared_ptr<gfx::program_t> bloom_bright_program;
    Veci2                           bloom_size{};

    /* A scope's mask, its alpha in every channel, for the zoom blur */
    bool zoom_mask_for(gfx::system& api, BitmapCache<halo_version>& cache, PostProcessParameters::zoom_blur_t const& blur);
    std::shared_ptr<gfx::texture_2d_t> zoom_mask;
    std::shared_ptr<gfx::sampler_t>    zoom_mask_sampler;
    std::optional<generation_idx_t>    zoom_mask_of;

    struct screen_quad_t
    {
        Vecf2                         position; /* Position in display coords */
        Vecf2                         size;     /* Size in display coords */
        Vecf2                         atlas_offset{0.f, 0.f};
        Vecf2                         atlas_scale{1.f, 1.f};
        std::optional<Vecf4>          tint;
        std::weak_ptr<gfx::sampler_t> sampler; /* Sampler to draw on the quad */
    };

    std::vector<screen_quad_t> extra_quads;
};

template<typename V>
struct DrawListBuilder;

/* Something MeshRenderer draws at a point in its frame, once per viewport.
 * Hooks are called on the main thread, so their subsystem must stay there */
struct RenderHook
{
    enum stage_t : libc_types::u8
    {
        AfterOpaque,      /*!< Opaque world and grass in, depth written */
        AfterSky,         /*!< Behind the transparent world */
        AfterTransparent, /*!< Before effects */
    };

    /* The last frame's opaque world, for screen-space reflections: bind the
     * samplers when set, x of params is 0 without them */
    struct reflections_t
    {
        Matf4                           camera{1.f};
        Vecf4                           params{0.f};
        std::shared_ptr<gfx::sampler_t> color;
        std::shared_ptr<gfx::sampler_t> depth;
    };

    struct view_t
    {
        libc_types::u32                      seat; /*!< Local seat it is for */
        Matf4                                camera;
        Vecf3                                position;
        std::shared_ptr<gfx::rendertarget_t> target;
        gfx::view_state                      state;
        gfx::stencil_state                   stencil; /*!< The stage's own */
        reflections_t                        reflections;
    };

    virtual ~RenderHook() = default;
    virtual void draw(stage_t stage, view_t const& view) = 0;
};

/* The hooks MeshRenderer calls; their subsystems add them when allocated */
struct RenderHooks : compo::SubsystemBase
{
    using type = RenderHooks;

    struct entry_t
    {
        RenderHook::stage_t stage;
        RenderHook*         hook;
    };

    std::vector<entry_t> hooks;

    void add(RenderHook::stage_t stage, RenderHook* hook)
    {
        hooks.push_back({stage, hook});
    }
};

template<typename V>
using MeshRendererManifest = compo::SubsystemManifest<
    type_list_t<
        const BspReference,
        const SubModel,
        const DrawState,
        const Model,
        const MeshTrackingData,
        const DebugDraw,
        const PlayerCamera,
        const PlayerInfo,
        const Visibility,
        const WorldInfo>,
    type_list_t<
        const DrawListBuilder<V>,
        const RenderHooks,
        const PostProcessParameters,
        BlamFiles<V>,
        BitmapCache<V>,
        ModelCache<V>,
        BSPCache<V>,
        ShaderCache<V>,
        RenderingParameters,
        ScreenClear,
        LoadingStatus,
        DebugMarkers,
        const EffectScene,
        const TexturePack,
        gfx::system>,
    type_list_t<comp_app::GraphicsFramebuffer>>;

template<typename V>
using LegacyMeshRendererManifest = compo::SubsystemManifest<
    type_list_t<
        const AnimationPlayback,
        const BspReference,
        const SubModel,
        const Model,
        const Visibility,
        const PlayerInfo,
        const PlayerCamera,
        const DrawState,
        const HeldObject,
        const BipedStatus,
        const Attachment>,
    type_list_t<
        BitmapCache<V>,
        const BlamFiles<V>,
        const BlamResources,
        const BSPCache<V>,
        const EffectScene,
        gfx::system,
        LoadingStatus,
        ModelCache<V>,
        const RenderingParameters,
        ShaderCache<V>>,
    empty_list_t>;

using LoadingScreenManifest = compo::SubsystemManifest<
    empty_list_t,
    type_list_t<gfx::system, const HudScene, LoadingStatus, ScreenClear>,
    type_list_t<comp_app::DisplayInfo, comp_app::GraphicsFramebuffer>>;

struct LoadingScreen
    : compo::RestrictedSubsystem<LoadingScreen, LoadingScreenManifest>
{
    using type  = LoadingScreen;
    using Proxy = compo::proxy_of<LoadingScreenManifest>;

    LoadingScreen()
    {
        priority = 801;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void end_restricted(Proxy& e, time_point const& time);

    void draw_ring(Proxy& e, time_point const& time);

    void draw_spinner(Proxy& e, time_point const& time);

    void load_resources(gfx::system& api);

    void render_ring_texture(gfx::system& api);

    std::shared_ptr<gfx::buffer_t>       quad_vbo;
    std::shared_ptr<gfx::vertex_array_t> quad_vao;
    std::shared_ptr<gfx::program_t>      loading_program;

    std::shared_ptr<gfx::buffer_t>       loading_ebo;
    std::shared_ptr<gfx::buffer_t>       loading_vbo;
    std::shared_ptr<gfx::vertex_array_t> loading_vao;
    std::shared_ptr<gfx::program_t>      ring_program;
    std::shared_ptr<gfx::texture_2d_t>   machine_tex;
    std::shared_ptr<gfx::texture_2d_t>   simplex_noise_tex;
    std::shared_ptr<gfx::sampler_t>      simplex_noise_sampler;

    enum model_name_t
    {
        model_ring_exterior,
        model_ring_interior,
        model_threshold,
    };

    std::map<model_name_t, gfx::draw_command::data_t> loading_draws;
    std::vector<std::shared_ptr<gfx::texture_t>>      loading_textures;

    std::shared_ptr<gfx::texture_2d_t>   ring_color;
    std::shared_ptr<gfx::sampler_t>      ring_color_sampler;
    std::shared_ptr<gfx::rendertarget_t> ring_rt;
    std::shared_ptr<gfx::program_t>      zoom_program;
    bool                                 m_ring_rendered{false};
    f32                                  current_progress{0.f};
    std::optional<compo::time_point>     last_frame;

    std::optional<compo::time_point> loading_screen_gone_time;
    bool                             was_loading{false};
    libc_types::u32                  frames_since_loaded{0};
    static constexpr libc_types::u32 scene_frames_before_fade{2};
};

void alloc_renderer(compo::EntityContainer& container);
/* Before create_shaders(), so its programs compile first */
void alloc_loading_screen(compo::EntityContainer& container);
