#pragma once

#include "data.h"
#include "selected_version.h"

#include <blam/volta/blam_scenario.h>

#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_system.h>
#include <peripherals/libc/types.h>

using namespace libc_types::size_literals;

constexpr bool lowspec_hardware = compile_info::platform::is_32bit;

struct legacy_memory_budget
{
    static constexpr auto bsp_buffer         = 10_MB;
    static constexpr auto bsp_elements       = 2_MB;
    static constexpr auto mesh_buffer        = 5_MB;
    static constexpr auto mesh_elements      = 5_MB;
    static constexpr auto matrix_buffer      = 5_MB;
    static constexpr auto material_buffer    = 5_MB;
    static constexpr auto transparent_buffer = 5_MB;
    static constexpr auto bone_buffer        = 1_MB;
    static constexpr auto debug_buffer       = 5_MB;

    static constexpr auto grand_total = bsp_buffer + bsp_elements +
                                        mesh_buffer + mesh_elements +
                                        matrix_buffer + material_buffer;
};

struct modern_memory_budget
{
    static constexpr auto bsp_buffer         = 48_MB;
    static constexpr auto bsp_elements       = 16_MB;
    static constexpr auto mesh_buffer        = 48_MB;
    static constexpr auto mesh_elements      = 16_MB;
    static constexpr auto matrix_buffer      = 8_MB;
    static constexpr auto material_buffer    = 16_MB;
    static constexpr auto transparent_buffer = 16_MB;
    static constexpr auto bone_buffer        = 4_MB;
    static constexpr auto debug_buffer       = 8_MB;

    static constexpr auto grand_total = bsp_buffer + bsp_elements +
                                        mesh_buffer + mesh_elements +
                                        matrix_buffer + material_buffer;
};

struct shader_pair_t
{
    std::string_view                 vertex_file;
    std::string_view                 fragment_file;
    std::shared_ptr<gfx::program_t>& shader;
};

using memory_budget = std::
    conditional_t<lowspec_hardware, legacy_memory_budget, modern_memory_budget>;

/* Without hardware BCn, BC1-3 are decoded into the RGBA8 bucket and the
 * uber shader drops its four BC samplers */
inline bool decodes_bc(gfx::api& api)
{
#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
    auto const& tex = api.feature_info().texture.tex;
    return !tex.ext.s3tc && !tex.angle.s3tc;
#else
    (void)api;
    return false;
#endif
}

/* The mirror and SSR samplers (bindings 18-20) fit beside the uber shader's
 * own (16 with BC, 12 without); the fragment limit, not the combined one, is
 * what a link checks */
inline bool screen_samplers(gfx::api& api)
{
    auto const& tex   = api.limits().textures;
    auto const  units = tex.fragment_units ? tex.fragment_units : tex.texture_units;
    return units > 20 || (decodes_bc(api) && units >= 16);
}

void create_resources(compo::EntityContainer& e, rq::runtime_queue* background_worker);
void create_shaders(compo::EntityContainer& e);
void set_resource_labels(compo::EntityContainer& e);
void create_camera(
    compo::EntityContainer&                                          e,
    const semantic::Span<const blam::scn::player_starting_location>& spawns);
void create_program(gfx::api& api, shader_pair_t&& shader_info);

void setup_config(compo::EntityContainer& e, bool map_selected);
/* Writes the menu's settings into config.json, keeping the rest */
void save_settings(compo::EntityContainer& e);

/* network.gateway from config.json, used when --gateway is not given */
std::string saved_gateway();

/*! config.json's HDR setting, read before the window is made: whether to ask
 *  for an HDR surface, and how far past SDR white highlights may go */
struct hdr_setting_t
{
    bool            enabled{false};
    libc_types::f32 headroom{4.f};
    bool            test_pattern{false};
    libc_types::f32 highlights{0.f};
    libc_types::f32 sky{2.f};
    libc_types::f32 flares{3.f};
    libc_types::f32 effects{2.f};
};
hdr_setting_t hdr_setting();
/*! config.json's choice of the GL ES 2 renderer, read before the GL context is made */
bool legacy_renderer_setting();
