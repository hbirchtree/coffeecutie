#pragma once

#include "data.h"
#include "selected_version.h"

#include <blam/volta/blam_scenario.h>

#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_system.h>
#include <peripherals/libc/types.h>

using namespace libc_types::size_literals;

constexpr bool lowspec_hardware = compile_info::platform::is_32bit;

struct memory_budget_t
{
    size_t bsp_buffer{};
    size_t bsp_elements{};
    size_t mesh_buffer{};
    size_t mesh_elements{};
    size_t matrix_buffer{};
    size_t material_buffer{};
    size_t transparent_buffer{};
    size_t bone_buffer{};
    size_t debug_buffer{};

    auto grand_total() const
    {
        return bsp_buffer + bsp_elements + mesh_buffer + mesh_elements +
            matrix_buffer + material_buffer;
    }
};

constexpr auto legacy_memory_budget = memory_budget_t{
    .bsp_buffer = 10_MB,
    .bsp_elements = 2_MB,
    .mesh_buffer = 5_MB,
    .mesh_elements = 5_MB,
    .matrix_buffer = 5_MB,
    .material_buffer = 5_MB,
    .transparent_buffer = 5_MB,
    .bone_buffer = 1_MB,
    .debug_buffer = 5_MB,
};

constexpr auto modern_memory_budget = memory_budget_t{
    .bsp_buffer = 48_MB,
    .bsp_elements = 16_MB,
    .mesh_buffer = 48_MB,
    .mesh_elements = 16_MB,
    .matrix_buffer = 8_MB,
    .material_buffer = 16_MB,
    .transparent_buffer = 16_MB,
    .bone_buffer = 4_MB,
    .debug_buffer = 8_MB,
};

inline memory_budget_t memory_budget(gfx::workarounds const& workarounds)
{
    return workarounds.buffer.lowmem ? legacy_memory_budget : modern_memory_budget;
}

struct shader_pair_t
{
    std::string_view                 vertex_file;
    std::string_view                 fragment_file;
    std::shared_ptr<gfx::program_t>& shader;
    std::string_view                 tessellation_file{}; /*!< .tesc and .tese between the two */
};

/*! Models can be drawn as patches: the full shaders, and a unit for the
 *  height maps past the others' */
inline bool tessellates(gfx::api& api)
{
    return api.feature_info().draw.tessellation && api.limits().textures.fragment_units >= 24;
}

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

/* Without hardware BCn the uber shader's BC1 and BC3 units carry ETC2 */
inline bool etc2_on_bc_units(gfx::api& api)
{
    auto const& tex = api.feature_info().texture.tex;
    return tex.gl.etc2 && !tex.ext.s3tc && !tex.angle.s3tc;
}

/* The screen samplers (bindings 18-22) fit beside the uber shader's own (16
 * with BC, 12 without); ETC2 in BC's place takes 15, which leaves room only
 * on large GPUs. The fragment limit, not the combined one, is what a link
 * checks */
inline bool screen_samplers(gfx::api& api)
{
    auto const& tex   = api.limits().textures;
    auto const  units = tex.fragment_units ? tex.fragment_units : tex.texture_units;
    if(etc2_on_bc_units(api))
        return units > 20;
    return units > 20 || (decodes_bc(api) && units >= 16);
}

/* Halo 2/3's every sampler fits (up to binding 22); where not, their
 * shaders drop the extras by spec constant 6 */
inline bool all_game_samplers(gfx::api& api)
{
    auto const& tex = api.limits().textures;
    return (tex.fragment_units ? tex.fragment_units : tex.texture_units) >= 24;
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
