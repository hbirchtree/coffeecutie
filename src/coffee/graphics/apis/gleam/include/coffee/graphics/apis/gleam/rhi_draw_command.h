#pragma once

#include <span>

#include <peripherals/semantic/enum/data_types.h>

#include "rhi_program.h"
#include "rhi_query.h"
#include "rhi_rendertarget.h"
#include "rhi_vertex.h"

namespace gleam {

struct sampler_t;
struct texture_t;

constexpr libc_types::i32 invalid_uniform = -1;

struct uniform_key
{
    std::string_view name;
    libc_types::i32  location{invalid_uniform};
};

struct depth_state
{
    using depth_range = std::optional<typing::vector_types::Vecd2>;
    depth_range range{};
    bool        reversed{false};
    bool        strict_greater{false};
};

struct depth_extended_state
{
    std::optional<bool> depth_write{true};
};

struct view_state
{
    using rect = std::optional<typing::vector_types::Veci4>;

    bool                       indexed{false};
    rect                       view{};
    rect                       scissor{};
    std::optional<depth_state> depth{std::nullopt};
};

/* A colour attachment the draw writes: fragment output `index` lands in
 * colour attachment `index`. Without any, only attachment 0 is written */
struct draw_buffer_t
{
    render_targets::attachment target{render_targets::attachment::color};
    u32                        index{0};
};

struct cull_state
{
    bool front_face{true};
    bool two_sided{false}; /*!< Cull neither */
};

struct blend_state
{
    bool additive{false};
    bool multiply{false};
    bool maximum{false};
    bool premultiplied{false}; /*!< src + dst * (1 - src.a) */
};

struct stencil_state
{
    enum class operation_t
    {
        noop,
        write,
        increment,
        decrement,
    };
    enum class condition_t
    {
        never,
        always,
        less,
        lequal,
        equal,
        gequal,
        greater,
        nequal,
    };

    operation_t depth_pass{operation_t::noop};
    operation_t depth_fail{operation_t::noop};
    operation_t fail{operation_t::noop};

    libc_types::u8 mask{0xFF};
    libc_types::u8 reference{0x0};
    condition_t    condition{condition_t::always};
};

template<typename UType>
struct uniform_pair
{
    template<typename SpanType>
    uniform_pair(uniform_key&& key, SpanType&& data)
        : key(key)
        , data(data)
    {
    }

    uniform_key           key;
    semantic::Span<UType> data;
};

template<typename SpanType>
uniform_pair(uniform_key&&, SpanType&&)
    -> uniform_pair<const typename SpanType::value_type>;

// using uniform_pair = std::pair<uniform_key, semantic::Span<UType>>;

template<typename... UType>
using uniform_list = std::tuple<uniform_pair<UType>...>;

template<typename... UType>
//
inline auto make_uniform_list(
    typing::graphics::ShaderStage stage, uniform_pair<UType>&&... uniforms)
    -> std::tuple<typing::graphics::ShaderStage, uniform_pair<UType>...>
{
    return std::
        make_tuple<typing::graphics::ShaderStage, uniform_pair<UType>...>(
            std::move(stage), std::move(uniforms)...);
}

struct buffer_definition_t
{
    typing::graphics::ShaderStage stage;
    uniform_key                   key;
    buffer_slice_t                buffer;
    size_t                        stride;
};

template<typename... Buffers>
requires(std::is_same_v<Buffers, buffer_definition_t> && ...)
//
inline auto make_buffer_list(Buffers&&... defs)
{
    std::vector<buffer_definition_t> definitions;
    (definitions.emplace_back(std::move(defs)), ...);
    return definitions;
}

using buffer_list = declreturntype(make_buffer_list<>);

using sampler_definition_t = std::tuple<
    typing::graphics::ShaderStage,
    uniform_key,
    std::shared_ptr<sampler_t>>;

struct raw_texture_t
{
    textures::type            type;
    u32                       handle{0};
    features::textures const& m_features;
};

using raw_texture_definition_t =
    std::tuple<typing::graphics::ShaderStage, uniform_key, raw_texture_t>;

template<typename... Samplers>
requires(std::is_same_v<Samplers, sampler_definition_t> && ...)
//
inline auto make_sampler_list(Samplers&&... defs)
{
    std::vector<sampler_definition_t> definitions;
    (definitions.emplace_back(std::move(defs)), ...);
    return definitions;
}

using sampler_list = declreturntype(make_sampler_list<>);

/*!
 * \brief A sampler whose texture is picked per draw, keyed on the draw's
 *        base instance.
 */
struct base_instance_sampler_t
{
    typing::graphics::ShaderStage stage{};
    uniform_key                   location{};
    std::shared_ptr<sampler_t>    sampler;

    std::span<std::shared_ptr<texture_t> const> textures;
    std::shared_ptr<texture_t>                  fallback;

    inline texture_t* resolve(libc_types::u32 draw_index) const
    {
        if(draw_index < textures.size() && textures[draw_index])
            return textures[draw_index].get();
        return fallback.get();
    }
};

struct base_instance_sampler_list
{
    std::vector<base_instance_sampler_t> slots;
    /* Lowest unit to bind at; samplers bound at fixed units do not advance
     * the running unit count, so a list sharing a program with them names
     * its shader binding here */
    libc_types::u32 first_unit{0};
};

template<typename... Textures>
requires(std::is_same_v<Textures, raw_texture_definition_t> && ...)
//
inline auto make_texture_list(Textures&&... defs)
{
    std::vector<raw_texture_definition_t> definitions;
    (definitions.emplace_back(std::move(defs)), ...);
    return definitions;
}

using texture_list = declreturntype(make_texture_list<>);

struct instance_texture_t
{
    typing::graphics::ShaderStage stage;
    uniform_key                   uniform;
    std::shared_ptr<sampler_t>    sampler;
    std::vector<texture_t*>       textures;
    bool                          base_instance{false};
};

template<typename... InstanceTextures>
requires(std::is_same_v<InstanceTextures, instance_texture_t> && ...)
inline auto make_instance_textures(InstanceTextures&&... defs)
{
    std::vector<instance_texture_t> definitions;
    (definitions.push_back(std::move(defs)), ...);
    return definitions;
}

using instance_texture_list = declreturntype(make_instance_textures<>);

struct draw_command
{
    using vertex_type =
#if GLEAM_MAX_VERSION_ES != 0x200 || defined(GL_OES_vertex_array_object)
        vertex_array_t;
#else
        vertex_array_legacy_t;
#endif
    using query_type =
#if GLEAM_MAX_VERSION_ES != 0x200
        query_t;
#else
        null_query_t;
#endif

    std::weak_ptr<program_t>      program;
    std::weak_ptr<vertex_type>    vertices;
    std::weak_ptr<rendertarget_t> render_target{};

    struct call_spec_t
    {
        bool indexed{false};
        bool instanced{false};

        drawing::primitive mode{drawing::primitive::triangle};
    } call;

    struct data_t
    {
        struct
        {
            u32 count{0};  /*!< Count of vertices */
            u32 offset{0}; /*!< Offset in vertices */
        } arrays{};

        struct
        {
            u32              count{0};         /*!< Count of elements */
            u64              offset{0};        /*!< Offset in bytes */
            u64              vertex_offset{0}; /*!< Offset in vertices */
            semantic::type_t type{semantic::type_t::u32};
        } elements{};

        struct
        {
            u32 count{1};
            u32 offset{0};
        } instances{};

        std::optional<std::string> debug_identifier;
    };

    std::vector<data_t>       data;
    std::shared_ptr<buffer_t> data_indirect{};
    /*! Indices in client memory instead of the vertex array's buffer (GL ES 2
     *  only): the elements' offsets are into this */
    std::span<const std::byte> client_elements{};

    std::weak_ptr<query_type> conditional_query{};
};

} // namespace gleam
