#include "gx/materials.h"

#include <coffee/core/CDebug>
#include <glm/gtc/constants.hpp>

namespace gx {
namespace {

using stage_t    = gexxo::program_t::stage_t;
using channel_t  = gexxo::program_t::channel_t;
using combiner_t = stage_t::combiner_t;
using anim_fn    = blam::shader::animation_function;
namespace chicago = blam::shader::chicago;

/* One map into the result so far, colour or alpha */
combiner_t combine(chicago::color_function function, bool alpha)
{
    using fn            = chicago::color_function;
    u8 const   cur      = alpha ? GX_CA_APREV : GX_CC_CPREV;
    u8 const   next     = alpha ? GX_CA_TEXA : GX_CC_TEXC;
    u8 const   zero     = alpha ? GX_CA_ZERO : GX_CC_ZERO;
    u8 const   cur_a    = alpha ? GX_CA_APREV : GX_CC_APREV;
    u8 const   next_a   = alpha ? GX_CA_TEXA : GX_CC_TEXA;
    combiner_t c{zero, zero, zero, cur};
    switch(function)
    {
    case fn::current:
        break;
    case fn::next_map:
        c.d = next;
        break;
    case fn::double_multiply:
        c.scale = GX_CS_SCALE_2;
        [[fallthrough]];
    case fn::multiply:
        c.b = cur;
        c.c = next;
        c.d = zero;
        break;
    case fn::add_signed_current:
    case fn::add_signed_next_map:
        c.bias = GX_TB_SUBHALF;
        [[fallthrough]];
    case fn::add:
        c.a = next;
        break;
    case fn::subtract_current:
        c.a  = next;
        c.op = GX_TEV_SUB;
        break;
    case fn::subtract_next_map:
        c.a  = cur;
        c.d  = next;
        c.op = GX_TEV_SUB;
        break;
    case fn::blend_current_alpha:
        c = {next, cur, cur_a, zero};
        break;
    case fn::blend_current_alpha_inverse:
        c = {cur, next, cur_a, zero};
        break;
    case fn::blend_next_map_alpha:
        c = {cur, next, next_a, zero};
        break;
    case fn::blend_next_map_alpha_inverse:
        c = {next, cur, next_a, zero};
        break;
    default:
        break;
    }
    return c;
}

Vecf2 uv_scale(Vecf2 const& scale)
{
    return {scale.x == 0.f ? 1.f : scale.x, scale.y == 0.f ? 1.f : scale.y};
}

material_t::uv_anim_t uv_anim(blam::shader::texture_property_anim const& a)
{
    return {a.function, a.period, a.scale};
}

/* A stage per map: the first is taken as it is, the rest combined into it as
 * the map before says */
void build_layers(
    material_t&                                     out,
    gexxo::api&                                     api,
    std::array<generation_idx_t, 4> const&          maps,
    semantic::Span<blam::shader::chicago::map_t const> tags)
{
    auto program      = api.alloc_program();
    program->channels = {channel_t{.channel = channel_t::color0a0}};
    for(u32 i = 0; i < std::min<size_t>(maps.size(), tags.size()) && maps[i].valid(); i++)
    {
        auto const& tag = tags[i];
        out.maps.push_back({
            .map    = maps[i],
            .scale  = uv_scale(tag.map.uv_scale),
            .offset = tag.map.uv_offset,
            .u      = uv_anim(tag.anim_2d.u),
            .v      = uv_anim(tag.anim_2d.v),
        });
        stage_t stage{
            .stage    = static_cast<stage_t::id_t>(stage_t::stage0 + i),
            .op       = stage_t::custom,
            .texcoord = static_cast<stage_t::texcoord_t>(stage_t::texcoord0 + i),
            .texmap   = static_cast<stage_t::texmap_t>(stage_t::texmap0 + i),
            .color    = channel_t::color_null,
        };
        if(i == 0)
        {
            stage.color_combiner = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC};
            stage.alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA};
        } else
        {
            stage.color_combiner = combine(tags[i - 1].color_func, false);
            stage.alpha_combiner = combine(tags[i - 1].alpha_func, true);
        }
        program->stages.push_back(stage);
    }
    if(out.maps.empty())
        return;
    out.kind    = material_t::layers;
    out.program = std::move(program);
}

gx_sotr::half_t half_of(auto const& m, bool mux)
{
    auto n = [](auto v) { return static_cast<u16>(v); };
    return {
        .input          = {n(m.a_input), n(m.b_input), n(m.c_input), n(m.d_input)},
        .mapping        = {n(m.a_mapping), n(m.b_mapping), n(m.c_mapping), n(m.d_mapping)},
        .ab             = n(m.ab_output),
        .cd             = n(m.cd_output),
        .sum            = n(m.ab_cd_mux_sum),
        .output_mapping = n(m.output_map),
        .mux            = mux,
    };
}

void build_combiners(
    material_t&                              out,
    gexxo::api&                              api,
    ShaderItem const&                        shader,
    blam::shader::shader_transparent const&  info,
    blam::map_ptr const&                     magic)
{
    auto const maps   = info.maps.data(magic);
    auto const stages = info.stages.data(magic);
    if(maps.has_error())
        return;
    for(u32 i = 0; i < std::min<size_t>(maps.value().size(), 4) && shader.sotr.maps[i].valid(); i++)
    {
        auto const& tag = maps.value()[i];
        out.maps.push_back({
            .map    = shader.sotr.maps[i],
            .scale  = uv_scale(tag.map.uv_scale),
            .offset = tag.map.uv_offset,
            .u      = uv_anim(tag.animation.u),
            .v      = uv_anim(tag.animation.v),
        });
    }
    if(out.maps.empty())
        return;
    std::vector<gx_sotr::stage_desc_t> descs;
    /* Tag colours are ARGB */
    auto rgba = [](Vecf4 const& c) { return Vecf4{c.y, c.z, c.w, c.x}; };
    if(!stages.has_error())
        for(auto const& stage : stages.value())
        {
            u16 const flags = static_cast<u16>(stage.flags);
            descs.push_back({.color = half_of(stage.color, flags & 0x1), .alpha = half_of(stage.alpha, flags & 0x2)});
            out.constants.push_back({
                .lower    = rgba(stage.color0_lower),
                .upper    = rgba(stage.color0_upper),
                .color1   = rgba(stage.color1),
                .function = stage.color0_func,
                .period   = stage.color0_period,
                .source   = stage.color0_source,
            });
        }
    if(!descs.empty())
    {
        auto compiled = gx_sotr::compile(descs);
        for(auto const& stage : compiled.stages)
            if(stage.texmap != stage_t::texmap_null &&
               stage.texmap - stage_t::texmap0 >= static_cast<int>(out.maps.size()))
                compiled.ok = false;
        if(compiled.ok)
        {
            out.program           = api.alloc_program();
            out.program->channels = {channel_t{}};
            out.program->stages   = std::move(compiled.stages);
            out.recipes           = std::move(compiled.konst);
            out.kind              = material_t::combiners;
            return;
        }
        cWarning("gx: sotr does not fit the TEV: {}", compiled.failure ? compiled.failure : "too few maps");
    }
    /* Its first map alone */
    out.maps.resize(1);
    out.constants.clear();
    out.program           = api.alloc_program();
    out.program->channels = {channel_t{.channel = channel_t::color0a0}};
    out.program->stages   = {{
          .stage          = stage_t::stage0,
          .op             = stage_t::custom,
          .texcoord       = stage_t::texcoord0,
          .texmap         = stage_t::texmap0,
          .color          = channel_t::color_null,
          .color_combiner = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC},
          .alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA},
    }};
    out.kind = material_t::layers;
}

f32 wave(anim_fn function, f32 period, f32 secs)
{
    switch(function)
    {
    case anim_fn::one:
        return 1.f;
    case anim_fn::zero:
        return 0.f;
    default:
        break;
    }
    if(period == 0.f)
        return .5f;
    f32 const phase = glm::fract(secs / period);
    switch(function)
    {
    case anim_fn::slide:
    case anim_fn::slide_variable:
        return 1.f - std::abs(2.f * phase - 1.f);
    case anim_fn::cosine:
    case anim_fn::cosine_variable:
        return std::cos(phase * glm::two_pi<f32>()) * .5f + .5f;
    default:
        return .5f;
    }
}

} // namespace

Matf4 material_t::layer_t::matrix(f32 secs) const
{
    auto scrolled = [secs](uv_anim_t const& a) {
        if(a.period == 0.f)
            return 0.f;
        f32 const phase = glm::fract(secs / a.period);
        switch(a.function)
        {
        case anim_fn::slide:
        case anim_fn::slide_variable:
            return phase * a.scale;
        case anim_fn::cosine:
        case anim_fn::cosine_variable:
            return std::cos(phase * glm::two_pi<f32>()) * a.scale;
        default:
            return 0.f;
        }
    };
    return glm::scale(
        glm::translate(Matf4{1.f}, Vecf3{offset + Vecf2{scrolled(u), scrolled(v)}, 0.f}), Vecf3{scale, 1.f});
}

i16 material_t::counter_t::digit(f32 function, u32 place) const
{
    u32 n = static_cast<u32>(std::lround(std::clamp(function, 0.f, 1.f) * limit));
    if(down)
        n = limit - n;
    for(; place; place--)
        n /= 10;
    return static_cast<i16>(n % 10);
}

std::array<std::optional<Vecf4>, 4> material_t::konst(f32 secs, std::array<f32, 4> const& functions) const
{
    std::array<std::optional<Vecf4>, 4> out{};
    /* Unset constants are white, so they multiply to nothing */
    auto unset = [](Vecf4 const& a, Vecf4 const& b) { return a == Vecf4{0.f} && b == Vecf4{0.f}; };
    auto value = [&](constants_t const& k) {
        if(unset(k.lower, k.upper))
            return Vecf4{1.f};
        i32 const source = static_cast<i32>(k.source) - 1;
        f32 const f      = source >= 0 && source < 4 ? std::max(functions[source], 0.f)
                                                     : wave(k.function, k.period, secs);
        return glm::mix(k.lower, k.upper, f);
    };
    for(u32 i = 0; i < std::min<size_t>(recipes.size(), out.size()); i++)
    {
        auto const& own = constants[recipes[i].stage];
        if(recipes[i].which == 1)
            out[i] = unset(own.color1, own.color1) ? Vecf4{1.f} : own.color1;
        else /* Its colour is stage 0's, its alpha each stage's own */
            out[i] = Vecf4(Vecf3(value(constants[0])), value(own).a);
        out[i] = glm::clamp(*out[i], Vecf4{0.f}, Vecf4{1.f});
    }
    return out;
}

material_t const& material_store::get(
    ShaderCache<halo_version>& shaders, gexxo::api& api, generation_idx_t shader)
{
    static material_t const none;
    if(!shader.valid() || shader.gen != shaders.generation)
        return none;
    auto [entry, added] = m_materials.try_emplace(shader.i);
    material_t& out     = entry->second;
    if(!added)
        return out;
    auto const it = shaders.find(shader);
    if(it == shaders.end() || !it->second.header)
        return out;
    ShaderItem const& item = it->second;
    using tc               = blam::tag_class_t;
    switch(item.tag_class)
    {
    case tc::senv:
        out.kind = material_t::environment;
        out.maps = {{.map = item.senv.base_bitm}, {.map = item.senv.primary_bitm}};
        break;
    case tc::soso:
        out.kind = material_t::model;
        out.maps = {{.map = item.soso.base_bitm}};
        break;
    case tc::swat:
        out.kind = material_t::water;
        out.maps = {{.map = item.swat.base}, {.map = item.swat.reflection}, {.map = item.swat.bump}};
        break;
    case tc::schi:
    {
        auto const* info = item.header->as<blam::shader::shader_chicago<halo_version>>();
        auto const  tags = info->maps.data(shaders.magic);
        if(tags.has_error())
            break;
        build_layers(out, api, item.schi.maps, tags.value());
        if(shaders.numeric(shader) && !tags.value().empty())
            out.counter = {
                .digits = &static_cast<blam::tagref_t const&>(tags.value()[0].map.map),
                .limit  = std::max<u32>(info->transparent.numeric_counter_limit, 1),
                .down   = (static_cast<u32>(info->ex_flags) &
                           static_cast<u32>(chicago::extra_flags::numeric_countdown_timer)) != 0,
            };
        break;
    }
    case tc::scex:
        if(auto tags = item.header->as<blam::shader::shader_chicago_extended<halo_version>>()->maps_4stage.data(
               shaders.magic);
           !tags.has_error())
            build_layers(out, api, item.scex.maps, tags.value());
        break;
    case tc::sotr:
        build_combiners(out, api, item, *item.header->as<blam::shader::shader_transparent>(), shaders.magic);
        break;
    default:
        break;
    }
    return out;
}

programs_t::programs_t(gexxo::api& api)
{
    auto textured = [](stage_t::op_t op) {
        return stage_t{
            .stage = stage_t::stage0, .op = op, .texcoord = stage_t::texcoord0, .texmap = stage_t::texmap0};
    };
    channel_t const unlit{.channel = channel_t::color0a0};
    channel_t const sun{
        .channel          = channel_t::color0a0,
        .lighting         = true,
        .ambient_src      = channel_t::src_reg,
        .diffuse_src      = channel_t::src_reg,
        .light_mask       = GX_LIGHT0 | GX_LIGHT1,
        .diffuse_function = channel_t::diffuse_clamp,
    };
    auto make = [&api](channel_t const& channel, std::vector<stage_t> stages) {
        auto out      = api.alloc_program();
        out->channels = {channel};
        out->stages   = std::move(stages);
        return out;
    };
    texture     = make(unlit, {textured(stage_t::replace)});
    tinted      = make(unlit, {textured(stage_t::modulate)});
    lit         = make(sun, {textured(stage_t::modulate)});
    lit_flat    = make(sun, {stage_t{.stage = stage_t::stage0, .op = stage_t::pass}});
    lightmapped = make(
        unlit,
        {textured(stage_t::replace),
         stage_t{
             .stage    = stage_t::stage1,
             .op       = stage_t::modulate_prev,
             .texcoord = stage_t::texcoord1,
             .texmap   = stage_t::texmap1}});
    lightmapped_detail = make(
        unlit,
        {textured(stage_t::replace),
         stage_t{
             .stage    = stage_t::stage1,
             .op       = stage_t::modulate_prev_2x,
             .texcoord = stage_t::texcoord2,
             .texmap   = stage_t::texmap2},
         stage_t{
             .stage    = stage_t::stage2,
             .op       = stage_t::modulate_prev,
             .texcoord = stage_t::texcoord1,
             .texmap   = stage_t::texmap1}});
}

} // namespace gx
