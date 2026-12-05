#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "journal.h"
#include "render/map_marker.h"
#include "network/networking.h"
#include "physics.h"
#include "pose_apply.h"
#include "pose_config.h"
#include "pose_demo_spawn.h"
#include "render/rendering.h"
#include "caching/resource_creation.h"
#include "selected_version.h"

#include <coffee/core/CApplication>
#include <coffee/core/coffee_args.h>
#include <coffee/core/Scene>
#include <glm/gtc/matrix_transform.hpp>
#include <peripherals/stl/magic_enum.hpp>

#include <coffee/comp_app/app_wrap.h>
#include <coffee/comp_app/dummy_plug.h>
#include <coffee/comp_app/file_mapper.h>
#include <coffee/comp_app/fps_counter.h>
#include <coffee/core/CApplication>
#include <coffee/core/coffee.h>
#include <coffee/core/coffee_args.h>
#include <coffee/core/task_queue/task.h>

#if defined(FEATURE_ENABLE_OAF)
#include <oaf/api_system.h>
#endif

using namespace Coffee;

i32 pose_demo_main()
{
    cxxopts::ParseResult arguments;
    {
        cxxopts::Options options(
            "Blam Pose Demo", "wasm pose-retarget proof of concept");
        Coffee::BaseArgParser::GetBase(options);
        if constexpr(compile_info::implicit_resource_dir)
            options.custom_help("[resource dir] [map file/dir] [OPTION...]");
        else
            options.custom_help("[map file/dir] [OPTION...]");
        options.positional_help("map name or directory");
        options.add_options("Graphics")(
            "gfx-level",
            "Override graphics API, eg. core:4:6, es:2:0",
            cxxopts::value<std::string>());
        options.add_options("Demo")(
            "config",
            "Path to a configs/*.json file",
            cxxopts::value<std::string>());
        if constexpr(!compile_info::supports_command_line)
        {
            options.add_options("Game")(
                "map", "Which map file to load", cxxopts::value<std::string>());
            options.add_options("Demo")
                //
                ("biped", "Biped to spawn", cxxopts::value<std::string>())
                //
                ("weapon", "Weapon to spawn", cxxopts::value<std::string>())
                //
                ("marker",
                 "Marker to attach weapon to",
                 cxxopts::value<std::string>())
                //
                ("start_anim",
                 "Animation to start with",
                 cxxopts::value<std::string>())
                //
                ("height", "Starting height", cxxopts::value<float>())
                //
                ;
        }
        auto& args = GetInitArgs();
        arguments  = options.parse(args.size(), args.data());
        if(BaseArgParser::PerformDefaults(options, args) >= 0)
            return 0;
    }

    rq::runtime_queue::CreateNewQueue("Blam Pose Demo!").assume_value();

    auto& e      = comp_app::createContainer();
    auto& loader = comp_app::configureDefaults(e);

    auto& window = loader.config<comp_app::WindowConfig>();
    window.flags = comp_app::window_flags_t::windowed |
                   comp_app::window_flags_t::resizable;
    if constexpr(compile_info::platform::is_emscripten)
        window.flags = comp_app::window_flags_t::resizable;

    comp_app::app_error app_ec;
    comp_app::addDefaults(e, loader, app_ec);
    C_ERROR_CHECK(app_ec)

    comp_app::AppContainer<BlamData<halo_version>>::addTo(
        e,
        [arguments](
            EntityContainer& e, BlamData<halo_version>&, time_point const&) {
            using namespace compo;

            /* Same component set graphics.cpp registers (graphics.cpp:143-158)
             * — the reused caching.cpp/resource_creation.cpp/rendering.cpp
             * select<>/get<> across all of these. */
            e.register_component_inplace<AnimationPlayback>();
            e.register_component_inplace<BipedEquipment>();
            e.register_component_inplace<BipedStatus>();
            e.register_component_inplace<BspReference>();
            e.register_component_inplace<CameraLerp>();
            e.register_component_inplace<DebugDraw>();
            e.register_component_inplace<DepthInfo>();
            e.register_component_inplace<DrawState>();
            e.register_component_inplace<Light>();
            e.register_component_inplace<MeshTrackingData>();
            e.register_component_inplace<Model>();
            e.register_component_inplace<MultiplayerSpawn>();
            e.register_component_inplace<NetworkInfo>();
            e.register_component_inplace<ObjectSpawn>();
            e.register_component_inplace<PlayerCamera>();
            e.register_component_inplace<PlayerInfo>();
            e.register_component_inplace<PlayerInput>();
            e.register_component_inplace<PhysicsData>();
            e.register_component_inplace<ShaderData>();
            e.register_component_inplace<SoundEffects>();
            e.register_component_inplace<SubModel>();
            e.register_component_inplace<TriggerVolume>();
            e.register_component_inplace<Visibility>();

            e.register_subsystem_inplace<comp_app::FrameCounter>();
            e.register_subsystem_inplace<GameEventBus>();
            e.register_subsystem_inplace<Journal>();
            e.register_subsystem_inplace<BlamFiles<halo_version>>();
            e.register_subsystem_inplace<LoadingStatus>();
            e.register_subsystem_inplace<DebugMarkers>();

            e.register_subsystem_inplace<PhysicsBus>();
            auto& net_state = e.register_subsystem_inplace<NetworkState>();
            net_state.client_state = NetworkState::ClientState::None;
            net_state.server_state = NetworkState::ServerState::None;

            auto& params = e.register_subsystem_inplace<RenderingParameters>();
            params.clear_color   = Vecf3(0, 1, 0);
            params.debug_clear   = true;
            params.debug_markers = false;
            params.mipmap_bias   = 0;

            auto& gfx  = e.register_subsystem_inplace<gfx::system>();
            auto  opts = [&arguments]() -> gleam::api::load_options_t {
                if(arguments.contains("gfx-level"))
                {
                    auto level     = arguments["gfx-level"].as<std::string>();
                    auto split     = level.find(":");
                    auto profile   = level.substr(0, split);
                    auto ver_full  = level.substr(split + 1);
                    auto ver_split = ver_full.find(":");
                    auto major     = std::stoi(ver_full.substr(0, ver_split));
                    auto minor     = std::stoi(ver_full.substr(ver_split + 1));
                    return gleam::api::load_options_t{
                         .api_version = (major << 8) | (minor << 4),
                         .api_type    = profile == "es" ? gfx::api_type_t::es
                                                        : gfx::api_type_t::core,
                    };
                }
                return {};
            }();
            auto load_error = gfx.load(e, opts);
            if(load_error)
            {
                cWarning(
                    "Failed to initialize gfx::api: {0}",
                    magic_enum::enum_name(load_error.value()));
                return;
            }
            gfx.collect_info(*e.service<comp_app::AppInfo>());
            gfx.debug().enable();
            gfx.debug().add_callback([](gfx::group::debug_severity sev,
                                        std::string_view const&    msg) {
                if(sev == gfx::group::debug_severity::notification)
                    return;
                cDebug("GL: {0}", msg);
            });
            cDebug("GL version: {0} {1}", gfx.api_name(), gfx.api_version());

            oaf::api* sound_api{nullptr};
#if defined(FEATURE_ENABLE_OAF)
            auto& snd = e.register_subsystem_inplace<oaf::system>();
            if(auto error = snd.load(e))
            {
                cWarning("Failed to init audio: {}", error.value());
            }
            snd.set_distance_model(oaf::api::exponential);
            sound_api = &snd;
#endif

            auto& sound_cache =
                e.register_subsystem_inplace<SoundCache<halo_version>>(sound_api);

            {
                auto& bitm_cache =
                    e.register_subsystem_inplace<BitmapCache<halo_version>>(
                        &gfx, &params);
                auto& shader_cache =
                    e.register_subsystem_inplace<ShaderCache<halo_version>>(
                        std::ref(bitm_cache));
                e.register_subsystem_inplace<ModelCache<halo_version>>(
                    std::ref(bitm_cache), std::ref(shader_cache), &gfx);
                e.register_subsystem_inplace<BSPCache<halo_version>>(
                    std::ref(bitm_cache),
                    std::ref(shader_cache),
                    std::ref(sound_cache),
                    e.service<comp_app::EventBus<SoundEvent>>());
            }

            if(auto window = e.service<comp_app::WindowInfo>())
                window->setName("Blam Pose Demo");

            create_resources(e, rq::runtime_queue::CreateNewThreadQueue("Background Worker").value());
            create_shaders(e);
            set_resource_labels(e);
            alloc_renderer(e);

            auto& postproc    = e.subsystem_cast<PostProcessParameters>();
            postproc.exposure = 3.f;

#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
            auto& dummyConfig = e.subsystem_cast<comp_app::AppLoader>()
                                    .config<comp_app::dummy_plug::Config>();
            if(dummyConfig.enabled)
            {
                auto& dummy =
                    e.subsystem_cast<comp_app::dummy_plug::DummyEventBus>();
                dummy.addEventData({
                    .prio = 0,
                    .handler =
                        [&e](
                            comp_app::dummy_plug::DummyEvent& ev, const void*) {
                            if(ev.event != "pose_apply")
                                return;
                            if(!ev.data.contains("bones"))
                                return;
                            if(!g_pose_demo_biped_model.valid())
                            {
                                cWarning(
                                    "pose_demo: pose_apply received before "
                                    "biped spawned");
                                return;
                            }
                            auto* playback = e.get<AnimationPlayback>(
                                g_pose_demo_biped_entity);
                            if(!playback)
                                return;
                            apply_pose(
                                e.subsystem_cast<ModelCache<halo_version>>(),
                                g_pose_demo_biped_model,
                                *playback,
                                ev.data["bones"]);
                        },
                });
                dummy.addEventData({
                    .prio = 0,
                    .handler =
                        [](comp_app::dummy_plug::DummyEvent& ev, const void*) {
                            if(ev.event != "mic_volume")
                                return;
                            g_pose_demo_mic_volume =
                                ev.data.value("volume", 0.f);
                        },
                });
                /* {type:'dump_pose'} prints where every bone actually
                 * ended up, in model space, out of the matrices the
                 * renderer is about to use. A retargeting mapping is a
                 * question about geometry, and a screenshot of a
                 * half-occluded limb is a poor way to answer it. */
                dummy.addEventData({
                    .prio = 0,
                    .handler =
                        [&e](
                            comp_app::dummy_plug::DummyEvent& ev, const void*) {
                            if(ev.event != "dump_pose")
                                return;
                            if(!g_pose_demo_biped_model.valid())
                                return;
                            auto& cache =
                                e.subsystem_cast<ModelCache<halo_version>>();
                            auto& item = cache.get(g_pose_demo_biped_model);
                            if(!item.header || item.inv_bind.empty())
                                return;
                            auto bones_opt =
                                item.header->bones.data(cache.magic);
                            if(!bones_opt.has_value())
                                return;
                            auto  bones    = bones_opt.value();
                            auto* playback = e.get<AnimationPlayback>(
                                g_pose_demo_biped_entity);
                            if(!playback)
                                return;
                            auto n = std::min(
                                {bones.size(),
                                 playback->external_pose.size(),
                                 item.inv_bind.size()});
                            for(size_t i = 0; i < n; i++)
                            {
                                /* The stored matrix is world * inv_bind, so
                                 * the bind has to go back in to read a
                                 * position off it. */
                                Matf4 world = playback->external_pose[i] *
                                              glm::inverse(item.inv_bind[i]);
                                cDebug(
                                    "pose_demo: bone_pos {} {} {} {}",
                                    bones[i].name.str(),
                                    world[3].x,
                                    world[3].y,
                                    world[3].z);
                            }
                        },
                });
                /* {type:'play_animation', name} plays once then falls back
                 * to the loop animation; {type:'loop_animation', name}
                 * replaces the loop outright. Both look up name in the
                 * biped's already-cached antr_hdr (set by
                 * spawn_static_biped) — no map access needed here. */
                dummy.addEventData({
                    .prio = 0,
                    .handler =
                        [&e](
                            comp_app::dummy_plug::DummyEvent& ev, const void*) {
                            if(ev.event != "play_animation" &&
                               ev.event != "loop_animation")
                                return;
                            if(!g_pose_demo_biped_model.valid())
                                return;
                            std::string name =
                                ev.data.value("name", std::string{});
                            auto* playback = e.get<AnimationPlayback>(
                                g_pose_demo_biped_entity);
                            if(!playback)
                                return;
                            auto idx = find_animation_by_name(
                                playback->layers[0].graph,
                                e.subsystem_cast<ModelCache<halo_version>>()
                                    .magic,
                                name);
                            if(!idx)
                            {
                                cWarning(
                                    "pose_demo: animation '{}' not found",
                                    name);
                                return;
                            }
                            if(ev.event == "play_animation")
                            {
                                g_pose_demo_oneshot_anim_idx = idx;
                                g_pose_demo_oneshot_start =
                                    std::chrono::steady_clock::now();
                            } else
                            {
                                g_pose_demo_loop_anim_idx    = idx;
                                g_pose_demo_oneshot_anim_idx = std::nullopt;
                            }
                        },
                });
            }
#endif

            using namespace ::platform::url::constructors;

            /* Under emscripten the shell's --pre-js staged the JSON at
             * /pose_config.json before main(); natively it is read relative to
             * the working directory, overridable with --config. */
            g_pose_config = load_pose_config(
                compile_info::platform::is_emscripten ? "/pose_config.json"
                : arguments.count("config")
                    ? arguments["config"].as<std::string>()
                    : "configs/cyborg.json");

            /* Command line still wins on desktop, where the map is positional;
             * on the web the query param already folded into the config. */
            std::string map_name = g_pose_config.map_file;
            if(compile_info::supports_command_line &&
               arguments.unmatched().size() >=
                   (compile_info::implicit_resource_dir ? 1u : 2u))
                map_name = arguments.unmatched().at(
                    compile_info::implicit_resource_dir ? 0 : 1);

            Url map_filename = MkUrl(
                map_name,
                compile_info::supports_command_line ? RSCA::SystemFile
                                                    : RSCA::AssetFile);
            Url bitmap_filename =
                g_pose_config.bitmaps_file.empty()
                    ? (map_filename.path().dirname() / "bitmaps.map")
                          .url(map_filename.flags)
                    : MkUrl(g_pose_config.bitmaps_file, map_filename.flags);

            using result_type = blam::map_container<halo_version>::result_type;
            using AsyncResource = comp_app::FileMapper::Resource;

            struct MapReadResult
            {
                result_type                    map;
                std::shared_ptr<AsyncResource> resource;
            };

            auto& file_mapper = e.subsystem_cast<comp_app::FileMapper>();
            auto& resources   = e.subsystem_cast<BlamResources>();

            auto map_read_task = rq::
                dependent_task<std::shared_ptr<AsyncResource>, MapReadResult>::
                    CreateProcessor(
                        file_mapper.fetch(map_filename),
                        [](std::shared_ptr<AsyncResource>* data) mutable
                            -> MapReadResult {
                            if(!data || !(*data))
                                return MapReadResult{
                                    stl_types::failure(blam::map_load_error::map_file_too_small),
                                    nullptr};
                            auto map =
                                blam::map_container<halo_version>::from_bytes(
                                    **data, halo_version_v);
                            return MapReadResult{std::move(map), *data};
                        });

            auto bitmap_fetch = file_mapper.fetch(bitmap_filename).share();

            auto map_load_task = rq::CreateMultiTask<int>(
                [&e](
                    MapReadResult                  map_result,
                    std::shared_ptr<AsyncResource> bitmap_data) -> int {
                    result_type& map = map_result.map;
                    if(map.has_error())
                    {
                        cWarning(
                            "pose_demo: failed to parse map: {}",
                            magic_enum::enum_name(map.error()));
                        return -1;
                    }

                    auto& files = e.subsystem_cast<BlamFiles<halo_version>>();
                    files.container   = std::move(map.value());
                    files.map_file    = map_result.resource;
                    files.bitmap_file = bitmap_data;

                    e.subsystem_cast<BitmapCache<halo_version>>().load_from(
                        files.container);
                    e.subsystem_cast<BSPCache<halo_version>>().load_from(
                        files.container);
                    e.subsystem_cast<ModelCache<halo_version>>().load_from(
                        files.container);
                    e.subsystem_cast<ShaderCache<halo_version>>().load_from(
                        files.container);
                    e.subsystem_cast<SoundCache<halo_version>>().load_from(
                        files.container);

                    auto& bitmaps =
                        e.subsystem_cast<BitmapCache<halo_version>>();
                    if(bitmap_data)
                    {
                        auto bitm_magic = blam::map_ptr(
                            static_cast<BytesConst>(*bitmap_data));
                        bitmaps.load_bitmaps_from(bitm_magic);
                    } else
                        cWarning(
                            "pose_demo: could not fetch bitmaps.map alongside "
                            "the map file");

                    {
                        auto& gpu = e.subsystem_cast<BlamResources>();
                        auto& model_cache =
                            e.subsystem_cast<ModelCache<halo_version>>();
                        auto vert                  = gpu.model_buf->map(0);
                        auto index                 = gpu.model_index->map(0);
                        model_cache.vert_buffer    = Bytes::ofContainer(vert);
                        model_cache.element_buffer = Bytes::ofContainer(index);
                    }

                    bitmaps.begin_map();

                    setup_fixed_camera(e);
                    spawn_static_biped(e, files.container);

                    {
                        auto& gpu = e.subsystem_cast<BlamResources>();
                        gpu.model_buf->unmap();
                        gpu.model_index->unmap();
                    }

                    auto& loading_status    = e.subsystem_cast<LoadingStatus>();
                    loading_status.app_info = e.service<comp_app::AppInfo>();
                    loading_status.loaded_map     = LoadingStatus::loaded;
                    loading_status.loaded_bitmaps = LoadingStatus::loaded;
                    loading_status.loaded_sounds  = LoadingStatus::loaded;
                    loading_status.loaded_shaders = LoadingStatus::loaded;
                    loading_status.check_all_loaded();
                    return 0;
                },
                map_read_task->get_future(),
                bitmap_fetch);

            rq::runtime_queue::Queue(std::move(map_load_task)).assume_value();
            rq::runtime_queue::Queue(
                resources.background_worker, std::move(map_read_task))
                .assume_value();
        },
        [](EntityContainer& e,
           BlamData<halo_version>&,
           time_point const&,
           duration const&) {
            for(auto entity : e.select<PlayerCamera>())
            {
                auto& cam        = entity.get<PlayerCamera>();
                cam.camera.zVals = {
                    g_pose_config.camera.z_far, g_pose_config.camera.z_near};

                static const Matf4 bsp_basis{
                    {0, 0, 1, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 0, 1}};

                Matf4 view_matrix = glm::translate(
                    glm::mat4_cast(cam.camera.rotation) * bsp_basis,
                    -cam.camera.position);

                cam.matrix       = GenPerspective(cam.camera);
                cam.matrix[2][2] = 0.f;
                cam.matrix       = cam.matrix * view_matrix;
                cam.rotation     = glm::mat3_cast(cam.camera.rotation);
            }

            /* Whole-model offset: microphone level and root motion sum into
             * one translation, rebuilt from the spawn transform each frame so
             * it cannot accumulate. Runs before the attachment loop, which
             * derives from this transform. */
            {
                auto const& mic_translation =
                    g_pose_config.microphone.model_translation;
                bool const root_enabled = g_pose_config.root_motion.enabled;

                if(mic_translation.enabled || root_enabled)
                    if(auto* biped_model =
                           e.get<Model>(g_pose_demo_biped_entity))
                    {
                        Vecf3 offset(0.f);

                        if(mic_translation.enabled)
                        {
                            Vecf3 mic_offset =
                                mic_translation.vector * g_pose_demo_mic_volume;
                            if(f32 length = glm::length(mic_offset);
                               length > mic_translation.clamp && length > 0.f)
                                mic_offset *= mic_translation.clamp / length;
                            offset += mic_offset;
                        }

                        if(root_enabled)
                            offset += g_pose_demo_root_offset;

                        biped_model->transform =
                            glm::translate(Matf4(1), offset) *
                            g_pose_demo_biped_base_transform;
                    }
            }

            if(!g_pose_demo_attachments.empty())
            {
                auto* biped_model = e.get<Model>(g_pose_demo_biped_entity);
                auto& model_cache =
                    e.subsystem_cast<ModelCache<halo_version>>();
                auto& biped_item = model_cache.get(g_pose_demo_biped_model);
                auto* playback =
                    e.get<AnimationPlayback>(g_pose_demo_biped_entity);

                for(auto const& attached : g_pose_demo_attachments)
                {
                    auto* attached_model = e.get<Model>(attached.entity);
                    if(!biped_model || !attached_model || !playback)
                        continue;
                    if(attached.node_idx >= playback->external_pose.size() ||
                       attached.node_idx >= biped_item.inv_bind.size())
                        continue;

                    Matf4 bind_world_node =
                        glm::inverse(biped_item.inv_bind[attached.node_idx]);
                    Matf4 world_node =
                        playback->external_pose[attached.node_idx] *
                        bind_world_node;
                    attached_model->transform = biped_model->transform *
                                                world_node *
                                                attached.marker_local;
                }
            }
        },
        [](EntityContainer&, BlamData<halo_version>&, time_point const&) {});

    return comp_app::ExecLoop<comp_app::BundleData>::exec(e);
}

COFFEE_APPLICATION_MAIN_CUSTOM(pose_demo_main, 0x1 | 0x2)
