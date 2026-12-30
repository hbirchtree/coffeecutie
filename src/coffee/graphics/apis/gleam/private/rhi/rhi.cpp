#include <coffee/graphics/apis/gleam/rhi.h>

#include <memory>
#include <set>

#include <coffee/graphics/apis/gleam/rhi_draw_command.h>
#include <coffee/graphics/apis/gleam/rhi_program.h>
#include <coffee/graphics/apis/gleam/rhi_rendertarget.h>
#include <coffee/graphics/apis/gleam/rhi_state_scope.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>
#include <coffee/graphics/apis/gleam/rhi_texture.h>
#include <coffee/graphics/apis/gleam/rhi_translate.h>
#include <coffee/graphics/apis/gleam/rhi_versioning.h>
#include <coffee/graphics/apis/gleam/rhi_vertex.h>

#include <peripherals/concepts/graphics_api.h>
#include <peripherals/constants.h>
#include <platforms/sysinfo.h>
#include <peripherals/stl/magic_enum.hpp>
#include <peripherals/stl/regex.h>
#include <peripherals/stl/string_casting.h>
#include <peripherals/stl/string_ops.h>
#include <peripherals/typing/geometry/rect.h>
#include <peripherals/typing/geometry/size.h>
#include <peripherals/typing/vectors/glm_vector_types.h>

#include <glw/extensions/ARB_color_buffer_float.h>
#include <glw/extensions/ARB_depth_buffer_float.h>
#include <glw/extensions/ARB_internalformat_query2.h>
#include <glw/extensions/ARB_shader_draw_parameters.h>
#include <glw/extensions/EXT_clip_cull_distance.h>
#include <glw/extensions/EXT_color_buffer_float.h>
#include <glw/extensions/EXT_color_buffer_half_float.h>
#include <glw/extensions/EXT_discard_framebuffer.h>
#include <glw/extensions/EXT_draw_elements_base_vertex.h>
#include <glw/extensions/EXT_multi_draw_arrays.h>
#include <glw/extensions/EXT_texture_rg.h>
#include <glw/extensions/KHR_debug.h>
#include <glw/extensions/KHR_parallel_shader_compile.h>
#include <glw/extensions/NV_pixel_buffer_object.h>
#include <glw/extensions/NV_shading_rate_image.h>
#include <glw/extensions/OES_depth24.h>
#include <glw/extensions/OES_draw_elements_base_vertex.h>
#include <glw/extensions/OES_element_index_uint.h>
#include <glw/extensions/OES_mapbuffer.h>
#include <glw/extensions/OES_rgb8_rgba8.h>
#include <glw/extensions/OES_vertex_array_object.h>

#include <glw/enums/CopyImageSubDataTarget.h>
#include <glw/enums/FrontFaceDirection.h>
#include <glw/enums/InternalFormat.h>
#include <glw/enums/TextureTarget.h>
#include <glw/enums/TriangleFace.h>
#include <glw/enums/limits.h>
#include <glw/texture_formats.h>

#include <coffee/core/debug/formatting.h>

#if defined(FEATURE_ENABLE_CEAGL)
#include <CEAGL/eagl.h>
#elif defined(FEATURE_ENABLE_EGLComponent)
// #include <EGL/egl.h>
#endif

namespace gleam {

const api::load_options_t api::default_options = api::load_options_t{
    .api_version = std::nullopt,
    .api_type    = std::nullopt,
};

namespace detail {

template<class Version>
requires gl::MaximumVersion<Version, gl::Version<4, 4>>
inline void texture_alloc(textures::type type, u32& hnd)
{
    cmd::gen_textures(SpanOne(hnd));
    cmd::bind_texture(convert::to(type), hnd);
    cmd::bind_texture(convert::to(type), 0);
}

#if GLEAM_MAX_VERSION >= 0x450
template<class Version>
requires gl::MinimumVersion<Version, gl::Version<4, 5>>
inline void texture_alloc(textures::type type, u32& hnd)
{
    cmd::create_textures(convert::to(type), SpanOne(hnd));
}
#endif

} // namespace detail

void texture_t::alloc(size_type const& size, bool create_storage)
{
    using enum_helpers::feval;

    if(feval(m_type & textures::type::multisample))
        Throw(unimplemented_path("multisampled textures"));

    [[maybe_unused]] auto _ = m_debug.scope();

    m_tex_size = {size[0], size[1]};
    m_layers   = size[2];
    if(m_handle == 0u)
    {
        if(m_features.dsa)
            detail::texture_alloc<cmd::version>(m_type, m_handle);
        else
            detail::texture_alloc<lowest_version>(m_type, m_handle);
    }

    if constexpr(compile_info::debug_mode)
    {
        using P = typing::pixels::pix_fmt;
        using C = typing::pixels::comp_flags;

        bool sw_decoded = requires_software_decode();
        if(!sw_decoded)
        {
            auto const& sw = m_features.software_decoded;
            if(m_format.pixfmt == P::BCn &&
               stl_types::any_of(m_format.cmpflg, C::BC1, C::BC2, C::BC3))
                sw_decoded = sw.ext.s3tc;
            if(m_format.pixfmt == P::ASTC)
                sw_decoded = sw.gl.astc || sw.khr.astc;
            if(m_format.pixfmt == P::ETC2)
                sw_decoded = sw.gl.etc2;
        }
        if(sw_decoded)
            Coffee::cWarning(
                "Format {0} is software decoded",
                magic_enum::enum_name(m_format.pixfmt));
    }

    if(create_storage)
    {
        [[maybe_unused]] auto glsize = size.convert<i32>();
        auto                  is_compressed = requires_compressed_upload();
        [[maybe_unused]] auto is_immutable =
            feval(m_flags, textures::property::immutable);

        auto alloc_format = software_decode_format().value_or(m_format);
        [[maybe_unused]] auto [sized_fmt, _, __] =
            convert::to<group::sized_internal_format>(alloc_format, m_features);

        using textures::type;

        const std::array<group::texture_target, 6> cube_faces = {{
            group::texture_target::texture_cube_map_positive_x,
            group::texture_target::texture_cube_map_negative_x,
            group::texture_target::texture_cube_map_positive_y,
            group::texture_target::texture_cube_map_negative_y,
            group::texture_target::texture_cube_map_positive_z,
            group::texture_target::texture_cube_map_negative_z,
        }};

#if GLEAM_MAX_VERSION >= 0x450
        if(is_immutable && m_features.dsa && !is_compressed)
        {
            switch(m_type)
            {
            case type::d2:
            case type::cube:
                cmd::texture_storage_2d(m_handle, m_mipmaps, sized_fmt, glsize);
                break;
            case type::d2_array:
            case type::d3:
                cmd::texture_storage_3d(m_handle, m_mipmaps, sized_fmt, glsize);
                break;
            default:
                Throw(unimplemented_path("texture type (dsa storage)"));
            }
        } else
#endif
#if GLEAM_MAX_VERSION >= 0x420 || GLEAM_MAX_VERSION_ES >= 0x300
            if(is_immutable && m_features.storage && !is_compressed)
        {
            auto target = convert::to(m_type);
            cmd::bind_texture(target, m_handle);
            switch(m_type)
            {
            case type::d2:
            case type::cube:
                cmd::tex_storage_2d(target, m_mipmaps, sized_fmt, glsize);
                break;
            case type::d2_array:
            case type::d3:
                cmd::tex_storage_3d(target, m_mipmaps, sized_fmt, glsize);
                break;
            default:
                Throw(unimplemented_path("texture type (tex storage)"));
            }
            cmd::bind_texture(target, 0);
        } else
#endif
            if(is_compressed)
        {
            auto [ifmt, type, layout] =
                convert::to<group::internal_format>(m_format, m_features);
            auto signed_size = size.convert<i32>();
            if(m_type == type::cube_array)
                signed_size.d *= 6;
            cmd::bind_texture(convert::to(m_type), m_handle);
            for(auto i : stl_types::Range<>(m_mipmaps))
            {
                auto alloc_size =
                    gl::tex::format_of(m_format).data_size(
                        size_2d<i32>{signed_size.w, signed_size.h}) *
                    signed_size.d;
#if defined(COFFEE_EMSCRIPTEN)
                std::vector<libc_types::u8> black(alloc_size, 0);
#endif
                switch(m_type)
                {
                case type::d2:
                    cmd::compressed_tex_image_2d(
                        convert::to(m_type),
                        i,
                        ifmt,
                        size_2d<i32>{signed_size.w, signed_size.h},
                        0,
#if defined(COFFEE_EMSCRIPTEN)
                        semantic::SpanOver<libc_types::u8>(
                            black.begin(), black.end())
#else
                        null_span<>{alloc_size}
#endif
                    );
                    break;
                case type::cube:
                    for(auto face : cube_faces)
                        cmd::compressed_tex_image_2d(
                            face,
                            i,
                            ifmt,
                            size_2d<i32>{signed_size.w, signed_size.h},
                            0,
#if defined(COFFEE_EMSCRIPTEN)
                            semantic::SpanOver<libc_types::u8>(
                                black.begin(), black.end())
#else
                            null_span<>{alloc_size}
#endif
                        );
                    break;
#if GLEAM_MAX_VERSION >= 0x120 || GLEAM_MAX_VERSION_ES >= 0x300
                case type::d3:
                case type::d2_array:
                    cmd::compressed_tex_image_3d(
                        convert::to(m_type),
                        i,
                        ifmt,
                        signed_size,
                        0,
#if defined(COFFEE_EMSCRIPTEN)
                        semantic::SpanOver<libc_types::u8>(
                            black.begin(), black.end())
#else
                        null_span<>{alloc_size}
#endif
                    );
                    break;
#endif
#if GLEAM_MAX_VERSION >= 0x120 || GLEAM_MAX_VERSION_ES >= 0x300
                case type::cube_array:
                    cmd::compressed_tex_image_3d(
                        convert::to(m_type),
                        i,
                        ifmt,
                        signed_size,
                        0,
                        null_span<>{alloc_size});
                    break;
#endif
                default:
                    break;
                }
                /* Non-square chains keep going on the longer side */
                signed_size.w = std::max(signed_size.w >> 1, 1);
                signed_size.h = std::max(signed_size.h >> 1, 1);
                if(m_type == type::d3)
                    signed_size.d = std::max(signed_size.d >> 1, 1);
            }
#if GLEAM_MAX_VERSION >= 0x120 || GLEAM_MAX_VERSION_ES >= 0x300
            if(m_features.max_level)
                cmd::tex_parameter(
                    convert::to(m_type),
                    group::texture_parameter_name::texture_max_level,
                    static_cast<i32>(m_mipmaps - 1u));
#endif
            if(m_type == textures::type::cube_array)
            {
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
                cmd::tex_parameter(
                    convert::to(m_type),
                    group::texture_parameter_name::texture_wrap_r,
                    static_cast<i32>(group::texture_wrap_mode::clamp_to_edge));
#endif
                cmd::tex_parameter(
                    convert::to(m_type),
                    group::texture_parameter_name::texture_wrap_s,
                    static_cast<i32>(group::texture_wrap_mode::clamp_to_edge));
                cmd::tex_parameter(
                    convert::to(m_type),
                    group::texture_parameter_name::texture_wrap_t,
                    static_cast<i32>(group::texture_wrap_mode::clamp_to_edge));
            }
            cmd::bind_texture(convert::to(m_type), 0);
        } else
        {
            auto        target = convert::to(m_type);
            null_span<> null_data;
            std::function<void(size_3d<i32> const&, i32)> create_level;

            switch(m_type)
            {
            case type::d2:
                create_level = [&](size_3d<i32> const& s, i32 i) {
                    auto [old_fmt, ptype, pfmt] =
                        convert::to<group::internal_format>(
                            alloc_format, m_features);
                    cmd::tex_image_2d(
                        target,
                        i,
                        static_cast<u32>(old_fmt),
                        s,
                        0,
                        pfmt,
                        ptype,
                        null_data);
                };
                break;
            case type::cube:
                create_level = [&](size_3d<i32> const& s, i32 i) {
                    auto [old_fmt, ptype, pfmt] =
                        convert::to<group::internal_format>(
                            alloc_format, m_features);
                    for(auto face : cube_faces)
                        cmd::tex_image_2d(
                            face,
                            i,
                            static_cast<u32>(old_fmt),
                            s,
                            0,
                            pfmt,
                            ptype,
                            null_data);
                };
                break;
#if GLEAM_MAX_VERSION >= 0x150 || GLEAM_MAX_VERSION_ES >= 0x300 || \
    defined(GL_OES_texture_3D)
            case type::d2_array:
            case type::d3:
                create_level = [&](size_3d<i32> const& s, i32 i) {
                    auto [old_fmt, ptype, pfmt] =
                        convert::to<group::internal_format>(
                            alloc_format, m_features);
#if GLEAM_MAX_VERSION >= 0x150 || GLEAM_MAX_VERSION_ES >= 0x300
                    using internal_format_t = i32;
#else
                    using internal_format_t = group::internal_format;
#endif
                    using size_type  = std::decay_t<decltype(s)>;
                    using span_type  = std::decay_t<decltype(null_data)>;
                    using image_3d_t = std::function<
#if GLEAM_MAX_VERSION >= 0x150 || GLEAM_MAX_VERSION_ES >= 0x300
                        decltype(cmd::tex_image_3d<size_type, span_type>)
#elif defined(GL_OES_texture_3D) && GLEAM_MAX_VERSION_ES == 0x200
                        decltype(gl::oes::texture_3d::
                                     tex_image_3d<size_type, span_type>)
#endif
                        >;
                    image_3d_t tex_image_3d_impl =
#if GLEAM_MAX_VERSION >= 0x150 || GLEAM_MAX_VERSION_ES >= 0x300
                        cmd::tex_image_3d<size_type, span_type>;
#else
                        nullptr;
#endif
#if GLEAM_MAX_VERSION_ES == 0x200 && defined(GL_OES_texture_3D)
                    if(m_features.oes.texture_3d)
                        tex_image_3d_impl = gl::oes::texture_3d::
                            tex_image_3d<size_type, span_type>;
#endif
                    tex_image_3d_impl(
                        target,
                        i,
                        static_cast<internal_format_t>(old_fmt),
                        s,
                        0,
                        pfmt,
                        ptype,
                        null_data,
                        gl::error_check::on);
                };
                break;
#endif
#if GLEAM_MAX_VERSION >= 0x400 || GLEAM_MAX_VERSION_ES >= 0x320
            case type::cube_array:
                create_level = [&](size_3d<i32> const& s, i32 i) {
                    auto [old_fmt, ptype, pfmt] =
                        convert::to<group::internal_format>(
                            alloc_format, m_features);
                    cmd::tex_image_3d(
                        target,
                        i,
                        static_cast<i32>(old_fmt),
                        size_3d<i32>{s.w, s.h, s.d * 6},
                        0,
                        pfmt,
                        ptype,
                        null_data);
                };
                break;
#endif
            default:
                Throw(unimplemented_path("texture type (tex image)"));
            }

            bool mipmapped_depth = m_type == textures::type::d3;
            cmd::bind_texture(target, m_handle);
            for(auto i : stl_types::Range<i32>(m_mipmaps))
            {
                /* The short side stops at 1 while the long one goes on */
                auto const shift = static_cast<u32>(i);
                create_level(
                    size_3d<u32>{
                        std::max(size.w >> shift, 1u),
                        std::max(size.h >> shift, 1u),
                        mipmapped_depth ? std::max(size.d >> shift, 1u) : size.d}
                        .convert<i32>(),
                    i);
            }
#if GLEAM_MAX_VERSION >= 0x150 || GLEAM_MAX_VERSION_ES >= 0x300
            if(m_features.max_level)
                cmd::tex_parameter(
                    convert::to(m_type),
                    group::texture_parameter_name::texture_max_level,
                    static_cast<i32>(m_mipmaps - 1u));
#endif
            cmd::bind_texture(convert::to(m_type), 0);
        }
    }
    /* A swizzle set before alloc() */
    auto const& sw = m_soft_swizzle;
    if(m_features.swizzle && std::any_of(sw.begin(), sw.end(), [](auto const& s) {
           return s.has_value();
       }))
        set_swizzle(sw[0], sw[1], sw[2], sw[3]);
}

size_3d<u32> texture_t::size()
{
#if GLEAM_MAX_VERSION >= 0x200 || GLEAM_MAX_VERSION_ES >= 0x310
    using get    = group::get_texture_parameter;
    using target = group::texture_target;
#endif

    size_3d<u32> out{};
    Span<i32>    p = mem_chunk<i32>::ofBytes(out).view;
#if GLEAM_MAX_VERSION >= 0x450
    if(m_features.dsa)
    {
        cmd::get_texture_level_parameter(m_handle, 0, get::texture_width, p);
        cmd::get_texture_level_parameter(
            m_handle, 0, get::texture_height, p.subspan(1, 1));
        cmd::get_texture_level_parameter(
            m_handle, 0, static_cast<get>(GL_TEXTURE_DEPTH), p.subspan(2, 1));
    } else
#endif
#if GLEAM_MAX_VERSION >= 0x200 || GLEAM_MAX_VERSION_ES >= 0x310
        if(!m_features.tex_layer_query)
    {
        cmd::get_tex_level_parameter(
            target::texture_2d, 0, get::texture_width, p);
        cmd::get_tex_level_parameter(
            target::texture_2d, 0, get::texture_height, p.subspan(1, 1));
        cmd::get_tex_level_parameter(
            target::texture_2d, 0, get::texture_depth, p.subspan(2, 1));
    } else
#endif
    {
        p[0] = m_tex_size[0];
        p[1] = m_tex_size[1];
        p[2] = m_layers;
    }

    return out;
}

api::api() noexcept = default;
api::api(api&&)     = default;

tuple<features, api_type_t, u32> api::query_native_api_features(
    api::extensions_set const& extensions, load_options_t options)
{
    features   out{};
    api_type_t api_type{api_type_t::none};
    u32        api_version{0x0};

    using namespace gl;

    api_type    = options.api_type.value_or(query_native_api());
    api_version = options.api_version.value_or(
        version_tuple_to_u32(query_native_version()));

    /* Verify we're not trying to use features above what's compiled in */
    {
        auto compiled_ver = version_tuple_to_u32(query_compiled_version());
        if(compiled_api == api_type && api_version > compiled_ver)
            api_version = compiled_ver;
    }

    if(api_type == api_type_t::core)
    {
        out.buffer.mapping                        = api_version >= 0x300;
        out.buffer.pbo                            = api_version >= 0x210;
        out.buffer.ubo                            = api_version >= 0x310;
        out.draw.instancing                       = api_version >= 0x310;
        out.draw.vertex_offset                    = api_version >= 0x320;
        out.rendertarget.blit                     = api_version >= 0x300;
        out.rendertarget.framebuffer_texture      = api_version >= 0x300;
        out.texture.max_level                     = api_version >= 0x120;
        out.texture.tex.gl.rgtc                   = api_version >= 0x300;
        out.rendertarget.color_buffer_float       = api_version >= 0x300;
        out.rendertarget.color_buffer_half_float  = api_version >= 0x300;
        out.rendertarget.color_buffer_11f_11f_10f = api_version >= 0x300;
        out.rendertarget.color_buffer_10bit       = api_version >= 0x300;
        out.rendertarget.depth24_stencil8         = api_version >= 0x300;
        out.rendertarget.depth24                  = api_version >= 0x300;
        out.rendertarget.depth32f                 = api_version >= 0x300;

        out.texture.cube_array = api_version >= 0x400;
        out.draw.clip_distance = true;
        out.draw.tessellation  = api_version >= 0x410;

        out.draw.indexed = api_version >= 0x410;
        out.program.binary = api_version >= 0x410;

        out.buffer.barrier = api_version >= 0x420;
        // out.draw.indirect                 = api_version >= 0x420;
        out.draw.base_instance            = api_version >= 0x420;
        out.texture.image_texture         = api_version >= 0x420;
        out.texture.internal_format_query = api_version >= 0x420;
        out.texture.storage               = api_version >= 0x420;
        out.texture.tex.gl.bptc           = api_version >= 0x420;
        out.vertex.layout_binding         = api_version >= 0x420;

        out.buffer.ssbo = api_version >= 0x430;
        out.debug.debug = api_version >= 0x430;
        // out.draw.multi_indirect                = api_version >= 0x430;
        out.program.compute                    = api_version >= 0x430;
        out.program.uniform_location           = api_version >= 0x430;
        out.rendertarget.framebuffer_parameter = api_version >= 0x430;
        out.texture.image_copy                 = api_version >= 0x430;
        out.texture.sampler_binding            = api_version >= 0x430;
        out.texture.tex.gl.etc2                = api_version >= 0x430;
        out.texture.views                      = api_version >= 0x430;
        out.vertex.format                      = api_version >= 0x430;

        // out.buffer.persistence = api_version >= 0x440;
        out.buffer.storage    = api_version >= 0x440;
        out.texture.multibind = api_version >= 0x440;

        auto dsa_mode         = api_version >= 0x450;
        out.buffer.dsa        = dsa_mode;
        out.program.dsa       = dsa_mode;
        out.query.dsa         = dsa_mode;
        out.rendertarget.dsa  = dsa_mode;
        out.texture.dsa       = dsa_mode;
        out.vertex.dsa        = dsa_mode;
        out.draw.clip_control = api_version >= 0x450;

        out.draw.shader_base_instance = api_version >= 0x460;
        out.program.spirv             = api_version >= 0x460;

        out.draw.arb.shader_draw_parameters =
            supports_extension(extensions, arb::shader_draw_parameters::name);
        out.program.khr.parallel_shader_compile =
            supports_extension(extensions, khr::parallel_shader_compile::name);
    } else if(platform_api == api_type_t::webgl)
    {
        out.texture.swizzle = false;

        // Use version requirement so we can emulate GL ES 2.0
        out.buffer.mapping  = api_version >= 0x300; /* Emulated, but still */
        out.buffer.pbo      = api_version >= 0x300;
        out.buffer.ubo      = api_version >= 0x300;
        out.draw.instancing = api_version >= 0x300;
        out.rendertarget.blit               = api_version >= 0x300;
        out.rendertarget.clearbuffer        = api_version >= 0x300;
        out.rendertarget.color_buffer_10bit = api_version >= 0x300;
        out.rendertarget.readdraw_buffers   = api_version >= 0x300;
        out.rendertarget.depth24            = api_version >= 0x300;
        out.texture.internal_format_query   = api_version >= 0x300;
        out.texture.max_level               = api_version >= 0x300;
        out.texture.samplers                = api_version >= 0x300;
        out.texture.texture_3d              = api_version >= 0x300;
        out.texture.tex_layer_query         = api_version >= 0x300;
        out.texture.tex.gl.etc2 =
            supports_extension(extensions, "WEBGL_compressed_texture_etc");
        out.vertex.attribute_binding        = api_version >= 0x300;
        out.vertex.vertex_arrays            = api_version >= 0x300;
        out.vertex.vertex_attrib_i_pointer  = api_version >= 0x300;

        // out.rendertarget.color_buffer_half_float = supports_extension(
        //     extensions, ext::color_buffer_half_float::name);
        // out.rendertarget.color_buffer_float
        //     = supports_extension(extensions, ext::color_buffer_float::name);
        out.program.khr.parallel_shader_compile =
            supports_extension(extensions, khr::parallel_shader_compile::name) ||
            supports_extension(extensions, "KHR_parallel_shader_compile");
        out.debug.webgl.unmasked_vendors =
            supports_extension(extensions, "WEBGL_debug_renderer_info");
        out.debug.webgl.debug_shaders =
            supports_extension(extensions, "WEBGL_debug_shaders");
    } else if(api_type == api_type_t::es)
    {
        out.draw.clip_distance =
            supports_extension(extensions, ext::clip_cull_distance::name);
        out.draw.tessellation = api_version >= 0x320;
        out.rendertarget.color_buffer_half_float =
            supports_extension(extensions, ext::color_buffer_half_float::name);
        out.rendertarget.color_buffer_float =
            supports_extension(extensions, ext::color_buffer_half_float::name);
        out.rendertarget.depth24 =
            api_version >= 0x300 ||
            supports_extension(extensions, oes::depth24::name);

        out.texture.tex.gl.r8  = api_version >= 0x300;
        out.texture.tex.gl.rg8 = api_version >= 0x300;
        out.texture.tex.ext.r8 =
            supports_extension(extensions, ext::texture_rg::name);
        out.texture.tex.ext.rg8 =
            supports_extension(extensions, ext::texture_rg::name);

        out.buffer.mapping                 = api_version >= 0x300;
        out.buffer.pbo                     = api_version >= 0x300;
        out.buffer.ubo                     = api_version >= 0x300;
        out.draw.instancing                = api_version >= 0x300;
        out.program.buffer_binding         = api_version >= 0x300;
        out.program.binary                 = api_version >= 0x300;
        out.rendertarget.blit              = api_version >= 0x300;
        out.rendertarget.clearbuffer       = api_version >= 0x300;
        out.rendertarget.depth24_stencil8  = api_version >= 0x300;
        out.rendertarget.readdraw_buffers  = api_version >= 0x300;
        out.texture.internal_format_query  = api_version >= 0x300;
        out.texture.max_level              = api_version >= 0x300;
        out.texture.samplers               = api_version >= 0x300;
        out.texture.swizzle                = api_version >= 0x300;
        out.texture.texture_3d             = api_version >= 0x300;
        out.texture.tex_layer_query        = api_version >= 0x300;
        /* A format the context decodes, even when fewer features are asked for */
        out.texture.tex.gl.etc2            = version_tuple_to_u32(query_native_version()) >= 0x300;
        out.vertex.attribute_binding       = api_version >= 0x300;
        out.vertex.vertex_arrays           = api_version >= 0x300;
        out.vertex.vertex_attrib_i_pointer = api_version >= 0x300;

        out.buffer.barrier                     = api_version >= 0x310;
        out.buffer.ssbo                        = api_version >= 0x310;
        out.draw.indirect                      = api_version >= 0x310;
        out.program.compute                    = api_version >= 0x310;
        out.program.uniform_location           = api_version >= 0x310;
        out.rendertarget.framebuffer_parameter = api_version >= 0x310;
        out.texture.image_texture              = api_version >= 0x310;
        out.texture.sampler_binding            = api_version >= 0x310;
        out.vertex.format                      = api_version >= 0x310;
        out.vertex.layout_binding              = api_version >= 0x310;

        out.debug.debug                      = api_version >= 0x320;
        out.draw.vertex_offset               = api_version >= 0x320;
        out.rendertarget.framebuffer_texture = api_version >= 0x320;
        out.texture.cube_array               = api_version >= 0x320;
        out.texture.image_copy               = api_version >= 0x320;
        out.texture.tex.gl.astc              = api_version >= 0x320;

        out.vertex.vertex_offset = out.draw.vertex_offset;

#if defined(GL_OES_mapbuffer)
        out.buffer.oes.mapbuffer =
            supports_extension(extensions, oes::mapbuffer::name);
#endif
        out.buffer.nv.pbo =
            supports_extension(extensions, nv::pixel_buffer_object::name);
        out.draw.ext.draw_elements_base_vertex = supports_extension(
            extensions, ext::draw_elements_base_vertex::name);
        out.draw.ext.multi_draw_arrays =
            supports_extension(extensions, ext::multi_draw_arrays::name);
        out.draw.oes.draw_elements_base_vertex = supports_extension(
            extensions, oes::draw_elements_base_vertex::name);
        out.query.disjoint_timer_query =
            supports_extension(extensions, ext::disjoint_timer_query::name);
        out.texture.oes.texture_3d =
            supports_extension(extensions, oes::texture_3d::name);
        out.vertex.oes.vertex_arrays =
            supports_extension(extensions, oes::vertex_array_object::name);
        out.rendertarget.ext.discard_framebuffer =
            supports_extension(extensions, ext::discard_framebuffer::name);
        // Adding the WebGL version for emulation purposes
        out.program.khr.parallel_shader_compile =
            supports_extension(extensions, khr::parallel_shader_compile::name) ||
            supports_extension(extensions, "KHR_parallel_shader_compile");
    }

    using typing::pixels::pix_fmt;

    out.rendertarget.depth32f =
        out.rendertarget.depth32f ||
        supports_extension(extensions, arb::depth_buffer_float::name);
    if(api_type == api_type_t::core)
        out.rendertarget.depth32 |=
            supports_render_format(out, pix_fmt::Depth32F);

    /* Selection of preferred pix_fmt for color/depth buffers
     * For easier use by other code
     * References:
     * For Core OpenGL:
     * https://www.khronos.org/opengl/wiki/Image_Format#Required_formats
     * For WebGL:
     * https://webgl2fundamentals.org/webgl/lessons/webgl-data-textures.html
     * For ES, it's just guesswork :)
     */
    if(out.rendertarget.depth32f)
        out.rendertarget.high_precision_depth_format = pix_fmt::Depth32F;
    else if(out.rendertarget.depth32)
        out.rendertarget.high_precision_depth_format = pix_fmt::Depth32;
    else
        out.rendertarget.high_precision_depth_format = pix_fmt::Depth24;
    out.rendertarget.low_precision_depth_format = pix_fmt::Depth16;

    if(out.rendertarget.color_buffer_float)
    {
        out.rendertarget.high_precision_color_format = pix_fmt::RGB32F;
        if(out.rendertarget.color_buffer_half_float)
            out.rendertarget.med_precision_color_format = pix_fmt::RGB16F;
        else if(out.rendertarget.color_buffer_11f_11f_10f)
            out.rendertarget.med_precision_color_format = pix_fmt::R11G11B10F;
        else
            out.rendertarget.med_precision_color_format = pix_fmt::RGB32F;
    } else if(out.rendertarget.color_buffer_half_float)
        out.rendertarget.high_precision_color_format =
            out.rendertarget.med_precision_color_format = pix_fmt::RGB16F;
    else if(out.rendertarget.color_buffer_11f_11f_10f)
        out.rendertarget.high_precision_color_format =
            out.rendertarget.med_precision_color_format = pix_fmt::R11G11B10F;
    else if(out.rendertarget.color_buffer_10bit)
        out.rendertarget.high_precision_color_format =
            out.rendertarget.med_precision_color_format = pix_fmt::RGB10A2;
    else
        out.rendertarget.high_precision_color_format =
            out.rendertarget.med_precision_color_format = pix_fmt::RGBA8;
    out.rendertarget.low_precision_color_format =
        api_type == api_type_t::es ? pix_fmt::RGB565 : pix_fmt::RGBA8;
    /* WebGL renders to float only through EXT_color_buffer_float, and then
     * to RGBA16F but never RGB16F; float keeps overbright values for the
     * final tone curve */
    if(platform_api == api_type_t::webgl && api_version >= 0x300 &&
       supports_extension(extensions, "EXT_color_buffer_float"))
        out.rendertarget.high_precision_color_format =
            out.rendertarget.med_precision_color_format = pix_fmt::RGBA16F;

    out.debug.khr.debug = supports_extension(extensions, khr::debug::name);

    /* KHR_debug doesn't seem to behave right on these */
    if(api_type == api_type_t::es && api_version == 0x200)
        out.debug.khr.debug = false;

    out.rendertarget.nv.shading_rate_image =
        supports_extension(extensions, nv::shading_rate_image::name);

    out.texture.arb.texture_view =
        supports_extension(extensions, arb::texture_view::name);
    out.texture.ext.texture_view =
        supports_extension(extensions, ext::texture_view::name);
    out.texture.oes.texture_view =
        supports_extension(extensions, oes::texture_view::name);

    out.texture.ext.texture_anisotropic =
        supports_extension(extensions, ext::texture_filter_anisotropic::name);

    out.texture.tex.arb.bptc =
        supports_extension(extensions, arb::texture_compression_bptc::name);
    out.texture.tex.arb.rgtc =
        supports_extension(extensions, arb::texture_compression_rgtc::name);
    out.texture.tex.ext.bptc =
        supports_extension(extensions, ext::texture_compression_bptc::name);
    out.texture.tex.ext.rgtc =
        supports_extension(extensions, ext::texture_compression_rgtc::name);
    out.texture.tex.ext.s3tc =
        supports_extension(extensions, ext::texture_compression_s3tc::name) ||
        supports_extension(extensions, "WEBGL_compressed_texture_s3tc");
    out.texture.tex.angle.s3tc =
        supports_extension(extensions, "GL_EXT_texture_compression_dxt1") &&
        supports_extension(extensions, "GL_ANGLE_texture_compression_dxt3") &&
        supports_extension(extensions, "GL_ANGLE_texture_compression_dxt5");

    out.texture.tex.oes.etc1 =
        supports_extension(
            extensions, oes::compressed_etc1_rgb8_texture::name) ||
        supports_extension(extensions, "WEBGL_compressed_texture_etc");
    out.texture.tex.oes.rgba8 =
        supports_extension(extensions, oes::rgb8_rgba8::name);

    out.texture.tex.khr.astc =
        supports_extension(extensions, khr::texture_compression_astc_ldr::name);
    out.texture.tex.khr.astc_hdr =
        supports_extension(extensions, khr::texture_compression_astc_hdr::name);

    out.texture.tex.img.pvrtc =
        supports_extension(extensions, img::texture_compression_pvrtc::name);
    out.texture.tex.img.pvrtc2 =
        supports_extension(extensions, img::texture_compression_pvrtc2::name);

    out.texture.bindless_handles =
        supports_extension(extensions, arb::bindless_texture::name);

#if !defined(GL_KHR_parallel_shader_compile)
    /* The async compile path is left out without the extension's header */
    out.program.khr.parallel_shader_compile = false;
#endif

    return {out, api_type, api_version};
}

api_type_t api::query_native_api()
{
    auto version = cmd::get_string(group::string_name::version);
    if(version.empty())
        return api_type_t::none;
    return version.find("OpenGL ES") != std::string::npos ? api_type_t::es
                                                          : api_type_t::core;
}

static auto version_regex()
{
    static bool                      initialized{false};
    static stl_types::regex::Pattern pattern;

    if(!initialized)
    {
        stl_types::regex::regex_error_code ec;
        pattern = stl_types::regex::compile_pattern(
            "^(OpenGL ES )?([0-9]).([0-9])(.[0-9])? ?(.*)$", ec);
        initialized = true;
    }
    return pattern;
}

tuple<u32, u32> api::query_native_version()
{
    using stl_types::cast_string;
    auto                version = cmd::get_string(group::string_name::version);
    std::vector<string> elements;
    if(!stl_types::regex::match(version_regex(), version, elements))
        return {0, 0};

    return {cast_string<u32>(elements[2]), cast_string<u32>(elements[3])};
}

tuple<u32, u32> api::query_compiled_version()
{
    constexpr u32 version_basis =
#if GLEAM_MAX_VERSION_ES > 0x0
        GLEAM_MAX_VERSION_ES;
#else
        GLEAM_MAX_VERSION;
#endif
    u32 major = (version_basis & 0xF00) >> 8;
    u32 minor = (version_basis & 0x0F0) >> 4;
    return {major, minor};
}

std::set<string> api::query_native_extensions()
{
    std::set<string> out;

#if GLEAM_MAX_VERSION >= 0x300
    if(compiled_api == api_type_t::core)
    {
        i32 num_extensions{0};
        cmd::get_integerv(
            group::get_prop::num_extensions, SpanOne(num_extensions));
        for(auto i : stl_types::Range<>(num_extensions))
            out.insert(cmd::get_stringi(group::string_name::extensions, i));
    } else
#endif
        if(platform_api == api_type_t::webgl)
    {
        string extensions = cmd::get_string(group::string_name::extensions);
        size_t prev_idx   = 0;
        size_t idx        = extensions.find(' ');
        while(idx != string::npos)
        {
            out.insert(extensions.substr(prev_idx, idx - prev_idx));
            prev_idx = idx + 1;
            idx      = extensions.find(' ', prev_idx);
        }
    } else
    {
        string extensions = cmd::get_string(group::string_name::extensions);
        for(auto ext : stl_types::str::split::str<char>(extensions, ' '))
        {
            out.insert(string(ext.begin(), ext.end()));
        }
    }

#if defined(EGL_VERSION_1_0)
    {
        auto edisplay = eglGetCurrentDisplay();
        /* Get display extensions */
        auto extensions = eglQueryString(edisplay, EGL_EXTENSIONS);
        for(auto ext : stl_types::str::split::str<char>(extensions, ' '))
            out.insert(string(ext.begin(), ext.end()));
#if defined(EGL_VERSION_1_5)
        /* Get client API extensions */
        extensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
        for(auto ext : stl_types::str::split::str<char>(extensions, ' '))
            out.insert(string(ext.begin(), ext.end()));
#endif
    }
#endif

    return out;
}

std::string_view api::api_name()
{
    using namespace std::string_view_literals;
    if(m_api_type == api_type_t::core)
        return "OpenGL Core"sv;
    else
        return "OpenGL ES"sv;
}

api_type_t api::api_type()
{
    return m_api_type;
}

tuple<u32, u32> api::api_version()
{
    return {(m_api_version & 0xF00) >> 8, (m_api_version & 0x0F0) >> 4};
}

static auto shaderlang_regex()
{
    static bool                      initialized{false};
    static stl_types::regex::Pattern pattern;

    if(!initialized)
    {
        stl_types::regex::regex_error_code ec;
        pattern = stl_types::regex::compile_pattern(
            "^(OpenGL ES GLSL ES )?([0-9]).([0-9]{2}) ?(.*)$", ec);
        initialized = true;
    }
    return pattern;
}

string api::shaderlang_name()
{
    auto version =
        cmd::get_string(group::string_name::shading_language_version);
    std::vector<std::string> elements;
    if(!stl_types::regex::match(shaderlang_regex(), version, elements))
        return "Unknown GLSL";

    return elements[1].empty() ? "OpenGL GLSL" : elements[1];
}

api_type_t api::shaderlang_type()
{
    return shaderlang_name() != "OpenGL GLSL" ? api_type_t::es
                                              : api_type_t::core;
}

tuple<u32, u32> api::shaderlang_version()
{
    using stl_types::cast_string;
    auto version =
        cmd::get_string(group::string_name::shading_language_version);
    std::vector<std::string> elements;
    if(!stl_types::regex::match(shaderlang_regex(), version, elements))
        return {0, 0};

    return {cast_string<u32>(elements[2]), cast_string<u32>(elements[3])};
}

tuple<string, string> api::device()
{
    if(m_features.debug.webgl.unmasked_vendors)
    {
        auto vendor = cmd::get_string(static_cast<group::string_name>(0x9245));
        auto device = cmd::get_string(static_cast<group::string_name>(0x9246));
        return {vendor, device};
    } else
    {
        auto vendor = cmd::get_string(group::string_name::vendor);
        auto device = cmd::get_string(group::string_name::renderer);
        return {vendor, device};
    }
}

optional<string> api::device_driver()
{
    auto version = cmd::get_string(group::string_name::version);
    std::vector<std::string> elements;
    if(!stl_types::regex::match(version_regex(), version, elements))
        return std::nullopt;
    auto driver = elements[5];
    if(driver.starts_with("(") && driver.find(") ") != std::string::npos)
        driver = driver.substr(driver.find(") "));
    return driver;
}

api::extensions_set api::extensions()
{
    return m_extensions;
}

std::vector<std::string> enumerate_compressed_formats(
    features::textures& features);

void api::set_program_cache(std::string dir, u64 max_bytes)
{
#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x300
    if(!m_features.program.binary)
        return;
    i32 num_formats{0};
    cmd::get_integerv(
        group::get_prop::num_program_binary_formats, SpanOne(num_formats));
    if(num_formats <= 0)
        return;
    m_program_cache = std::make_unique<program_cache_t>(
        std::move(dir), cmd::get_string(group::string_name::version), max_bytes);
#endif
}

void api::collect_info(comp_app::interfaces::AppInfo& appInfo)
{
    using group::string_name;

    auto api = api_name();
    appInfo.add("gl:api", std::string(api.begin(), api.end()));
    {
        auto [vendor, device_] = device();
        appInfo.add("gl:vendor", vendor);
        appInfo.add("gl:device", device_);
    }
    {
        auto [sl_major, sl_minor] = shaderlang_version();
        appInfo.add("gl:glslMajor", std::to_string(sl_major));
        appInfo.add("gl:glslMinor", std::to_string(sl_minor));
        appInfo.add(
            "gl:shaderLanguage",
            cmd::get_string(string_name::shading_language_version));
    }
    {
        auto [major, minor] = api_version();
        appInfo.add("gl:major", std::to_string(major));
        appInfo.add("gl:minor", std::to_string(minor));
    }

    if(auto driver = device_driver())
        appInfo.add("gl:driver", driver.value());

    appInfo.add("gl:versionString", cmd::get_string(string_name::version));

    auto        exts = query_native_extensions();
    std::string exts_list;
    for(auto const& ext : exts)
    {
        if(exts_list.size() > 0)
            exts_list.push_back(' ');
        exts_list.insert(exts_list.end(), ext.begin(), ext.end());
    }
    exts = {};
    appInfo.add("gl:extensions", exts_list);
    exts_list.clear();
    std::string formats_list;
    if(m_api_type == api_type_t::core)
    {
        auto fmts = enumerate_compressed_formats(m_features.texture);
        for(auto const& fmt : fmts)
        {
            if(!formats_list.empty())
                formats_list.push_back(' ');
            formats_list.insert(formats_list.end(), fmt.begin(), fmt.end());
        }
    } else
    {
        for(auto const& fmt :
            convert::compressed_formats<group::internal_format>(
                m_features.texture))
        {
            if(!fmt.condition)
                continue;
            if(!formats_list.empty())
                formats_list.push_back(' ');
            // auto name = magic_enum::enum_name(std::get<0>(fmt.out));
            // formats_list.insert(formats_list.end(), name.begin(),
            // name.end());
        }
    }
    appInfo.add("gl:compressedFormats", formats_list);
    appInfo.add("gl:features", m_features.serialize());
    appInfo.add("gl:limits", m_limits.serialize());
    appInfo.add("gl:workarounds", m_workarounds.serialize());
#if defined(GL_NUM_SHADER_BINARY_FORMATS)
    {
        i32 num_formats{0};
        cmd::get_integerv(
            group::get_prop::num_shader_binary_formats, SpanOne(num_formats));
        std::vector<i32> formats(num_formats);
        cmd::get_integerv(
            group::get_prop::shader_binary_formats,
            semantic::SpanOver(formats));
        std::string shader_binary_list;
        for(auto fmt : formats)
        {
            if(!shader_binary_list.empty())
                shader_binary_list.push_back(' ');
            shader_binary_list.append(stl_types::str::fmt::pointerify(fmt));
        }
        appInfo.add("gl:shaderFormats", shader_binary_list);
    }
#endif
#if defined(GL_NUM_PROGRAM_BINARY_FORMATS)
    {
        i32 num_formats{0};
        cmd::get_integerv(
            group::get_prop::num_program_binary_formats, SpanOne(num_formats));
        std::vector<i32> formats(num_formats);
        cmd::get_integerv(
            group::get_prop::program_binary_formats,
            semantic::SpanOver(formats));
        std::string program_binary_list;
        for(auto fmt : formats)
        {
            if(!program_binary_list.empty())
                program_binary_list.push_back(' ');
            program_binary_list.append(stl_types::str::fmt::pointerify(fmt));
        }
        appInfo.add("gl:programFormats", program_binary_list);
    }
#endif
    if constexpr(gleam::platform_api == api_type_t::webgl)
    {
        using namespace Coffee::Logging;
        cDebug(
            "WebGL support summary:\nDriver: {}\nDevice: {} {}\n - Compressed "
            "formats: {}\n - Limits: {}\n - Workarounds: {}",
            device_driver().value_or("Unknown"),
            std::get<0>(device()),
            std::get<1>(device()),
            formats_list,
            m_limits.serialize(),
            m_workarounds.serialize());
        cDebug("Texture formats:");
        for(auto const& [fmt, out] :
            convert::uncompressed_formats<group::internal_format>())
            cDebug("- {}", magic_enum::enum_name(fmt));
        // for(auto const& fmt :
        // convert::compressed_formats<group::internal_format>(m_features.texture))
        //     if(fmt.condition)
        //         cDebug("- {}", magic_enum::enum_name(std::get<0>(fmt.out)));
    }

    debug_print_renderable_formats(appInfo);
}

void api::debug_print_renderable_formats(comp_app::interfaces::AppInfo& appInfo)
{
    using pix_fmt = typing::pixels::pix_fmt;

    /* Feature flags only say what the extensions advertise, which is not the
     * same as what the driver will accept as an attachment.
     * ARB_internalformat_query2 answers directly, but it does not exist on GL
     * ES or WebGL, so there we have to attach the format and ask whether the
     * framebuffer came out complete. A format the driver refuses leaves the
     * framebuffer incomplete and every draw into it fails silently. */
    struct probe_t
    {
        decltype(pix_fmt::RGBA8) fmt;
        std::string_view         name;
    };

    static constexpr std::array<probe_t, 13> color_formats = {{
        {pix_fmt::R8, "R8"},
        {pix_fmt::RG8, "RG8"},
        {pix_fmt::RGB8, "RGB8"},
        {pix_fmt::RGBA8, "RGBA8"},
        {pix_fmt::RGB565, "RGB565"},
        {pix_fmt::RGBA4, "RGBA4"},
        {pix_fmt::RGB5A1, "RGB5A1"},
        {pix_fmt::RGB10A2, "RGB10A2"},
        {pix_fmt::RGBA16F, "RGBA16F"},
        {pix_fmt::RGBA32F, "RGBA32F"},
        {pix_fmt::R11G11B10F, "R11G11B10F"},
        {pix_fmt::SRGB8, "SRGB8"},
        {pix_fmt::SRGB8A8, "SRGB8A8"},
    }};

    static constexpr std::array<probe_t, 6> depth_formats = {{
        {pix_fmt::Depth16, "Depth16"},
        {pix_fmt::Depth24, "Depth24"},
        {pix_fmt::Depth32, "Depth32"},
        {pix_fmt::Depth32F, "Depth32F"},
        {pix_fmt::Depth24Stencil8, "Depth24Stencil8"},
        {pix_fmt::Depth32FStencil8, "Depth32FStencil8"},
    }};

#if defined(GL_ARB_internalformat_query2)
    const bool can_query =
        supports_extension(gl::arb::internalformat_query2::name);
#else
    const bool can_query = false;
#endif

    constexpr libc_types::i32 probe_size = 4;
    const auto                probe_rect =
        typing::geometry::rect<libc_types::i32>{0, 0, probe_size, probe_size};
    const auto probe_extent =
        typing::geometry::size_3d<libc_types::u32>{probe_size, probe_size, 1};

    auto is_complete = [](rendertarget_t& rt) {
        rt.internal_bind(group::framebuffer_target::framebuffer);
        return static_cast<group::framebuffer_status>(
                   cmd::check_framebuffer_status(
                       group::framebuffer_target::framebuffer)) ==
               group::framebuffer_status::framebuffer_complete;
    };

    [[maybe_unused]] auto query_renderable =
        [this](
            [[maybe_unused]] probe_t const& p,
            [[maybe_unused]] bool           depth) -> bool {
#if defined(GL_ARB_internalformat_query2)
        auto [ifmt, _, __] = convert::to<group::internal_format>(
            PixDesc(p.fmt), m_features.texture);
        libc_types::i64 out = 0;
        gl::arb::internalformat_query2::get_internalformati64v(
            group::texture_target::texture_2d,
            ifmt,
            depth ? group::internal_format_prop::depth_renderable
                  : group::internal_format_prop::color_renderable,
            SpanOne(out));
        return out != 0;
#else
        return false;
#endif
    };

    std::string color_out, depth_out;

    /* A format with no mapping at all throws out of gl::tex::format_of */
    auto record = [](std::string& out, probe_t const& p, auto&& fn) {
        bool ok = false;
        try
        {
            ok = fn();
        } catch(std::exception const&)
        {
            ok = false;
        }
        if(!out.empty())
            out.append(" ");
        out.append(p.name).append(ok ? "=yes" : "=NO");
    };

    for(auto const& p : color_formats)
        record(color_out, p, [&] {
            if(can_query)
                return query_renderable(p, false);
            auto tex = alloc_texture(textures::d2, PixDesc(p.fmt), 1);
            tex->alloc(probe_extent);
            auto rt = alloc_rendertarget();
            rt->alloc();
            rt->attach(render_targets::attachment::color, *tex, 0);
            rt->resize(probe_rect);
            return is_complete(*rt);
        });

    for(auto const& p : depth_formats)
        record(depth_out, p, [&] {
            if(can_query)
                return query_renderable(p, true);
            auto tex = alloc_texture(textures::d2, PixDesc(pix_fmt::RGBA8), 1);
            tex->alloc(probe_extent);
            auto rt = alloc_rendertarget();
            rt->alloc();
            rt->attach(render_targets::attachment::color, *tex, 0);
            rt->attach_renderbuffer(
                render_targets::attachment::depth, PixDesc(p.fmt));
            rt->resize(probe_rect);
            return is_complete(*rt);
        });

    /* Asking about formats the driver rejects leaves errors behind */
    while(cmd::get_error() != group::error_code::no_error)
        ;

    if(!can_query && m_framebuffer)
        m_framebuffer->internal_bind(group::framebuffer_target::framebuffer);

    appInfo.add("gl:colorFormats", color_out);
    appInfo.add("gl:depthFormats", depth_out);

    Coffee::Logging::cDebug(
        "Renderable formats ({}): color: {} | depth: {}",
        can_query ? "queried" : "probed",
        color_out,
        depth_out);
}

#if defined(GLW_ENABLE_TRACE)
namespace {

/* Reads back a texture for the trace. GL ES and WebGL have no glGetTexImage,
 * so the only route is to attach it to a framebuffer and read that, which
 * works for colour-renderable formats and quietly declines for the rest. */
bool trace_read_texture(
    libc_types::u32              target,
    libc_types::u32              texture,
    libc_types::u32              width,
    libc_types::u32              height,
    std::vector<libc_types::u8>& out)
{
    const bool is_array =
        target ==
        static_cast<libc_types::u32>(group::texture_target::texture_2d_array);
    if(target !=
           static_cast<libc_types::u32>(group::texture_target::texture_2d) &&
       !is_array)
        return false;
    if(!width || !height)
        return false;

    static libc_types::u32 scratch_fbo = 0;
    if(scratch_fbo == 0)
        cmd::gen_framebuffers(SpanOne(scratch_fbo));

    cmd::bind_framebuffer(
        group::framebuffer_target::read_framebuffer, scratch_fbo);
    /* An array holds a page per layer. The dimensions reported to the trace
     * describe one layer, so rather than stacking, hand back the first layer
     * that has anything in it. */
    if(is_array)
    {
        constexpr libc_types::u32 max_layers = 8;
        out.resize(static_cast<std::size_t>(width) * height * 4u);
        bool found = false;
        for(libc_types::u32 i = 0; i < max_layers && !found; i++)
        {
            cmd::framebuffer_texture_layer(
                group::framebuffer_target::read_framebuffer,
                group::framebuffer_attachment::color_attachment0,
                texture,
                0,
                static_cast<libc_types::i32>(i));
            if(static_cast<group::framebuffer_status>(
                   cmd::check_framebuffer_status(
                       group::framebuffer_target::read_framebuffer)) !=
               group::framebuffer_status::framebuffer_complete)
                break;
            cmd::read_pixels(
                Veci2{0, 0},
                size_2d<libc_types::i32>{
                    static_cast<libc_types::i32>(width),
                    static_cast<libc_types::i32>(height)},
                group::pixel_format::rgba,
                group::pixel_type::unsigned_byte,
                semantic::concepts::offset_span::of(out.data()));
            for(std::size_t px = 0; px + 3 < out.size(); px += 4)
                if(out[px] | out[px + 1] | out[px + 2])
                {
                    found = true;
                    break;
                }
        }
        cmd::framebuffer_texture_layer(
            group::framebuffer_target::read_framebuffer,
            group::framebuffer_attachment::color_attachment0,
            0,
            0,
            0);
        cmd::bind_framebuffer(group::framebuffer_target::read_framebuffer, 0);
        return true;
    } else
        cmd::framebuffer_texture_2d(
            group::framebuffer_target::read_framebuffer,
            group::framebuffer_attachment::color_attachment0,
            group::texture_target::texture_2d,
            texture,
            0);

    bool ok =
        static_cast<group::framebuffer_status>(cmd::check_framebuffer_status(
            group::framebuffer_target::read_framebuffer)) ==
        group::framebuffer_status::framebuffer_complete;

    if(ok)
    {
        out.resize(static_cast<std::size_t>(width) * height * 4u);
        cmd::read_pixels(
            Veci2{0, 0},
            size_2d<libc_types::i32>{
                static_cast<libc_types::i32>(width),
                static_cast<libc_types::i32>(height)},
            group::pixel_format::rgba,
            group::pixel_type::unsigned_byte,
            semantic::concepts::offset_span::of(out.data()));
    }

    /* Leave the attachment behind and the next bind of this scratch target
     * would keep the texture alive, so clear it out */
    if(is_array)
        cmd::framebuffer_texture_layer(
            group::framebuffer_target::read_framebuffer,
            group::framebuffer_attachment::color_attachment0,
            0,
            0,
            0);
    else
        cmd::framebuffer_texture_2d(
            group::framebuffer_target::read_framebuffer,
            group::framebuffer_attachment::color_attachment0,
            group::texture_target::texture_2d,
            0,
            0);
    cmd::bind_framebuffer(group::framebuffer_target::read_framebuffer, 0);
    return ok;
}

/* Reads back whatever is bound for drawing, for the trace's timeline. The
 * viewport gives the region worth reading; the result is box-filtered down to
 * max_edge so a per-draw capture does not produce gigabytes. */
bool trace_read_framebuffer(
    libc_types::u32              max_edge,
    libc_types::u32&             width,
    libc_types::u32&             height,
    std::vector<libc_types::u8>& out)
{
    std::array<libc_types::i32, 4> viewport{0, 0, 0, 0};
    cmd::get_integerv(group::get_prop::viewport, semantic::SpanOver(viewport));
    auto src_w = static_cast<libc_types::u32>(viewport[2]);
    auto src_h = static_cast<libc_types::u32>(viewport[3]);
    if(!src_w || !src_h)
        return false;

    libc_types::i32 draw_fbo = 0;
    cmd::get_integerv(
        group::get_prop::draw_framebuffer_binding, SpanOne(draw_fbo));
    libc_types::i32 read_fbo = 0;
    cmd::get_integerv(
        group::get_prop::read_framebuffer_binding, SpanOne(read_fbo));

    cmd::bind_framebuffer(
        group::framebuffer_target::read_framebuffer,
        static_cast<libc_types::u32>(draw_fbo));

    std::vector<libc_types::u8> full(
        static_cast<std::size_t>(src_w) * src_h * 4u);
    cmd::read_pixels(
        Veci2{viewport[0], viewport[1]},
        size_2d<libc_types::i32>{
            static_cast<libc_types::i32>(src_w),
            static_cast<libc_types::i32>(src_h)},
        group::pixel_format::rgba,
        group::pixel_type::unsigned_byte,
        semantic::concepts::offset_span::of(full.data()));

    cmd::bind_framebuffer(
        group::framebuffer_target::read_framebuffer,
        static_cast<libc_types::u32>(read_fbo));

    /* Integer step rather than a resample: this is a thumbnail for a timeline,
     * and a cheap one matters more than a clean one. */
    libc_types::u32 step = 1;
    if(max_edge)
        while(src_w / step > max_edge || src_h / step > max_edge)
            step++;

    width  = src_w / step;
    height = src_h / step;
    if(!width || !height)
        return false;

    out.resize(static_cast<std::size_t>(width) * height * 4u);
    for(libc_types::u32 y = 0; y < height; y++)
    {
        /* GL hands back bottom-up; flip here so the viewer can stay simple */
        auto src_y = (height - 1 - y) * step;
        for(libc_types::u32 x = 0; x < width; x++)
        {
            auto si = (static_cast<std::size_t>(src_y) * src_w + x * step) * 4u;
            auto di = (static_cast<std::size_t>(y) * width + x) * 4u;
            out[di + 0] = full[si + 0];
            out[di + 1] = full[si + 1];
            out[di + 2] = full[si + 2];
            out[di + 3] = 255;
        }
    }
    return true;
}

} // namespace
#endif

optional<error> api::load(load_options_t options)
{
    m_main_queue = rq::runtime_queue::GetCurrentQueue().value();

    if(options.api_extensions)
    {
        auto supported = query_native_extensions();
        auto requested = *options.api_extensions;
        for(auto const& ext : requested)
            m_extensions.insert(ext);
        m_features.debug.khr.debug = supports_extension(supported, gl::khr::debug::name);
    } else
    {
        m_extensions = query_native_extensions();
        m_features.debug.khr.debug = supports_extension(gl::khr::debug::name);
    }

    [[maybe_unused]] auto _    = debug().scope(__PRETTY_FUNCTION__);

    /* Adreno 3xx offers GL ES 3.0 without the speed or driver quality for it:
     * GL ES 2 unless a version is asked for */
    if(!options.api_version && !options.api_extensions && query_native_api() == api_type_t::es)
    {
        auto [vendor, renderer] = device();
        if(vendor.find("Qualcomm") != std::string::npos && renderer.starts_with("Adreno (TM) 3"))
        {
            Coffee::Logging::cDebug("{}: using GL ES 2.0", renderer);
            options.api_version = 0x200;
            options.api_type    = api_type_t::es;
        }
    }

    auto [native_features, native_api, native_version] =
        query_native_api_features(m_extensions, options);

    if(options.api_version)
        m_api_version = *options.api_version;
    else
        m_api_version = native_version;

    if(options.api_type)
        m_api_type = *options.api_type;
    else
        m_api_type = native_api;

    gleam::workarounds default_workarounds = {
        // clang-format off
        .draw = {
            .emulated_instance_id   = true,
            .emulated_base_instance = true,
            .emulated_vertex_offset = true,
            .force_vertex_attrib_names = m_api_type == api_type_t::es,
            .advance_ubos_by_baseinstance = true,
        },
        .buffer = {
            .emulated_mapbuffer = true,
            .disable_immutable_buffers = true,
        },
        .tex = {
            .requires_aligned = false,
        },
        .bugs = {
            .adreno_3xx = false,
        },
        // clang-format on
    };

    /* TODO: Implement shader preprocessing to make InstanceID and BaseInstance
     * work
     */
    m_workarounds = options.api_workarounds.value_or(default_workarounds);

    if(options.api_features)
    {
        /* Make sure we are able to debug even when emulating */
        auto debug       = native_features.debug;
        m_features       = *options.api_features;
        m_features.debug = debug;
    } else
        m_features = native_features;

    if constexpr(compile_info::platform::is_emscripten)
    {
        m_features.buffer.mapping       = false;
        m_features.buffer.oes.mapbuffer = false;
    }

    if(options.limits)
        m_limits = options.limits.value();
    else
        m_limits.set_limits(m_features);

    if(m_features.draw.instancing)
        m_workarounds.draw.emulated_instance_id = false;
    //    if(m_features.draw.shader_base_instance)
    //        m_workarounds.draw.emulated_base_instance = false;
    if(m_features.draw.vertex_offset ||
       m_features.draw.ext.draw_elements_base_vertex ||
       m_features.draw.oes.draw_elements_base_vertex)
        m_workarounds.draw.emulated_vertex_offset = false;
    if(m_features.draw.shader_base_instance)
        m_workarounds.draw.emulated_base_instance = false;
    //    if(m_features.buffer.ssbo)
    //        m_workarounds.draw.advance_ubos_by_baseinstance = false;
    if(m_features.buffer.mapping || m_features.buffer.oes.mapbuffer)
        m_workarounds.buffer.emulated_mapbuffer = false;

    {
        auto [vendor, renderer] = device();
        if(vendor.find("Qualcomm") != std::string::npos ||
           vendor == "freedreno")
        {
            if(renderer.starts_with("Adreno (TM) 3"))
                m_workarounds.bugs.adreno_3xx = true;
            if(renderer.starts_with("Adreno (TM) 4"))
                m_workarounds.bugs.adreno_4xx = true;
            m_workarounds.bugs.adreno = true;
            m_features.draw.indirect  = false;
            /* Adreno 540 interpolates frag.tex at fp16 under a mediump
             * default: detail maps at large uv scales turn into blocks */
            m_workarounds.bugs.es_mediump_default = m_api_type == api_type_t::es;
            // freedreno for some reason on Arduino Q is extremely slow
            m_workarounds.bugs.freedreno = vendor == "freedreno";
            m_workarounds.draw.slow_state_changes =
                m_workarounds.bugs.freedreno;
            /* Qualcomm may say that the limit for UBOs is 64k, but they prefer
             * if it's 8k */
            m_limits.buffers.ubo_recommended_size = 8192;
        }
        if((vendor == "ARM" && renderer.starts_with("Mali-400")) ||
            (vendor == "Mesa" && renderer.starts_with("Mali400")))
        {
            m_workarounds.buffer.lowmem = true;
        }
        if(vendor.starts_with("Imagination Tech"))
        {
            m_workarounds.bugs.powervr = true;
            if(renderer.starts_with("PowerVR SGX 5"))
                m_workarounds.buffer.lowmem = true;
        }
        if(vendor.starts_with("NVIDIA") && m_api_type == api_type_t::es)
            m_workarounds.bugs.es_mediump_default = true;
    }

    if(compile_info::platform::is_emscripten)
    {
        m_workarounds.tex.requires_aligned = true;
    }

    /* GLKit draws into its own FBO, bound when the context became current.
     * Read now, before anything else is bound; ANGLE leaves framebuffer 0 */
    if(compile_info::platform::is_ios)
    {
        i32 bound = 0;
        cmd::get_integerv(group::get_prop::framebuffer_binding, SpanOne(bound));
        m_bound_default = static_cast<u32>(bound);
        m_workarounds.rendertarget.adopt_bound_default = bound != 0;
    }

    /* Let's skip ES 2.0 implementations that don't fulfill a minimum */
    if(m_api_type == api_type_t::es)
    {
        if(m_api_version == 0x200)
        {
            i32 shader_compiler_present{};
            cmd::get_integerv(
                group::get_prop::shader_compiler,
                SpanOne(shader_compiler_present));
            if(!shader_compiler_present)
                return error::refuse_bad_es20_impl;
            m_workarounds.draw.slow_state_changes = true;
        }

#if GLEAM_MAX_VERSION_ES != 0x200
        if(compiled_api == api_type_t::core ||
           (compiled_api == api_type_t::es && m_api_version >= 0x300))
        {
            /* Some modern implementations might not like use of VAO 0 */
            u32 hnd{};
            cmd::gen_vertex_arrays(SpanOne(hnd));
            cmd::bind_vertex_array(hnd);
        }
#endif
    }

    if(m_api_type == api_type_t::core)
    {
        if(m_api_version < 0x320)
            return error::refuse_version_too_low;
    }
    if(query_native_api() == api_type_t::core && m_api_type == api_type_t::es)
    {
        auto compiled_ver = version_tuple_to_u32(query_compiled_version());
        auto native_ver   = version_tuple_to_u32(query_native_version());
        //        auto [native_features, _, __]
        //            = query_native_api_features(query_native_extensions());

        //        Coffee::Logging::cDebug(
        //            "\nNative extensions:\n{0}\nEmulated extensions:\n{1}",
        //            query_native_extensions(),
        //            m_extensions);

        /* Emulating OpenGL ES on desktop requires specific versions */
        if(compiled_ver < 0x410 && m_api_version >= 0x200)
            return error::no_emulation_compiled_version_low;
        if(compiled_ver < 0x430 && m_api_version >= 0x300)
            return error::no_emulation_compiled_version_low;
        if(compiled_ver < 0x450 && m_api_version >= 0x310)
            return error::no_emulation_compiled_version_low;

        if(native_ver < 0x410 && m_api_version >= 0x200)
            return error::no_emulation_native_version_low;
        if(native_ver < 0x430 && m_api_version >= 0x300)
            return error::no_emulation_native_version_low;
        if(native_ver < 0x450 && m_api_version >= 0x310)
            return error::no_emulation_native_version_low;

        /* OpenGL ES 3.2 requires some extensions,
         * we leak a little bit of the abstraction here */
        while(m_api_version >= 0x320)
        {
            /* ASTC has some problems on GL core, might need software decode */
            //            if(!native_features.texture.tex.khr.astc)
            //                return error::no_emulation_native_version_low;
            //            else
            //                m_features.texture.tex.khr.astc = true;
            break;
        }
    }

    if constexpr(gleam::platform_api == api_type_t::webgl)
    {
        // m_workarounds.buffer.slow_mapbuffer = true;
    }

    //    cmd::enable(group::enable_cap::cull_face);
    cmd::cull_face(group::triangle_face::back);
    cmd::front_face(group::front_face_direction::ccw);

#if GLEAM_MAX_VERSION >= 0x320
    cmd::enable(group::enable_cap::texture_cube_map_seamless);
#endif

    debug().message("gleam::api::load");

#if GLEAM_MAX_VERSION_ES != 0x200
    if(m_features.draw.indirect)
    {
        using semantic::RSCA;
        auto buffer =
            alloc_buffer(buffers::draw, RSCA::ReadWrite | RSCA::Streaming);
        buffer->alloc();
        buffer->commit(options.indirect_buffer_size.value_or(16 * 1024));
        m_indirect_buffer = std::make_unique<circular_buffer_t>(
            std::ref(debug()), std::move(buffer));
    }
#endif

    alloc_blitter();

#if defined(GL_KHR_parallel_shader_compile)
    if(!compile_info::platform::is_emscripten &&
       m_features.program.khr.parallel_shader_compile)
    {
        /* Each compiler thread holds hundreds of MB while compiling large
         * programs, enough to get the process killed under 4 GB */
        constexpr libc_types::u64 low_memory = 4ull << 30;
        const auto                ram        = platform::info::memory::total();
        gl::khr::parallel_shader_compile::max_shader_compiler_threads(
            ram > 0 && ram < low_memory ? 2 : 0xFFFFFFFF);
    }
#endif

#if defined(GLW_ENABLE_TRACE)
    glw::trace::set_error_probe([]() -> libc_types::u32 {
        return static_cast<libc_types::u32>(cmd::get_error());
    });
    glw::trace::set_texture_probe(&trace_read_texture);
    glw::trace::set_framebuffer_probe(&trace_read_framebuffer);
    glw::trace::init();
#endif

    return std::nullopt;
}

void api::unload()
{
#if defined(GLW_ENABLE_TRACE)
    glw::trace::shutdown();
#endif

    debug().message("gleam::api::unload");
    // TODO: Maybe invalidate some state?
}

bool api::supports_extension(
    const std::set<string>& extensions, const string& ext)
{
    return extensions.contains(ext);
}

bool api::supports_extension(string const& ext)
{
    return m_extensions.contains(ext);
}

bool api::supports_render_format(
    features const& features, [[maybe_unused]] PixDesc const& fmt)
{
    if(!features.texture.internal_format_query)
        return false;

#if GLEAM_MAX_VERSION >= 0x420
    i32 supported = 0;
    auto [internal_fmt, _, __] =
        convert::to<group::internal_format>(fmt, features.texture);
    cmd::get_internalformativ(
        group::texture_target::renderbuffer,
        internal_fmt,
        group::internal_format_prop::framebuffer_renderable,
        semantic::SpanOne(supported));
    return supported == GL_TRUE;
#else
    return false;
#endif
}

std::string api_limits::get_all_limits() const
{
    // Enumerate all GL_MAX_ properties from GetPName
    std::array<i32, 4> values;
    constexpr i32      no_value  = -0xFFFFFF;
    const auto         to_string = [](std::array<i32, 4> const& values) {
        u32 num_values = 1;
        for(auto i : stl_types::range<u32>(4))
            if(values.at(i) != no_value)
                num_values = i + 1;
        if(num_values == 1)
            return std::to_string(values.at(0));
        std::string out = "[";
        for(auto i : stl_types::range<u32>(4))
        {
            if(values.at(i) == no_value)
                break;
            if(i != 0)
                out += ",";
            out += std::to_string(values.at(i));
        }
        out += "]";
        return out;
    };
    std::string out = "{";
    for(auto [property, name] : gl::limits::properties())
    {
        values = {{no_value, no_value, no_value, no_value}};
        cmd::get_integerv(
            property, semantic::SpanOver(values), gl::error_check::off);
        if(values[0] == no_value)
            continue;
        out.append(fmt::format("\"{}\":{},", name, to_string(values)));
    }
    if(out.back() == ',')
        out.erase(out.end() - 1);
    out += "}";
    return out;
}

struct downscaler_t
{
    std::shared_ptr<api::program_type> downscale; /*!< Simple passthrough */
    std::shared_ptr<api::buffer_type>  vertices;
    std::shared_ptr<api::vertex_type>  vao;
    std::shared_ptr<api::rendertarget_type> target;
    std::shared_ptr<sampler_t>              sampler; /*!< Bilinear sampler */
};

void api::alloc_downscaler()
{
    using typing::vector_types::Vecf2;
    using typing::vector_types::Vecf4;
    using namespace std::string_view_literals;

    m_downscaler            = std::make_shared<downscaler_t>();
    m_downscaler->downscale = alloc_program();
    m_downscaler->target    = alloc_rendertarget();
    m_downscaler->sampler   = std::make_shared<sampler_t>(
        m_features.texture, std::ref(*m_debug), textures::type::d2);
    m_downscaler->vao = alloc_vertex_array();
    m_downscaler->vertices =
        alloc_buffer(buffers::vertex, semantic::RSCA::ReadOnly);

    auto& vao = m_downscaler->vao;
    auto& vbo = m_downscaler->vertices;
    auto& rt  = m_downscaler->target;
    auto& prg = m_downscaler->downscale;
    auto& smp = m_downscaler->sampler;

    vbo->alloc();
    // Triangle fan quad
    vbo->commit(
        std::array<Vecf4, 4>{{
            {-1, 1, 0, 1},
            {-1, -1, 0, 0},
            {1, -1, 1, 0},
            {1, 1, 1, 1},
        }});
    vao->alloc();
    vao->add(
        vertex_attribute{
            .index = 0,
            .value =
                {
                    .stride = sizeof(Vecf4),
                    .count  = 2,
                },
        });
    vao->add(
        vertex_attribute{
            .index = 1,
            .value =
                {
                    .offset = sizeof(Vecf2),
                    .stride = sizeof(Vecf4),
                    .count  = 2,
                },
        });
    vao->set_buffer(buffers::vertex, vbo, 0);
    vao->set_attribute_names({
        {"pos", 0},
        {"tex", 1},
    });

    rt->alloc();
    smp->alloc();
    smp->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);

    prg->add(
        program_t::stage_t::Vertex,
        alloc_shader(
            R"(#version 100
precision highp float;
attribute vec2 pos;
attribute vec2 tex;
varying vec2 f_tex;
void main()
{
    f_tex = tex;
    gl_Position = vec4(pos.x, pos.y, 0.0, 1.0);
}
)"sv));
    prg->add(
        program_t::stage_t::Fragment,
        alloc_shader(
            R"(#version 100
precision highp float;
precision highp sampler2D;
varying vec2 f_tex;
uniform sampler2D source;
void main()
{
    gl_FragColor = vec4(texture2D(source, f_tex).rgb, 1.0);
}
)"sv));
    if(auto status = prg->compile(); status.has_error())
    {
        Coffee::Logging::cWarning(
            "Failed to compile downscale shader: {}", status.error());
    }

    debug().annotate(*rt, "gleam::downscaler_target");
    debug().annotate(*prg, "gleam::downscaler_program");
    debug().annotate(*vao, "gleam::downscaler_quad_vao");
    debug().annotate(*smp, "gleam::downscaler_sampler");
}

bool api::perform_downscale(
    std::weak_ptr<texture_t> source_,
    std::weak_ptr<texture_t> target_,
    size_2d<u32>             size,
    u32                      level)
{
    using typing::vector_types::Veci4;

    auto source = source_.lock();
    auto target = target_.lock();
    if(!source || !target)
        return false;

    if(!m_downscaler)
        alloc_downscaler();

    auto& rt = m_downscaler->target;

    target->alloc(size_3d<u32>{size.w, size.h, 1}, true);
    rt->attach(render_targets::attachment::color, *target, level);
    rt->resize(
        typing::geometry::rect<i32>{
            0, 0, static_cast<i32>(size.w), static_cast<i32>(size.h)});
    m_downscaler->sampler->rebind(source);

    submit(
        draw_command{
            .program       = m_downscaler->downscale,
            .vertices      = m_downscaler->vao,
            .render_target = m_downscaler->target,
            .call =
                draw_command::call_spec_t{
                    .mode = drawing::primitive::triangle_fan,
                },
            .data = {draw_command::data_t{.arrays = {.count = 4}}},
        },
        view_state{
            .view = Veci4(0u, 0u, size.w, size.h),
        },
        make_sampler_list(
            sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                uniform_key{"source"},
                m_downscaler->sampler,
            }));

    return true;
}

struct blitter_t
{
    std::shared_ptr<api::rendertarget_type> source;
    std::shared_ptr<api::rendertarget_type> target;
};

void api::alloc_blitter()
{
    // Blitter doesn't need to be allocated if we CopyImage*
    if(m_features.texture.image_copy)
        return;
    if(!m_features.rendertarget.blit)
    {
        Coffee::Logging::cWarning("Texture blit not supported, need CopyTexSubImage2D impl");
        return;
    }

    m_blitter = std::make_shared<blitter_t>();
    m_blitter->source = alloc_rendertarget();
    m_blitter->target = alloc_rendertarget();
    m_blitter->source->alloc();
    m_blitter->target->alloc();

    debug().annotate(*m_blitter->target, "blitter target");
}

bool api::perform_copy(
    std::weak_ptr<texture_t> source_,
    std::weak_ptr<texture_t> target_,
    u32                      level)
{
#if GLEAM_MAX_VERSION >= 0x430 || GLEAM_MAX_VERSION_ES >= 0x320
    if(m_features.texture.image_copy)
    {
        auto source = source_.lock();
        auto target = target_.lock();

        if(!source || !target)
            return false;

        auto src_size = source->size();
        auto trg_size = target->size();

        if(src_size.w > trg_size.w || src_size.h > trg_size.h)
            return false;

        cmd::copy_image_sub_data(
            source->m_handle,
            group::copy_image_sub_data_target::texture_2d,
            level,
            0,
            0,
            0,
            target->m_handle,
            group::copy_image_sub_data_target::texture_2d,
            0,
            0,
            0,
            0,
            src_size.w,
            src_size.h,
            1);
        return true;
    } else
#endif
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
        if(m_features.rendertarget.blit && m_blitter)
    {
        auto source = source_.lock();
        auto target = target_.lock();

        if(!source || !target)
            return false;

        auto src_size = source->size();
        auto trg_size = target->size();

        if(src_size.w > trg_size.w || src_size.h > trg_size.h)
            return false;

        auto read_binding = state::framebuffer_scope_t(
            group::framebuffer_target::read_framebuffer, m_blitter->source->m_handle);
        auto draw_binding = state::framebuffer_scope_t(
            group::framebuffer_target::draw_framebuffer, m_blitter->target->m_handle);

        /* Depth goes through a depth attachment: as colour the read
         * framebuffer is incomplete (WebGL has no image copy) */
        using typing::pixels::pix_fmt;
        auto const fmt     = source->m_format.pixfmt;
        bool const stencil = fmt == pix_fmt::Depth24Stencil8 || fmt == pix_fmt::Depth32FStencil8;
        bool const depth   = stencil || fmt == pix_fmt::Depth16 || fmt == pix_fmt::Depth24 ||
                           fmt == pix_fmt::Depth32 || fmt == pix_fmt::Depth16F || fmt == pix_fmt::Depth32F;
        auto const point   = stencil ? render_targets::attachment::depth_stencil
                             : depth ? render_targets::attachment::depth
                                     : render_targets::attachment::color;
        m_blitter->source->attach(point, *source, level);
        m_blitter->target->attach(point, *target, 0);

        cmd::bind_framebuffer(
            group::framebuffer_target::read_framebuffer, m_blitter->source->m_handle);
        cmd::bind_framebuffer(
            group::framebuffer_target::draw_framebuffer, m_blitter->target->m_handle);

        auto viewport = state::viewport_scope_t(
            typing::vector_types::Veci4{0, 0, src_size.w, src_size.h});

        cmd::blit_framebuffer(
            0, 0, src_size.w, src_size.h,
            0, 0, src_size.w, src_size.h,
            stencil ? group::clear_buffer_mask::depth_buffer_bit | group::clear_buffer_mask::stencil_buffer_bit
            : depth ? group::clear_buffer_mask::depth_buffer_bit
                    : group::clear_buffer_mask::color_buffer_bit,
            group::blit_framebuffer_filter::nearest);

        return true;
    } else
#endif
    {
        // TODO: This would be where we have an impl for GL ES 2
        // Using CopyTexSubImage2D with a framebuffer
        return false;
    }
}

} // namespace gleam
