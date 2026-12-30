#include "gx/quads.h"

#include <coffee/graphics/apis/gexxo/rhi_draw.h>

namespace gx {
namespace {

using stage_t   = gexxo::program_t::stage_t;
using channel_t = gexxo::program_t::channel_t;

constexpr u8 swap_tables[] = {GX_TEV_SWAP0, GX_TEV_SWAP1, GX_TEV_SWAP3};

stage_t textured(stage_t::id_t id)
{
    return {
        .stage = id, .op = stage_t::custom, .texcoord = stage_t::texcoord0, .texmap = stage_t::texmap0};
}

} // namespace

quads_t::quads_t(gexxo::api& api)
    : m_api(api)
{
    using gexxo::vertex_attribute;
    m_buffer = api.alloc_buffer(gexxo::buffers::vertex, semantic::RSCA::ReadWrite);
    m_array  = api.alloc_vertex_array();
    m_array->add({
        .index = 0,
        .role  = vertex_attribute::position,
        .value = {.offset = offsetof(vertex_t, position), .stride = sizeof(vertex_t), .count = 3},
    });
    m_array->add({
        .index = 1,
        .role  = vertex_attribute::color0,
        .value =
            {.offset = offsetof(vertex_t, color),
             .stride = sizeof(vertex_t),
             .count  = 4,
             .type   = semantic::type_t::u8},
    });
    m_array->add({
        .index = 2,
        .role  = vertex_attribute::texcoord0,
        .value = {.offset = offsetof(vertex_t, tex), .stride = sizeof(vertex_t), .count = 2},
    });
    m_array->set_buffer(gexxo::buffers::vertex, m_buffer, 0);
}

void quads_t::load_swap_tables()
{
    GX_SetTevSwapModeTable(swap_tables[intensity_alpha], GX_CH_ALPHA, GX_CH_ALPHA, GX_CH_ALPHA, GX_CH_RED);
    GX_SetTevSwapModeTable(swap_tables[green_alpha], GX_CH_RED, GX_CH_GREEN, GX_CH_BLUE, GX_CH_GREEN);
}

std::shared_ptr<gexxo::program_t> const& quads_t::program(kind_t kind, gexxo::texture_t const* texture)
{
    swap_t swap = as_is;
    if(texture && kind != meter && kind != text && kind != coverage)
    {
        bool const no_alpha = texture->m_gxfmt == GX_TF_CMPR || texture->m_gxfmt == GX_TF_RGB565;
        if(texture->m_gxfmt == GX_TF_IA8)
            swap = intensity_alpha;
        else if((no_alpha && kind == alpha) || kind == darken || kind == clear_of)
            swap = green_alpha;
    }
    auto& out = m_programs[kind][swap];
    if(out)
        return out;
    out           = m_api.alloc_program();
    out->channels = {{.diffuse_src = channel_t::src_vertex}};
    stage_t first = textured(stage_t::stage0);
    first.tex_swap       = swap_tables[swap];
    first.color_combiner = {GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO};
    first.alpha_combiner = {GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA, GX_CA_ZERO};
    switch(kind)
    {
    case multiply:
    case double_multiply: {
        /* The colour by its alpha, from white; what is behind times that */
        stage_t fade{.stage = stage_t::stage1, .op = stage_t::custom};
        bool const twice    = kind == double_multiply;
        fade.color_combiner = {
            static_cast<u8>(twice ? GX_CC_HALF : GX_CC_ONE), GX_CC_CPREV, GX_CC_APREV, GX_CC_ZERO};
        fade.color_combiner.scale = twice ? GX_CS_SCALE_2 : GX_CS_SCALE_1;
        fade.alpha_combiner       = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST};
        fade.konst_alpha          = GX_TEV_KASEL_1;
        out->stages               = {first, fade};
        return out;
    }
    case meter: {
        /* A mask of the texels under the fill (konst 0), the empty colour
         * (konst 1) or the vertex colour by it, then the bitmap's shape */
        first.color_combiner = {GX_CC_KONST, GX_CC_TEXA, GX_CC_ONE, GX_CC_ZERO, GX_TEV_COMP_RGB8_GT};
        first.alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST};
        first.konst_alpha    = GX_TEV_KASEL_1;
        first.konst_color    = GX_TEV_KCSEL_K0;
        stage_t tint{.stage = stage_t::stage1, .op = stage_t::custom};
        tint.color_combiner = {GX_CC_KONST, GX_CC_RASC, GX_CC_CPREV, GX_CC_ZERO};
        tint.konst_color    = GX_TEV_KCSEL_K1;
        stage_t shape        = textured(stage_t::stage2);
        shape.color_combiner = {GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXC, GX_CC_ZERO};
        out->stages          = {first, tint, shape};
        return out;
    }
    case coverage:
        first.color_combiner = {GX_CC_RASC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO};
        break;
    case darken:
        first.color_combiner = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO};
        break;
    case clear_of:
        first.color_combiner = {GX_CC_RASC, GX_CC_ZERO, GX_CC_TEXC, GX_CC_ZERO};
        first.alpha_combiner = {GX_CA_RASA, GX_CA_ZERO, GX_CA_TEXA, GX_CA_ZERO};
        break;
    case solid:
        first = {.stage = stage_t::stage0, .op = stage_t::pass};
        break;
    default:
        break;
    }
    out->stages = {first};
    return out;
}

void quads_t::use(kind_t kind, texture_ptr const& texture, f32 fill, Vecf4 const& empty)
{
    if(!m_runs.empty())
    {
        auto& last = m_runs.back();
        if(last.kind == kind && last.texture == texture && kind != meter)
            return;
        /* Nothing came of the last one */
        if(last.offset == m_vertices.size())
            m_runs.pop_back();
    }
    m_runs.push_back({kind, texture, fill, empty, static_cast<u32>(m_vertices.size())});
}

void quads_t::add_rect(Vecf4 const& r, std::array<u8, 4> const& color, Vecf4 const& uv)
{
    vertex_t const tl{{r.x, r.y, 0.f}, color, {uv.x, uv.y}}, tr{{r.z, r.y, 0.f}, color, {uv.z, uv.y}},
        br{{r.z, r.w, 0.f}, color, {uv.z, uv.w}}, bl{{r.x, r.w, 0.f}, color, {uv.x, uv.w}};
    m_vertices.insert(m_vertices.end(), {tl, tr, br, tl, br, bl});
}

void quads_t::flush(target_t const& target)
{
    size_t const bytes = m_vertices.size() * sizeof(vertex_t);
    if(!bytes)
    {
        m_runs.clear();
        return;
    }
    if(bytes > m_capacity)
    {
        m_capacity = bytes + bytes / 2;
        m_buffer->commit(m_capacity);
    }
    auto out = m_buffer->map<vertex_t>(0, bytes);
    std::copy(m_vertices.begin(), m_vertices.end(), out.begin());
    m_buffer->unmap();

    for(size_t i = 0; i < m_runs.size(); i++)
    {
        auto const& run = m_runs[i];
        u32 const   end = i + 1 < m_runs.size() ? m_runs[i + 1].offset : static_cast<u32>(m_vertices.size());
        if(end == run.offset)
            continue;
        gexxo::draw_command cmd{
            .call = {.indexed = false, .instanced = true, .mode = gexxo::drawing::primitive::triangle, .streamed = true},
            .data     = {.arrays = {.count = end - run.offset, .offset = run.offset}, .instances = {.count = 1}},
            .program  = program(run.kind, run.texture.get()),
            .vertices = m_array,
        };
        if(target.view)
            cmd.instance_transforms = gsl::span<Matf4 const>(target.view, 1);
        cmd.perspective = target.lens;
        if(run.texture)
            cmd.textures = {{.texture = run.texture}};
        if(run.kind == meter)
        {
            /* Strictly greater than the texel's: lit up to and at it */
            cmd.konst_colors[0] = Vecf4(std::min(run.fill + 1.f / 255.f, 1.f));
            cmd.konst_colors[1] = glm::clamp(run.empty, Vecf4(0.f), Vecf4(1.f));
        }
        if(target.fog)
            target.fog(run.kind);
        gexxo::blend_state blend{};
        switch(run.kind)
        {
        case alpha:
        case text:
        case coverage:
            break;
        case add:
        case meter:
            blend.additive = true;
            break;
        case multiply:
        case double_multiply:
            blend.multiply = true;
            break;
        default:
            blend.premultiplied = true;
            break;
        }
        m_api.submit(cmd, gexxo::cull_state{.none = true}, blend, gexxo::depth_state{.test = target.depth, .write = false});
    }
    m_vertices.clear();
    m_runs.clear();
}

} // namespace gx
