#pragma once

#include "loading/blam_files.h"
#include "caching/caching.h"
#include "components.h"
#include "data.h"
#include "peripherals/stl/string/hex.h"
#include "caching/resource_creation.h"

#include "debug_ui/debug_windows.h"
#include <coffee/imgui/imgui_binding.h>
#include <imgui.h>

template<typename Version>
struct BlamBspWidget;

template<typename V>
using BlamBspWidgetManifest = compo::SubsystemManifest<
    type_list_t<
        BspReference,
        Visibility,
        ShaderData,
        SubModel,
        TriggerVolume,
        DebugDraw,
        PlayerCamera,
        PlayerInfo>,
    type_list_t<
        ShaderCache<V>,
        BSPCache<V>,
        BlamResources,
        PostProcessParameters,
        RenderingParameters,
        SoundPreferences,
        BlamFiles<halo_version>>,
    type_list_t<
        comp_app::EventBus<SoundEvent>
    >>;

template<typename V>
struct BlamBspWidget
    : compo::RestrictedSubsystem<BlamBspWidget<V>, BlamBspWidgetManifest<V>>
{
    using type  = BlamBspWidget<V>;
    using Proxy = compo::proxy_of<BlamBspWidgetManifest<V>>;

    BlamBspWidget()
    {
        compo::SubsystemBase::priority = 2048;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& e, time_point const&)
    {
        using compo::Entity;
        using compo::EntityRef;

        auto  bsps      = e.template select<BspReference>();
        auto  models    = e.template select<SubModel>();
        auto  triggers  = e.template select<TriggerVolume>();
        auto& bsp_cache = e.template subsystem<BSPCache<V>>();

        if(debug_windows_hidden)
            return;
        if(ImGui::Begin("Rendering"))
        {
            RenderingParameters* rendering;
            e.subsystem(rendering);

            if(ImGui::BeginTabBar(""))
            {
                if(ImGui::BeginTabItem("Render"))
                {
                    ImGui::Checkbox("Render UI", &rendering->render_ui);
                    ImGui::Checkbox("Render HUD", &rendering->render_hud);
                    ImGui::Text("Debug");
                    ImGui::Checkbox(
                        "Clear before draw", &rendering->debug_clear);
                    ImGui::Checkbox(
                        "Show debug markers", &rendering->debug_markers);
                    ImGui::Checkbox("Render fog", &rendering->render_fog);
                    ImGui::Checkbox(
                        "Render reflections", &rendering->render_reflection);
                    ImGui::Checkbox("Only diffuse", &rendering->only_diffuse);
                    ImGui::Checkbox("Only normals", &rendering->only_normals);
                    ImGui::Checkbox(
                        "Only normal maps", &rendering->only_normalmaps);
                    ImGui::Checkbox(
                        "Only reflections", &rendering->only_reflections);
                    ImGui::Checkbox(
                        "Only aux channels", &rendering->only_aux_channels);
                    ImGui::Text("Texture pack");
                    ImGui::Checkbox("Parallax", &rendering->parallax);
                    ImGui::Checkbox("Model normal maps", &rendering->model_normals);
                    ImGui::Checkbox("Lush plants", &rendering->lush_plants);
                    ImGui::Checkbox("Grass blades", &rendering->grass);
                    ImGui::SliderFloat("Grass distance", &rendering->grass_distance, 2.f, 16.f);
                    ImGui::SliderFloat("Grass density", &rendering->grass_density, .1f, 1.f);
                    ImGui::SliderFloat("Grass height", &rendering->grass_height, .02f, .3f);
                    ImGui::SliderFloat("Wind", &rendering->wind, 0.f, 3.f);
                    ImGui::Checkbox("Tessellate models", &rendering->tessellation);
                    ImGui::Checkbox("Model height maps", &rendering->model_relief);
                    ImGui::SliderFloat("Tessellated edge, px", &rendering->tessellation_edge, 2.f, 40.f);
                    ImGui::Checkbox("Subsurface scattering", &rendering->skin);
                    ImGui::Text("Shadows");
                    ImGui::Checkbox("Cascaded shadows", &rendering->shadows);
                    {
                        int res     = static_cast<int>(rendering->shadow_resolution);
                        int cascade = static_cast<int>(rendering->shadow_cascades);
                        if(ImGui::SliderInt("Tile size", &res, 512, 4096))
                            rendering->shadow_resolution =
                                static_cast<libc_types::u32>(res / 256 * 256);
                        if(ImGui::SliderInt("Cascades", &cascade, 1, 3))
                            rendering->shadow_cascades =
                                static_cast<libc_types::u32>(cascade);
                    }
                    ImGui::SliderFloat(
                        "Shadow distance", &rendering->shadow_distance, 10.f, 200.f);
                    ImGui::SliderFloat(
                        "Cascade split", &rendering->shadow_split, 0.f, 1.f);
                    ImGui::Checkbox("Ambient occlusion", &rendering->ssao);
                    ImGui::SliderFloat("AO radius", &rendering->ssao_radius, .05f, 2.f);
                    ImGui::SliderFloat("AO strength", &rendering->ssao_strength, .25f, 4.f);
                    ImGui::Text("BSP-specific");
                    ImGui::Checkbox(
                        "Render lightmaps", &rendering->render_lightmaps);
                    ImGui::Checkbox(
                        "Only lightmaps", &rendering->only_lightmaps);
                    ImGui::Checkbox("Only micro map", &rendering->only_micro);
                    ImGui::Text("Model-specific");
                    ImGui::Checkbox(
                        "Render scenery", &rendering->render_scenery);
                    ImGui::Checkbox(
                        "Render transparent", &rendering->render_transparent);
                    ImGui::Checkbox(
                        "Scripted placements (reloads map)",
                        &rendering->show_scripted_placements);
                    ImGui::Checkbox(
                        "Enhanced legacy renderer",
                        &rendering->legacy_enhanced);
                    ImGui::Checkbox("Only detail map", &rendering->only_detail);
                    ImGui::Checkbox(
                        "Only multipurpose", &rendering->only_multipurpose);
                    ImGui::Checkbox(
                        "Only multipurpose2", &rendering->only_multipurpose2);
                    ImGui::Checkbox(
                        "Vertex skinning", &rendering->render_model_bones);
                    ImGui::Checkbox(
                        "Color changing", &rendering->color_changing);
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Clusters"))
                {
                    ImGui::Checkbox(
                        "Show clusters", &rendering->debug_clusters);
                    ImGui::Checkbox("Show portals", &rendering->debug_portals);
                    ImGui::Checkbox(
                        "Update occlusion", &rendering->occluder_update);
                    if(ImGui::BeginListBox("Clusters"))
                    {
                        for(auto bsp : bsps)
                        {
                            auto* bsp_ref =
                                e.template get<BspReference>(bsp.id());
                            // auto& bsp_ = bsp_cache->predict(bsp_ref->bsp);
                            auto name = fmt::format(
                                "{} cluster={}",
                                stl_types::str::fmt::pointerify(bsp_ref),
                                bsp_ref->cluster_idx);
                            ImGui::Checkbox(
                                name.c_str(),
                                &e.template get<Visibility>(bsp.id())
                                     ->visibility());
                        }
                        ImGui::EndListBox();
                    }
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Trigger volumes"))
                {
                    ImGui::Checkbox(
                        "Show trigger volumes", &rendering->debug_triggers);
                    for(auto trigger : triggers)
                    {
                        auto t = e.template ref<Proxy>(trigger.id());

                        DebugDraw&     draw = t.template get<DebugDraw>();
                        TriggerVolume& trig = t.template get<TriggerVolume>();

                        ImGui::Checkbox(
                            trig.trigger_volume->name.str().data(),
                            &draw.selected);
                    }
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Camera"))
                {
                    BlamResources*         resources;
                    PostProcessParameters* postprocess;
                    e.subsystem(postprocess);
                    e.subsystem(resources);

                    /* Find primary (seat_idx==0) PlayerCamera */
                    PlayerCamera* primary_cam = nullptr;
                    u32           num_cameras = 0;
                    for(auto ent :
                        e.template select<PlayerCamera, PlayerInfo>())
                    {
                        auto [cam, info] = ent.components();
                        ++num_cameras;
                        if(info.seat_idx == m_selected_camera)
                            primary_cam = &cam;
                    }

                    ImGui::Text("Camera properties");
                    {
                        auto label =
                            fmt::format("Player {}", m_selected_camera);
                        if(ImGui::BeginCombo("Selected camera", label.c_str()))
                        {
                            for(auto i : range<>(num_cameras))
                            {
                                auto opt = fmt::format("Player {}", i);
                                if(ImGui::Selectable(opt.c_str()))
                                    m_selected_camera = i;
                            }
                            ImGui::EndCombo();
                        }
                    }
                    ImGui::Columns(2);
                    ImGui::Text("Position");
                    ImGui::NextColumn();
                    if(primary_cam)
                    {
                        ImGui::Text(
                            "vec3(%f, %f, %f)",
                            primary_cam->camera.position[0],
                            primary_cam->camera.position[1],
                            primary_cam->camera.position[2]);
                        ImGui::Text("Aspect: %f", primary_cam->camera.aspect);
                        ImGui::SliderFloat(
                            "Draw distance",
                            &rendering->draw_distance,
                            1.f,
                            5000.f);
                        ImGui::SliderFloat(
                            "FOV",
                            &primary_cam->camera.fieldOfView,
                            10.f,
                            120.f);
                    }
                    ImGui::Checkbox("Forge overlay", &postprocess->forge_overlay);
                    ImGui::SliderFloat("Gamma", &postprocess->gamma, 0.1, 5.0);
                    ImGui::SliderFloat(
                        "Exposure", &postprocess->exposure, -10.f, 10.f);
                    ImGui::InputFloat(
                        "Blur", &postprocess->blur, 0.00001f, 0.0001f);
                    ImGui::InputFloat(
                        "Camo scale", &postprocess->camo_scale, 0.01f, 0.1f);
                    ImGui::Checkbox("Bloom (Halo 3)", &postprocess->bloom);
                    ImGui::SliderFloat4(
                        "RGB decomp",
                        reinterpret_cast<f32*>(&postprocess->rgb_comp),
                        -0.01f,
                        0.01f);
                    ImGui::SliderFloat(
                        "Texture resolution", &rendering->tex_res, -20.f, 20.f);
                    ImGui::SliderInt(
                        "Texture resolution (load)",
                        reinterpret_cast<i32*>(&rendering->mipmap_bias),
                        0,
                        4);
                    ImGui::SliderInt(
                        "Model detail cap (0 = full)",
                        reinterpret_cast<i32*>(&rendering->lod_cap),
                        0,
                        4);
                    if(ImGui::Checkbox("Doom mode", &postprocess->doom_mode))
                        postprocess->scale =
                            postprocess->doom_mode ? 0.25f : 1.f;
                    ImGui::Text(
                        "Offscreen size: %ix%i",
                        resources->offscreen_size.x,
                        resources->offscreen_size.y);
                    if(ImGui::Button("Reload shaders from disk"))
                    {
                        create_shaders(e.unconstrained_container());
                    }
                    ImGui::Columns();
                    ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Sound"))
                {
                    auto* sound_bus = e.template service<comp_app::EventBus<SoundEvent>>();
                    BlamFiles<halo_version>& files = e.template subsystem<BlamFiles<halo_version>>();
                    SoundPreferences* pref;
                    e.subsystem(pref);
                    ImGui::SliderFloat(
                        "Master volume", &pref->master_volume, 0.f, 1.f);
                    ImGui::Checkbox("Play cut dialogue lines", &pref->cut_lines);
                    if(ImGui::BeginCombo("Sound", sound_tester.selected
                            ? sound_tester.selected : ""))
                    {
                        for(auto snd : sound_tester.sounds)
                            if(ImGui::Selectable(snd))
                                sound_tester.selected = snd;
                        ImGui::EndCombo();
                    }
                    ImGui::InputFloat3("Position", &sound_tester.position.x);
                    ImGui::Columns(2);
                    ImGui::Checkbox("Relative", &sound_tester.relative);
                    while(ImGui::Button("Play"))
                    {
                        if(!sound_tester.selected || !sound_bus)
                            break;
                        SoundEvent ev {.type = SoundEvent::play_sound};
                        PlaySoundEvent play{
                            .sound_tag = &(*m_index.find(sound_tester.selected)),
                            .position  = sound_tester.position,
                            .relative  = sound_tester.relative,
                        };
                        sound_bus->inject(ev, &play);
                        break;
                    }
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }

    // blam::map_container<V> const* m_map{nullptr};

    std::map<std::string_view, bool> m_bsps;
    u32                              m_selected_camera{0};
    blam::tag_index_view<halo_version> m_index;
    struct
    {
        std::vector<const char*> sounds{};
        const char*              selected{};
        Vecf3                    position{};
        bool                     relative{};
    } sound_tester;
};
