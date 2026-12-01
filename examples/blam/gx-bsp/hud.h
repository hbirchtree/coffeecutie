#pragma once

/* The HUD over the 3D view: for now the held weapon's crosshair, laid out in
 * Halo's 480-line HUD space and drawn additively, as its colours have no
 * alpha */

#include <coffee/gexxo/gexxo_api.h>
#include <coffee/graphics/apis/gexxo/rhi.h>
#include <coffee/graphics/apis/gexxo/rhi_draw.h>

#include <glm/glm.hpp>
#include <gsl/span>

#include "sprites.h"

#include <algorithm>
#include <array>
#include <memory>
#include <vector>

namespace gx_hud {

using libc_types::f32;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;

/* One crosshair overlay, centre-anchored */
struct reticle_t
{
    u32       frame{0};    // in the effects library's frames
    glm::vec2 size{0.f};   // HUD pixels, scale applied
    glm::vec2 offset{0.f}; // from the centre, HUD pixels
    glm::vec3 color{1.f};
    /* A meter: texels whose alpha is under `fill` take `color`, the rest
     * `empty`; negative draws the bitmap whole */
    f32       fill{-1.f};
    glm::vec3 empty{0.f};
};

class hud_t
{
  public:
    /* max_quads: how many it can draw a frame */
    void begin(gexxo::api& gfx, u16 max_quads = 8)
    {
        using namespace gexxo;
        using stage_t = program_t::stage_t;

        m_gfx = &gfx;
        m_max = max_quads;
        m_vbo = gfx.alloc_buffer(buffers::vertex, semantic::RSCA::ReadWrite);
        m_ebo = gfx.alloc_buffer(buffers::element, semantic::RSCA::ReadOnly);
        m_vbo->commit(max_quads * 4 * sizeof(vertex));
        std::vector<u16> indices(max_quads * 6u);
        for(u16 q = 0; q < max_quads; q++)
            for(u16 i = 0; i < 6; i++)
                indices[q * 6 + i] =
                    q * 4 + std::array<u16, 6>{0, 1, 2, 0, 2, 3}[i];
        m_ebo->commit(gsl::span<u16 const>(indices.data(), indices.size()));
        m_vao = gfx.alloc_vertex_array();
        m_vao->add({
            .index = 0,
            .role  = vertex_attribute::position,
            .value = {.offset = 0, .stride = sizeof(vertex), .count = 2},
        });
        m_vao->add({
            .index = 1,
            .role  = vertex_attribute::color0,
            .value =
                {.offset = offsetof(vertex, r),
                 .stride = sizeof(vertex),
                 .count  = 4,
                 .type   = semantic::type_t::u8},
        });
        m_vao->add({
            .index = 2,
            .role  = vertex_attribute::texcoord0,
            .value =
                {.offset = offsetof(vertex, u),
                 .stride = sizeof(vertex),
                 .count  = 2},
        });
        m_vao->set_buffer(buffers::vertex, m_vbo, 0);
        m_vao->set_buffer(buffers::element, m_ebo);

        m_program           = gfx.alloc_program();
        m_program->channels = {program_t::channel_t{
            .diffuse_src = program_t::channel_t::src_vertex}};
        m_program->stages   = {stage_t{
              .stage    = stage_t::stage0,
              .op       = stage_t::modulate,
              .texcoord = stage_t::texcoord0,
              .texmap   = stage_t::texmap0}};

        /* Meters: a mask of the texels under the fill (konst 0), the empty
         * colour (konst 1) or the vertex colour by it, then the bitmap's */
        stage_t mask{
            .stage    = stage_t::stage0,
            .op       = stage_t::custom,
            .texcoord = stage_t::texcoord0,
            .texmap   = stage_t::texmap0};
        mask.color_combiner = {
            GX_CC_KONST, GX_CC_TEXA, GX_CC_ONE, GX_CC_ZERO, GX_TEV_COMP_RGB8_GT};
        mask.alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA};
        mask.konst_color    = GX_TEV_KCSEL_K0;
        stage_t tint{.stage = stage_t::stage1, .op = stage_t::custom};
        tint.color_combiner = {
            GX_CC_KONST, GX_CC_RASC, GX_CC_CPREV, GX_CC_ZERO};
        tint.konst_color    = GX_TEV_KCSEL_K1;
        stage_t shape{
            .stage    = stage_t::stage2,
            .op       = stage_t::custom,
            .texcoord = stage_t::texcoord0,
            .texmap   = stage_t::texmap0};
        shape.color_combiner = {
            GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXC, GX_CC_ZERO};
        m_meter           = gfx.alloc_program();
        m_meter->channels = m_program->channels;
        m_meter->stages   = {mask, tint, shape};
    }

    /* width, height: the framebuffer in pixels */
    void draw(
        gsl::span<reticle_t const>           reticles,
        gsl::span<gx_sprites::frame_t const> frames,
        f32                                  width,
        f32                                  height)
    {
        if(!m_gfx || height <= 0.f)
            return;
        f32 const       scale = height / 480.f;
        glm::vec2 const centre{width * .5f, height * .5f};
        std::vector<std::shared_ptr<gexxo::texture_t>> textures(m_max);
        m_fill.assign(m_max, -1.f);
        m_empty.assign(m_max, glm::vec3(0.f));
        u16                                                      q = 0;
        for(auto const& r : reticles)
        {
            if(q >= m_max || r.frame >= frames.size() ||
               !frames[r.frame].texture)
                continue;
            auto const&     f  = frames[r.frame];
            glm::vec2 const at = centre + r.offset * scale;
            glm::vec2 const lo = at - r.size * scale * .5f;
            glm::vec2 const hi = at + r.size * scale * .5f;
            quad(q, lo, hi, f.uv, r.color, width, height);
            m_fill[q] = r.fill;
            m_empty[q] = r.empty;
            textures[q++] = f.texture;
        }
        if(!q)
            return;
        m_vbo->unmap();
        for(u16 i = 0; i < q; i++)
            submit(i, textures[i]);
    }

  private:
    struct vertex
    {
        f32 x, y;
        u8  r, g, b, a;
        f32 u, v;
    };

    void quad(
        u16              q,
        glm::vec2        lo,
        glm::vec2        hi,
        glm::vec4 const& uv,
        glm::vec3 const& color,
        f32              w,
        f32              h)
    {
        auto v = m_vbo->map<vertex>(q * 4 * sizeof(vertex), 4 * sizeof(vertex));
        auto const nx = [w](f32 x) { return x / w * 2.f - 1.f; };
        auto const ny = [h](f32 y) { return 1.f - y / h * 2.f; };
        auto const c  = [](f32 x) {
            return static_cast<u8>(std::clamp(x, 0.f, 1.f) * 255.f);
        };
        u8 const r = c(color.r), g = c(color.g), b = c(color.b);
        v[0] = {nx(lo.x), ny(lo.y), r, g, b, 255, uv.x, uv.y};
        v[1] = {nx(hi.x), ny(lo.y), r, g, b, 255, uv.z, uv.y};
        v[2] = {nx(hi.x), ny(hi.y), r, g, b, 255, uv.z, uv.w};
        v[3] = {nx(lo.x), ny(hi.y), r, g, b, 255, uv.x, uv.w};
    }

    void submit(u16 q, std::shared_ptr<gexxo::texture_t> texture)
    {
        bool const          meter = m_fill[q] >= 0.f;
        gexxo::draw_command cmd{
            .call     = {.indexed = true, .instanced = true},
            .data     = {.elements = {.count = 6, .offset = q * 6u}},
            .program  = meter ? m_meter : m_program,
            .vertices = m_vao,
            .textures = {{.texture = std::move(texture)}},
        };
        cmd.data.instances.count = 1;
        if(meter)
        {
            // Strictly greater than the texel's alpha: lit up to and at it
            f32 const fill = std::min(m_fill[q] + 1.f / 255.f, 1.f);
            cmd.konst_colors[0] = glm::vec4(fill);
            cmd.konst_colors[1] = glm::vec4(m_empty[q], 1.f);
        }
        m_gfx->submit(
            cmd,
            gexxo::blend_state{.additive = true},
            gexxo::depth_state{.test = false, .write = false});
    }

    gexxo::api*                            m_gfx{nullptr};
    u16                                    m_max{0};
    std::shared_ptr<gexxo::buffer_t>       m_vbo, m_ebo;
    std::shared_ptr<gexxo::vertex_array_t> m_vao;
    std::shared_ptr<gexxo::program_t>      m_program, m_meter;
    std::vector<f32>                       m_fill;
    std::vector<glm::vec3>                 m_empty;
};

} // namespace gx_hud
