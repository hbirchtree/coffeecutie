#pragma once

#include <coffee/core/debug/formatting.h>
#include <coffee/core/files/cfiles.h>

#include "graphics_api.h"
#include "render/materials.h"
#include "caching/resource_creation.h"

template<size_t N>
static void create_shaders(
    gfx::api& api, std::array<shader_pair_t, N>&& shaders)
{
    using namespace std::string_view_literals;
    using platform::url::constructors::MkUrl;
    using semantic::RSCA;

    auto version = api.api_version();
    if(api.api_type() == gfx::api_type_t::core)
    {
        /* Lower version to known versions */
        if(version == std::make_tuple(4u, 4u) ||
           version == std::make_tuple(4u, 5u))
            version = std::make_tuple(4u, 3u);
        else if(version == std::make_tuple(4u, 2u))
            version = std::make_tuple(4u, 1u);
        else if(version == std::make_tuple(4u, 0u))
            version = std::make_tuple(3u, 3u);
    }

    std::string variant = fmt::format(
        "{}{}{}0",
        api.api_type() == gfx::api_type_t::core ? "core" : "es",
        std::get<0>(version),
        std::get<1>(version));

    if(variant == "es200")
        variant = "es100";

    if(variant.empty())
        Throw(std::runtime_error("no shader variant selected, good night"));
    else
        Coffee::cDebug("Selected shader variant {}", variant);

    /* Uniform block arrays shrink to what the GPU's blocks hold */
    gfx::shader_t::constants_t constants;
    auto const block_size = static_cast<libc_types::u32>(api.limits().buffers.ubo_size);
    if(auto n = materials::block_instances(block_size); n < 128)
        constants["SPIRV_CROSS_CONSTANT_ID_0"] = std::to_string(n);
    if(auto n = materials::ui_instances(block_size); n < 512)
        constants["SPIRV_CROSS_CONSTANT_ID_1"] = std::to_string(n);
    if(!screen_samplers(api))
        constants["SPIRV_CROSS_CONSTANT_ID_2"] = "false";
    if(decodes_bc(api))
        constants["SPIRV_CROSS_CONSTANT_ID_3"] = "false";
    if(api.workarounds().bugs.adreno_3xx)
        constants["SPIRV_CROSS_CONSTANT_ID_4"] = "false";
    if(etc2_on_bc_units(api))
        constants["SPIRV_CROSS_CONSTANT_ID_5"] = "true";
    if(!all_game_samplers(api))
        constants["SPIRV_CROSS_CONSTANT_ID_6"] = "false";
    if(api.api_type() == gfx::api_type_t::es && api.feature_info().draw.clip_distance)
        constants["GLW_CLIP_DISTANCE"] = "1";

    for(shader_pair_t& shader : shaders)
    {
        using Coffee::Resource;
        if(shader.shader)
        {
            shader.shader->dealloc();
        }

        auto vertex_url = MkUrl(
            fmt::format("shaders/{0}.{1}.vert", shader.vertex_file, variant),
            RSCA::AssetFile);
        auto fragment_url = MkUrl(
            fmt::format("shaders/{0}.{1}.frag", shader.fragment_file, variant),
            RSCA::AssetFile);

        auto pipeline = shader.shader ? shader.shader : api.alloc_program();
        pipeline->add(
            gfx::program_t::stage_t::Vertex,
            api.alloc_shader(Resource(vertex_url).data(), constants));
        auto fragment = api.alloc_shader(Resource(fragment_url).data(), constants);
        if(!screen_samplers(api))
            fragment->m_unused_samplers = {
                "mirror_map"sv, "ssr_color"sv, "ssr_depth"sv, "gel_map"sv, "parallax_maps"sv};
        pipeline->add(gfx::program_t::stage_t::Fragment, fragment);
        if(!shader.tessellation_file.empty())
            for(auto const& [stage, extension] :
                {std::pair(gfx::program_t::stage_t::TessControl, "tesc"sv),
                 std::pair(gfx::program_t::stage_t::TessEval, "tese"sv)})
            {
                auto url = MkUrl(
                    fmt::format("shaders/{0}.{1}.{2}", shader.tessellation_file, variant, extension),
                    RSCA::AssetFile);
                pipeline->add(stage, api.alloc_shader(Resource(url).data(), constants));
            }
        if(auto res = pipeline->compile(); res.has_error())
        {
            auto [msg] = res.error();
            Coffee::cFatal("Failed to compile shader: {0}", msg);
        }
        shader.shader = pipeline;
    }
}
