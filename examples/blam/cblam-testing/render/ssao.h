#pragma once

#include "../caching/resource_creation.h"
#include "../data.h"

#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_rendertarget.h>

namespace blam_render {

using typing::geometry::size_3d;
using typing::vector_types::Veci2;

/*! Occlusion of the opaque world from its depth and the normal buffer
 * (BlamResources::normal), multiplied into the scene; drawn after the opaque
 * pass, before the sky and transparents, by every game's renderer */
struct ssao_pass_t
{
    struct view_t
    {
        Matf4 camera;
        Vecf3 eye;
    };

    /* `quad` is any vertex array: the full-screen triangle needs no inputs */
    void draw(
        gfx::api&                                   api,
        BlamResources const&                        resources,
        std::shared_ptr<gfx::vertex_array_t> const& quad,
        RenderingParameters const&                  params,
        view_t const&                               view)
    {
        using stage_t = typing::graphics::ShaderStage;
        if(!params.ssao || !resources.normal)
            return;
        auto _ = api.debug().scope("SSAO");

        if(!m_program)
        {
            create_program(api, shader_pair_t{.vertex_file = "h3_quad", .fragment_file = "ssao", .shader = m_program});
            create_program(
                api, shader_pair_t{.vertex_file = "h3_quad", .fragment_file = "ssao_composite", .shader = m_composite});
            m_rt  = api.alloc_rendertarget();
            m_tex = api.alloc_texture(gfx::textures::d2, resources.color->m_format, 1);
            m_rt->alloc();
            m_sampler = m_tex->sampler();
            m_sampler->alloc();
            m_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        }
        /* The scene's targets are remade on a resize; sample the ones there now */
        if(m_depth_source != resources.depth.get() || m_normal_source != resources.normal.get())
        {
            m_depth_sampler = resources.depth->sampler();
            m_depth_sampler->alloc();
            m_depth_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
            m_normal_sampler = resources.normal->sampler();
            m_normal_sampler->alloc();
            m_normal_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
            m_depth_source  = resources.depth.get();
            m_normal_source = resources.normal.get();
        }
        auto const  full = resources.offscreen_size;
        Veci2 const size(std::max(1, full.x / 2), std::max(1, full.y / 2));
        if(size != m_size)
        {
            m_tex->alloc(size_3d<u32>{static_cast<u32>(size.x), static_cast<u32>(size.y)});
            m_rt->attach(gfx::render_targets::attachment::color, *m_tex, 0);
            m_rt->resize({0, 0, size.x, size.y});
            m_size = size;
        }

        Matf4 const inverse_camera = glm::inverse(view.camera);
        Vecf4 const quad_rect{1.f, 1.f, 0.f, 0.f};
        Vecf2 const strength{params.ssao_radius, params.ssao_strength};
        Vecf2 const ao_texel{1.f / size.x, 1.f / size.y};
        i32         zero_to_one = 0;
#if GLEAM_MAX_VERSION >= 0x450
        zero_to_one = api.feature_info().program.dsa ? 1 : 0;
#endif
        auto quad_v = gfx::make_uniform_list(
            stage_t::Vertex, gfx::uniform_pair<Vecf4 const>{{"quad_rect"}, semantic::SpanOne<const Vecf4>(quad_rect)});
        auto const call = gfx::draw_command::call_spec_t{.indexed = false, .mode = gfx::drawing::primitive::triangle};

        auto ao_res = api.submit(
            {
                .program       = m_program,
                .vertices      = quad,
                .render_target = m_rt,
                .call          = call,
                .data          = {{.arrays = {.count = 3}}},
            },
            quad_v,
            gfx::make_uniform_list(
                stage_t::Fragment,
                gfx::uniform_pair<Matf4 const>{{"inverse_camera"}, semantic::SpanOne<const Matf4>(inverse_camera)},
                gfx::uniform_pair<Matf4 const>{{"camera"}, semantic::SpanOne<const Matf4>(view.camera)},
                gfx::uniform_pair<Vecf3 const>{{"eye"}, semantic::SpanOne<const Vecf3>(view.eye)},
                gfx::uniform_pair<const i32>{{"depth_zero_to_one"}, semantic::SpanOne<const i32>(zero_to_one)},
                gfx::uniform_pair<Vecf2 const>{{"params"}, semantic::SpanOne<const Vecf2>(strength)}),
            gfx::make_sampler_list(
                gfx::sampler_definition_t{stage_t::Fragment, {"scene_depth", 0}, m_depth_sampler},
                gfx::sampler_definition_t{stage_t::Fragment, {"scene_normal", 1}, m_normal_sampler}),
            gfx::view_state{.view = typing::vector_types::Veci4{0, 0, size.x, size.y}});
        if(ao_res.has_value())
            return;

        api.submit(
            {
                .program       = m_composite,
                .vertices      = quad,
                .render_target = resources.offscreen,
                .call          = call,
                .data          = {{.arrays = {.count = 3}}},
            },
            quad_v,
            gfx::make_uniform_list(
                stage_t::Fragment, gfx::uniform_pair<Vecf2 const>{{"ao_texel"}, semantic::SpanOne<const Vecf2>(ao_texel)}),
            gfx::make_sampler_list(gfx::sampler_definition_t{stage_t::Fragment, {"ao_map", 0}, m_sampler}),
            gfx::view_state{.view = typing::vector_types::Veci4{0, 0, full.x, full.y}},
            gfx::blend_state{.multiply = true});
    }

  private:
    std::shared_ptr<gfx::program_t>      m_program, m_composite;
    std::shared_ptr<gfx::rendertarget_t> m_rt;
    std::shared_ptr<gfx::texture_2d_t>   m_tex;
    std::shared_ptr<gfx::sampler_t>      m_sampler, m_depth_sampler, m_normal_sampler;
    Veci2                                m_size{};
    void const*                          m_depth_source{nullptr};
    void const*                          m_normal_source{nullptr};
};

} // namespace blam_render
