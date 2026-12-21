#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <peripherals/stl/tuple_foreach.h>
#include <peripherals/stl/tuple_slice.h>

#include <coffee/core/CDebug>

#include "glw/enums/TextureUnit.h"
#include "rhi_draw_command.h"
#include "rhi_features.h"
#include "rhi_program.h"
#include "rhi_texture.h"
#include "rhi_translate.h"
#include "rhi_versioning.h"

namespace gleam::detail {

struct uniform_location_undefined : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct unknown_shader_stage : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct shader_bookkeeping_t
{
    u32 draw_index{0};
    u32 buffer_idx{0};
    u32 sampler_idx{0};
    u32 view_idx{0};

    i32 instanceId{0};
    i32 baseInstance{0};

    typing::vector_types::Veci4 previous_viewport{};

    u32 draw_buffers{0}; /* Colour attachments asked for by draw_buffer_t */
};

inline i32 get_program_uniform_location(
    program_t&                    program,
    typing::graphics::ShaderStage stage,
    uniform_key const&            key)
{
    auto        ulocation = key.location;
    auto const& features  = program.m_features;
    if(ulocation != invalid_uniform && features.uniform_location)
    {
        /* An explicit layout(location=) only reserves the slot while the
         * uniform survives compilation. A shader variant that compiled it out
         * leaves the slot unclaimed, and writing there lands on whatever the
         * driver put in its place, so confirm the name is live first. Separable
         * programs keep the old path: the query would target the pipeline
         * rather than a stage. */
        if(features.separable_programs)
            return ulocation;
        auto& state = program.m_explicit_uniform_state;
        if(static_cast<size_t>(ulocation) >= state.size())
            state.resize(static_cast<size_t>(ulocation) + 1, 0);
        libc_types::u8& live = state[static_cast<size_t>(ulocation)];
        if(live == 0)
            live = cmd::get_uniform_location(program.m_handle, key.name) ==
                           invalid_uniform
                       ? 2
                       : 1;
        return live == 1 ? ulocation : invalid_uniform;
    }

    if(auto it = program.m_uniform_locations.find(key.name);
       it != program.m_uniform_locations.end())
        return it->second;

    if(features.separable_programs)
    {
        auto stageprogram = program.m_stages.find(stage);
        if(stageprogram == program.m_stages.end())
            Throw(unknown_shader_stage(
                "stage not defined in program: " +
                std::to_string(C_CAST<int>(stage))));
        ulocation =
            cmd::get_uniform_location(stageprogram->second->m_handle, key.name);
    } else
        ulocation = cmd::get_uniform_location(program.m_handle, key.name);

    program.m_uniform_locations[std::string(key.name)] = ulocation;

    //    if(ulocation == invalid_uniform)
    //        Throw(uniform_location_undefined(
    //            "uniform not found: "
    //            + std::string(key.name.begin(), key.name.end())));

    return ulocation;
}

inline i32 get_program_buffer_location(
    program_t const& /*program*/,
    typing::graphics::ShaderStage /*stage*/,
    uniform_key const& key)
{
    using namespace std::string_literals;

    if(key.location != invalid_uniform)
        return key.location;
    Throw(uniform_location_undefined(
        "buffer location must be specified: " +
        std::string(key.name.begin(), key.name.end())));
}

/* True if `location` already holds `data`; otherwise records it */
template<typename Span>
inline bool uniform_unchanged(program_t& program, i32 location, Span const& data)
{
    if(location < 0 || location >= 4096)
        return false;
    auto const* bytes = reinterpret_cast<std::byte const*>(data.data());
    auto const  size  = data.size() * sizeof(*data.data());
    auto&       cache = program.m_uniform_values;
    if(cache.size() <= static_cast<size_t>(location))
        cache.resize(static_cast<size_t>(location) + 1);
    auto& slot = cache[static_cast<size_t>(location)];
    if(slot.size() == size && std::memcmp(slot.data(), bytes, size) == 0)
        return true;
    slot.assign(bytes, bytes + size);
    return false;
}

template<typename T, int Num>
inline bool apply_single_uniform(
    program_t&                                                  program,
    typing::graphics::ShaderStage                               stage,
    uniform_pair<const typing::vectors::tmatrix<T, Num>> const& uniform)
{
    auto& [key, data] = uniform;
    auto ulocation    = get_program_uniform_location(program, stage, key);

    if(ulocation == invalid_uniform)
        return false;
    if(!program.m_features.separable_programs &&
       uniform_unchanged(program, ulocation, data))
        return true;

#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x310
    if(program.m_features.separable_programs)
        cmd::program_uniform(
            program.m_stages.find(stage)->second->m_handle,
            ulocation,
            false,
            std::move(data));
    else
#endif
        cmd::uniform(ulocation, false, std::move(data));
    return true;
}

template<typename T, int Num>
inline bool apply_single_uniform(
    program_t&                                                  program,
    typing::graphics::ShaderStage                               stage,
    uniform_pair<const typing::vectors::tvector<T, Num>> const& uniform)
{
    auto [key, data] = uniform;
    auto ulocation   = get_program_uniform_location(program, stage, key);

    if(ulocation == invalid_uniform)
        return false;
    if(!program.m_features.separable_programs &&
       uniform_unchanged(program, ulocation, data))
        return true;

#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x310
    if(program.m_features.separable_programs)
        cmd::program_uniform(
            program.m_stages.find(stage)->second->m_handle, ulocation, data);
    else
#endif
        cmd::uniform(ulocation, data);
    return true;
}

template<typename T>
requires(std::is_floating_point_v<T> || std::is_integral_v<T>)
//
inline bool apply_single_uniform(
    program_t&                    program,
    typing::graphics::ShaderStage stage,
    uniform_pair<const T> const&  uniform)
{
    auto [key, data] = std::tie(uniform.key, uniform.data);
    auto ulocation   = get_program_uniform_location(program, stage, key);

    if(ulocation == invalid_uniform)
        return false;
    if(!program.m_features.separable_programs &&
       uniform_unchanged(program, ulocation, data))
        return true;

#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x310
    if(program.m_features.separable_programs)
        cmd::program_uniform(
            program.m_stages.find(stage)->second->m_handle, ulocation, data);
    else
#endif
        cmd::uniform(ulocation, data);
    return true;
}

template<typename S, typename... UType>
requires semantic::concepts::graphics::detail::is_uniform_stage<S, UType...>
inline bool apply_command_modifier(
    program_t& program,
    shader_bookkeeping_t& /*bookkeeping*/,
    std::tuple<S, UType...>& uniforms)
{
    auto stage         = std::move(std::get<0>(uniforms));
    auto only_uniforms = stl_types::tuple::slice<1>(std::move(uniforms));
    stl_types::tuple::for_each(only_uniforms, [&program, &stage](auto& u) {
        apply_single_uniform(program, stage, u);
    });
    return true;
}

template<typename S, typename... UType>
requires semantic::concepts::graphics::detail::is_uniform_stage<S, UType...>
inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, std::tuple<S, UType...>&, u32, u32)
{
    return true;
}

template<typename S, typename... UType>
requires semantic::concepts::graphics::detail::is_uniform_stage<S, UType...>
inline void undo_command_modifier(
    program_t const&, shader_bookkeeping_t&, std::tuple<S, UType...>&&)
{
    // Nothing to do here
}

inline bool apply_command_modifier(
    program_t& program,
    shader_bookkeeping_t& /*bookkeeping*/,
    [[maybe_unused]] buffer_list&                       buffer_info,
    [[maybe_unused]] std::optional<std::pair<u32, u32>> span = {})
{
    if(!program.m_features.buffer_binding)
        return false;
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
    for(auto& buffer_def : buffer_info)
    {
        auto  binding = buffer_def.key.location;
        auto& buffer  = buffer_def.buffer;

        if(!buffer.valid())
            continue;

        const bool slow_map_opt = buffer.realize_contents();

        auto offset = buffer.m_offset;
        auto size   = buffer.m_size;

        u32 ubo_override_size = 0;

        if(buffer.m_type == buffers::type::constants)
        {
            u32 blk_idx  = 0;
            i32 blk_size = 0;
            if(auto it = program.m_buffer_locations.find(buffer_def.key.name);
               it == program.m_buffer_locations.end())
            {
                blk_idx = cmd::get_uniform_block_index(
                    program.m_handle, buffer_def.key.name);
                cmd::get_active_uniform_blockiv(
                    program.m_handle,
                    blk_idx,
                    group::uniform_block_prop::uniform_block_data_size,
                    semantic::SpanOne(blk_size));
                program.m_buffer_locations[std::string(buffer_def.key.name)] = {
                    blk_idx, blk_size};
            } else
                std::tie(blk_idx, blk_size) = it->second;
            if(blk_idx == std::numeric_limits<u32>::max())
                continue;
            /* Program state: re-set only when it changes */
            if(auto& bound = program.m_block_bindings[blk_idx]; bound != u32(binding) + 1)
            {
                cmd::uniform_block_binding(program.m_handle, blk_idx, binding);
                bound = u32(binding) + 1;
            }

            /* For UBOs it is unspecified to use a size smaller than
             * what the shader specifies */
            if(blk_size > 0)
                ubo_override_size = blk_size;
        }

        if(span.has_value() && buffer_def.stride != 0)
        {
            auto span_ = *span;
            offset += buffer_def.stride * span_.first;
            if(ubo_override_size > 0)
                size = ubo_override_size;
            else
                size = buffer_def.stride * span_.second;
        }

        /* In this case, we only put the part we're using in the actual buffer
         */
        if(slow_map_opt)
            offset = 0;

        if constexpr(compile_info::debug_mode)
        {
            if(ubo_override_size > 0 && buffer_def.stride == 0 &&
               size < ubo_override_size)
                Coffee::cWarning(
                    "Uniform block '{}' is declared as {} bytes by the shader, "
                    "but only {} bytes are bound. Strict drivers "
                    "(WebGL2/GLES3) "
                    "will reject the draw with GL_INVALID_OPERATION. "
                    "Commit/bind "
                    "at least the block's full std140 size.",
                    buffer_def.key.name,
                    ubo_override_size,
                    size);
        }

        cmd::bind_buffer_range(
            convert::to<group::buffer_target_arb>(buffer.m_type),
            binding,
            buffer.handle(),
            offset,
            size);
    }
    return true;
#else
    return false;
#endif
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, buffer_list&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const&, shader_bookkeeping_t&, buffer_list&&)
{
}

inline void apply_texture_filtering_opts(
    textures::type    target,
    typing::Filtering min_filter,
    typing::Filtering mag_filter)
{
    cmd::tex_parameter(
        convert::to(target),
        group::texture_parameter_name::texture_min_filter,
        static_cast<i32>(convert::to<group::sampler_parameter_i>(min_filter)));
    cmd::tex_parameter(
        convert::to(target),
        group::texture_parameter_name::texture_mag_filter,
        static_cast<i32>(convert::to<group::sampler_parameter_i>(mag_filter)));
}

inline void set_sampler_unit(
    program_t&                    program,
    typing::graphics::ShaderStage stage,
    uniform_key const&            key,
    u32                           index)
{
    auto [uname, ulocation] = key;
    /* Through the program's cache: without sampler bindings this runs per draw */
    if(ulocation == invalid_uniform)
        ulocation = get_program_uniform_location(program, stage, key);
    i32 uindex = static_cast<i32>(index);
    apply_single_uniform<i32>(
        program, stage, {{uname, ulocation}, SpanOne<const i32>(uindex)});
}

/* Without fixed bindings every sampler starts out on unit 0, and a draw with
 * two sampler types on a unit is refused: each gets a unit of its own, also
 * the ones a draw never sets */
inline void park_samplers(program_t& program)
{
    if(std::exchange(program.m_samplers_parked, true))
        return;
    i32 count = 0;
    cmd::get_programiv(program.m_handle, group::program_property_arb::active_uniforms, SpanOne(count));
    auto& units = program.m_sampler_units;
    for(i32 i = 0; i < count; i++)
    {
        std::array<char, 128> name{};
        i32                   length = 0, size = 0;
        GLenum                type = 0;
        cmd::get_active_uniform(
            program.m_handle, static_cast<u32>(i), length, size, type, semantic::Span<char>(name.data(), name.size()));
        switch(static_cast<group::uniform_type>(type))
        {
        case group::uniform_type::sampler_2d:
        case group::uniform_type::sampler_cube:
#if GLEAM_MAX_VERSION_ES != 0x200
        case group::uniform_type::sampler_3d:
        case group::uniform_type::sampler_2d_shadow:
        case group::uniform_type::sampler_2d_array:
        case group::uniform_type::sampler_2d_array_shadow:
        case group::uniform_type::sampler_cube_shadow:
#endif
            break;
        default:
            continue;
        }
        std::string_view const key(name.data(), static_cast<size_t>(length));
        if(std::any_of(units.begin(), units.end(), [key](auto const& u) { return u.first == key; }))
            continue;
        u32 unit = 0;
        while(std::any_of(units.begin(), units.end(), [unit](auto const& u) { return u.second == unit; }))
            unit++;
        units.emplace_back(std::string(key), unit);
        set_sampler_unit(program, typing::graphics::ShaderStage::Fragment, uniform_key{.name = key}, unit);
    }
}

inline void apply_sampler_uniform(
    program_t&                    program,
    typing::graphics::ShaderStage stage,
    uniform_key const&            key,
    u32                           index)
{
    /* One this draw leaves out keeps its unit, and a draw with two sampler
     * types on a unit is refused: they trade places */
    auto& units = program.m_sampler_units;
    auto  own   = std::find_if(units.begin(), units.end(), [&key](auto const& u) { return u.first == key.name; });
    if(own == units.end() || own->second != index)
    {
        auto const holder = std::find_if(
            units.begin(), units.end(), [index](auto const& u) { return u.second == index; });
        if(holder != units.end())
        {
            u32 spare = 0;
            if(own != units.end())
                spare = own->second;
            else
                while(std::any_of(units.begin(), units.end(), [spare](auto const& u) { return u.second == spare; }))
                    spare++;
            holder->second = spare;
            set_sampler_unit(program, stage, uniform_key{.name = holder->first}, spare);
        }
        if(own != units.end())
            own->second = index;
        else
            units.emplace_back(std::string(key.name), index);
    }
    set_sampler_unit(program, stage, key, index);
}

inline bool apply_command_modifier(
    program_t&            program,
    shader_bookkeeping_t& bookkeeping,
    sampler_list&         samplers)
{
    if(samplers.empty())
        return true;
    [[maybe_unused]] auto const& features =
        std::get<2>(samplers.at(0))->m_source.lock()->m_features;

#if GLEAM_MAX_VERSION >= 0x450
    if(features.dsa && false)
    {
        using typing::vector_types::Vecui2;

        std::vector<u32> texture_handles;
        std::vector<u32> sampler_handles;
        for(auto const& sampler : samplers)
        {
            auto [stage, locinfo, sampler_hnd] = sampler;
            texture_handles.push_back(sampler_hnd->m_source.lock()->m_handle);
            sampler_handles.push_back(sampler_hnd->m_handle);
        }
        auto first = bookkeeping.sampler_idx;
        cmd::bind_textures(first, texture_handles);
        cmd::bind_samplers(first, sampler_handles);
        bookkeeping.sampler_idx += static_cast<u32>(texture_handles.size());
        i32 i = 0;
        for(auto const& sampler : samplers)
        {
            auto [stage, locinfo, sampler_hnd] = sampler;
            apply_sampler_uniform(program, stage, locinfo, first + i++);
        }
    }
#endif

    if(!features.sampler_binding)
        park_samplers(program);

    for(auto const& sampler : samplers)
    {
        auto [stage, locinfo, sampler_hnd] = sampler;
        auto& texture                      = *sampler_hnd->m_source.lock();
        u32   index;
        if(features.sampler_binding)
            index = locinfo.location != -1 ? locinfo.location
                                           : bookkeeping.sampler_idx++;
        else
            index = bookkeeping.sampler_idx++;
        cmd::active_texture(group::texture_unit::texture0 + index);
        cmd::bind_texture(convert::to(texture.m_type), texture.m_handle);
#if GLEAM_MAX_VERSION_ES != 0x200
        if(features.samplers)
            cmd::bind_sampler(index, sampler_hnd->m_handle);
        else
#endif
        {
            apply_texture_filtering_opts(
                texture.m_type, sampler_hnd->m_min, sampler_hnd->m_mag);
        }
        // If sampler binding is not available we can't really guess uniform
        // location
        if(!features.sampler_binding)
            apply_sampler_uniform(
                program, stage, uniform_key{.name = locinfo.name}, index);
    }
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, sampler_list&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& bookkeeping,
    sampler_list&&        samplers)
{
    if(samplers.empty())
        return;
    auto first_source = std::get<2>(samplers.at(0))->m_source.lock();
    if(!first_source)
        return;
    auto const& features = first_source->m_features;

    u32 auto_units = 0;
    for(auto const& sampler : samplers)
    {
        auto const& locinfo = std::get<1>(sampler);
        if(!(features.sampler_binding && locinfo.location != -1))
            auto_units++;
    }
    u32 next_auto = bookkeeping.sampler_idx - auto_units;

    for(auto const& sampler : samplers)
    {
        auto const& locinfo     = std::get<1>(sampler);
        auto const& sampler_hnd = std::get<2>(sampler);
        u32         index = (features.sampler_binding && locinfo.location != -1)
                                ? static_cast<u32>(locinfo.location)
                                : next_auto++;

        auto source = sampler_hnd->m_source.lock();
        if(!source)
            continue;

        cmd::active_texture(group::texture_unit::texture0 + index);
        cmd::bind_texture(convert::to(source->m_type), 0);
#if GLEAM_MAX_VERSION_ES != 0x200
        if(features.samplers)
            cmd::bind_sampler(index, 0);
#endif
    }
    cmd::active_texture(group::texture_unit::texture0);
}

inline bool apply_command_modifier(
    program_t&            program,
    shader_bookkeeping_t& bookkeeping,
    texture_list&         textures)
{
    [[maybe_unused]] auto const& features =
        std::get<2>(textures.at(0)).m_features;
    if(textures.empty())
        return true;

#if GLEAM_MAX_VERSION >= 0x450
    if(features.dsa)
    {
        using typing::vector_types::Vecui2;

        std::vector<u32> texture_handles;
        for(auto const& texture : textures)
        {
            auto [stage, locinfo, texture_hnd] = texture;
            texture_handles.push_back(texture_hnd.handle);
        }
        auto first = bookkeeping.sampler_idx;
        cmd::bind_textures(first, texture_handles);
        bookkeeping.sampler_idx += static_cast<u32>(texture_handles.size());
        i32 i = 0;
        for(auto const& texture : textures)
        {
            auto [stage, locinfo, sampler_hnd] = texture;
            auto [uname, ulocation]            = locinfo;
            if(ulocation == invalid_uniform)
                ulocation = cmd::get_uniform_location(program.m_handle, uname);
            i32 uindex = first + i++;
            apply_single_uniform<i32>(
                program,
                stage,
                {{uname, ulocation}, SpanOne<const i32>(uindex)});
        }
    }
#endif

    for(auto const& texture : textures)
    {
        auto [stage, locinfo, texture_hnd] = texture;
        auto [uname, ulocation]            = locinfo;
        auto index                         = bookkeeping.sampler_idx++;

        if(ulocation == invalid_uniform)
            ulocation = cmd::get_uniform_location(program.m_handle, uname);

        cmd::active_texture(group::texture_unit::texture0 + index);
        cmd::bind_texture(convert::to(texture_hnd.type), texture_hnd.handle);
        i32 uindex = index;
        apply_single_uniform<i32>(
            program, stage, {{uname, ulocation}, SpanOne<const i32>(uindex)});
    }
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, texture_list&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t&, shader_bookkeeping_t& bookkeeping, texture_list&& textures)
{
    u32 index = bookkeeping.sampler_idx - static_cast<u32>(textures.size());
    for(auto const& texture : textures)
    {
        auto const& texture_hnd = std::get<2>(texture);
        cmd::active_texture(group::texture_unit::texture0 + index);
        cmd::bind_texture(convert::to(texture_hnd.type), 0);
        index++;
    }
    if(!textures.empty())
        cmd::active_texture(group::texture_unit::texture0);
}

inline bool apply_command_modifier(
    program_t&, shader_bookkeeping_t&, instance_texture_list&)
{
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t& program,
    shader_bookkeeping_t&,
    instance_texture_list& textures,
    u32                    base_instance,
    u32                    instance)
{
    // This codepath is meant for OpenGL ES 2.0
    // Application to systems with functional sampler type is not included
    for(auto const& def : textures)
    {
        auto texture =
            def.textures.at(def.base_instance ? base_instance : instance);
        if(!texture)
            continue;
        auto const& sampler = *def.sampler;
        cmd::active_texture(
            group::texture_unit::texture0 + def.uniform.location);
        cmd::bind_texture(convert::to(texture->m_type), texture->m_handle);
        apply_texture_filtering_opts(
            texture->m_type, sampler.m_min, sampler.m_mag);
        apply_sampler_uniform(
            program,
            def.stage,
            uniform_key{.name = def.uniform.name},
            def.uniform.location);
    }

    return true;
}

inline void undo_command_modifier(
    program_t const&, shader_bookkeeping_t&, instance_texture_list&& textures)
{
    /* ES 2.0 path: units come straight from the uniform locations */
    for(auto const& def : textures)
    {
        auto texture = def.textures.empty() ? nullptr : def.textures.front();
        if(!texture)
            continue;
        cmd::active_texture(
            group::texture_unit::texture0 + def.uniform.location);
        cmd::bind_texture(convert::to(texture->m_type), 0);
    }
    if(!textures.empty())
        cmd::active_texture(group::texture_unit::texture0);
}

/*! Whether reversed depth is stored as clip space z (clip control); else it
 * is the usual (z + 1) / 2 */
inline bool depth_zero_to_one([[maybe_unused]] features::programs const& features)
{
#if GLEAM_MAX_VERSION >= 0x450
    return features.dsa;
#else
    return false;
#endif
}

inline bool apply_command_modifier(
    program_t const&      program,
    shader_bookkeeping_t& bookkeeping,
    view_state&           view_info)
{
    using typing::vector_types::Vecf2;
    using typing::vector_types::Veci2;

    if(bookkeeping.view_idx > 0 && !view_info.indexed)
        return false;

    auto const& features = program.m_features;

#if GLEAM_MAX_VERSION >= 0x410
    if(view_info.indexed)
    {
        if(auto view = view_info.view; view)
            cmd::viewport_indexedf(
                bookkeeping.view_idx,
                Vecf2(view->x, view->y),
                Vecf2(view->z, view->w));
        if(auto view = view_info.scissor; view)
        {
            cmd::enable(group::enable_cap::scissor_test);
            cmd::scissor_indexed(
                bookkeeping.view_idx,
                view->x,
                view->y,
                Veci2{view->z, view->w});
        }
        if(auto depth = view_info.depth; depth)
        {
            cmd::enable(group::enable_cap::depth_test);
            cmd::depth_range_indexed(
                bookkeeping.view_idx, depth->range->x, depth->range->y);
        }
        bookkeeping.view_idx++;
    } else
#endif
    {
        if(auto view = view_info.view; view)
        {
            cmd::get_integerv(
                group::get_prop::viewport,
                Span<i32>(&bookkeeping.previous_viewport[0], 4));
            cmd::viewport(Veci2{view->x, view->y}, Veci2{view->z, view->w});
        }
        if(auto view = view_info.scissor; view)
        {
            cmd::enable(group::enable_cap::scissor_test);
            cmd::scissor(Veci2{view->x, view->y}, Veci2{view->z, view->w});
        }
        if(auto depth_ = view_info.depth; depth_.has_value())
        {
            auto const& depth = *depth_;
            cmd::enable(group::enable_cap::depth_test);
            if(depth.range)
            {
#if GLEAM_MAX_VERSION >= 0x100
                cmd::depth_range(depth.range->x, depth.range->y);
#else
                cmd::depth_rangef(depth.range->x, depth.range->y);
#endif
            }
            bool const clip_avail = depth_zero_to_one(features);
#if GLEAM_MAX_VERSION >= 0x450
            if(depth.reversed && clip_avail)
                cmd::clip_control(
                    group::clip_control_origin::lower_left,
                    group::clip_control_depth::zero_to_one);
#endif
            cmd::depth_func(
                !depth.reversed        ? group::depth_function::less
                : clip_avail           ? group::depth_function::gequal
                : depth.strict_greater ? group::depth_function::greater
                                       : group::depth_function::gequal);
        }
    }

    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, view_state&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const&      program,
    shader_bookkeeping_t& bookkeeping,
    view_state&&          view_info)
{
    if(view_info.scissor.has_value())
        cmd::disable(group::enable_cap::scissor_test);
    if(view_info.depth.has_value())
    {
        cmd::disable(group::enable_cap::depth_test);
        if(view_info.depth->range && !view_info.indexed)
        {
#if GLEAM_MAX_VERSION >= 0x100
            cmd::depth_range(0.0, 1.0);
#else
            cmd::depth_rangef(0.f, 1.f);
#endif
        }
        if(view_info.depth->reversed)
        {
            cmd::depth_func(group::depth_function::less);
#if GLEAM_MAX_VERSION >= 0x450
            if(program.m_features.dsa)
                cmd::clip_control(
                    group::clip_control_origin::lower_left,
                    group::clip_control_depth::negative_one_to_one);
#endif
        }
    }
    if(view_info.view.has_value())
        cmd::viewport(
            Veci2{},
            Veci2{
                bookkeeping.previous_viewport[2],
                bookkeeping.previous_viewport[3]});
}

inline bool apply_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    depth_extended_state& depth_info)
{
    if(depth_info.depth_write.has_value())
        cmd::depth_mask(depth_info.depth_write.value());
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, depth_extended_state&, u32, u32)
{
    return true;
}

inline bool undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    depth_extended_state&& depth_info)
{
    if(depth_info.depth_write.has_value())
        cmd::depth_mask(true);
    return true;
}

inline bool apply_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    cull_state& view_info)
{
    if(view_info.two_sided)
        return true;
    cmd::enable(group::enable_cap::cull_face);
    cmd::cull_face(
        view_info.front_face ? group::triangle_face::front
                             : group::triangle_face::back);
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, cull_state&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    cull_state&& /*view_info*/)
{
    cmd::disable(group::enable_cap::cull_face);
}

inline bool apply_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& bookkeeping,
    draw_buffer_t&        buffer)
{
    if(buffer.target == render_targets::attachment::color && buffer.index < 32)
        bookkeeping.draw_buffers |= 1u << buffer.index;
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, draw_buffer_t&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& bookkeeping,
    draw_buffer_t&& /*buffer*/)
{
#if GLEAM_MAX_VERSION >= 0x200 || GLEAM_MAX_VERSION_ES >= 0x300
    /* Attachment 0 alone is what the framebuffer already does */
    if(bookkeeping.draw_buffers <= 1)
        return;
    bookkeeping.draw_buffers = 0;
    std::array<group::draw_buffer_mode, 1> const only_first{
        static_cast<group::draw_buffer_mode>(GL_COLOR_ATTACHMENT0)};
    cmd::draw_buffers(std::span<group::draw_buffer_mode const>(only_first));
#endif
}

/* Points the draw buffers at the attachments draw_buffer_t asked for, with
 * GL_NONE in the gaps: ES 3.0 wants output i in attachment i or nowhere */
inline void apply_draw_buffers([[maybe_unused]] shader_bookkeeping_t const& bookkeeping)
{
#if GLEAM_MAX_VERSION >= 0x200 || GLEAM_MAX_VERSION_ES >= 0x300
    if(bookkeeping.draw_buffers <= 1)
        return;
    std::array<group::draw_buffer_mode, 32> buffers{};
    u32                                     count = 0;
    for(u32 i = 0; i < 32; i++)
        if((bookkeeping.draw_buffers >> i) & 1)
        {
            for(; count < i; count++)
                buffers[count] = static_cast<group::draw_buffer_mode>(GL_NONE);
            buffers[count++] = static_cast<group::draw_buffer_mode>(GL_COLOR_ATTACHMENT0 + i);
        }
    cmd::draw_buffers(std::span<group::draw_buffer_mode const>(buffers.data(), count));
#endif
}

inline bool apply_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    blend_state& view_info)
{
    cmd::enable(group::enable_cap::blend);
#if GLEAM_MAX_VERSION >= 0x140 || GLEAM_MAX_VERSION_ES >= 0x300
    if(view_info.maximum)
    {
        /* component_max: result = max(src, dst). Equation is global state,
         * so the other branches reset it to func_add below. */
        cmd::blend_equation(group::blend_equation_mode_ext::max);
        cmd::blend_func(
            group::blending_factor::one, group::blending_factor::one);
        return true;
    }
    cmd::blend_equation(group::blend_equation_mode_ext::func_add);
#endif
    if(view_info.additive)
    {
        cmd::blend_func(
            group::blending_factor::src_alpha, group::blending_factor::one);
    } else if(view_info.premultiplied)
    {
        cmd::blend_func(
            group::blending_factor::one,
            group::blending_factor::one_minus_src_alpha);
    } else if(view_info.multiply)
    {
        cmd::blend_func(
            group::blending_factor::dst_color,
            group::blending_factor::one_minus_src_alpha);
    } else
        cmd::blend_func(
            group::blending_factor::src_alpha,
            group::blending_factor::one_minus_src_alpha);
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, blend_state&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    blend_state&& view_info)
{
    /* Restore default equation so a GL_MAX pass can't leak into later
     * blend users (UI, post-process). */
#if GLEAM_MAX_VERSION >= 0x140 || GLEAM_MAX_VERSION_ES >= 0x300
    if(view_info.maximum)
        cmd::blend_equation(group::blend_equation_mode_ext::func_add);
#endif
    cmd::disable(group::enable_cap::blend);
}

inline bool apply_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    stencil_state& stencil)
{
    cmd::enable(group::enable_cap::stencil_test);

    const auto op_to_enum = [](stencil_state::operation_t op) {
        using op_t = stencil_state::operation_t;
        switch(op)
        {
        case op_t::noop:
            return group::stencil_op::keep;
        case op_t::write:
            return group::stencil_op::replace;
        case op_t::increment:
            return group::stencil_op::incr;
        case op_t::decrement:
            return group::stencil_op::decr;
        default:
            return group::stencil_op::keep;
        }
    };
    const auto cond_to_enum = [](stencil_state::condition_t cond) {
        using cond_t = stencil_state::condition_t;
        switch(cond)
        {
        case cond_t::never:
            return group::stencil_function::never;
        case cond_t::always:
            return group::stencil_function::always;
        case cond_t::less:
            return group::stencil_function::less;
        case cond_t::lequal:
            return group::stencil_function::lequal;
        case cond_t::equal:
            return group::stencil_function::equal;
        case cond_t::gequal:
            return group::stencil_function::gequal;
        case cond_t::greater:
            return group::stencil_function::greater;
        case cond_t::nequal:
            return group::stencil_function::notequal;
        default:
            return group::stencil_function::always;
        }
    };

    cmd::stencil_func(
        cond_to_enum(stencil.condition), stencil.reference, stencil.mask);
    cmd::stencil_op(
        op_to_enum(stencil.fail),
        op_to_enum(stencil.depth_fail),
        op_to_enum(stencil.depth_pass));

    return true;
}

inline bool apply_command_modifier_per_call(
    program_t const&, shader_bookkeeping_t&, stencil_state&, u32, u32)
{
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    stencil_state&& /*view_info*/)
{
    cmd::disable(group::enable_cap::stencil_test);
}

/* base_instance_sampler_list: the texture behind each sampler is chosen per
 * draw. */
inline bool apply_command_modifier(
    program_t&                  program,
    shader_bookkeeping_t&       bookkeeping,
    base_instance_sampler_list& list)
{
    if(list.slots.empty())
        return true;

    list.first_unit = std::max(list.first_unit, bookkeeping.sampler_idx);
    u32 index       = list.first_unit;

    for(auto const& slot : list.slots)
    {
        /* Whatever binds here is a placeholder for draws that never resolve
         * to a texture */
        if(auto* tex = slot.resolve(0); tex)
        {
            cmd::active_texture(group::texture_unit::texture0 + index);
            cmd::bind_texture(convert::to(tex->m_type), tex->m_handle);
#if GLEAM_MAX_VERSION_ES != 0x200
            if(tex->m_features.samplers && slot.sampler)
                cmd::bind_sampler(index, slot.sampler->m_handle);
#endif
        }
        apply_sampler_uniform(program, slot.stage, slot.location, index);
        index++;
    }
    bookkeeping.sampler_idx = index;
    return true;
}

inline bool apply_command_modifier_per_call(
    program_t&,
    shader_bookkeeping_t&       bookkeeping,
    base_instance_sampler_list& list,
    u32 /*base_instance*/,
    u32 /*instance_id*/)
{
    u32 index = list.first_unit;
    for(auto const& slot : list.slots)
    {
        auto* tex = slot.resolve(bookkeeping.draw_index);
        if(!tex)
        {
            index++;
            continue;
        }
        cmd::active_texture(group::texture_unit::texture0 + index);
        cmd::bind_texture(convert::to(tex->m_type), tex->m_handle);
#if GLEAM_MAX_VERSION_ES != 0x200
        if(!tex->m_features.samplers)
#endif
            if(slot.sampler)
                apply_texture_filtering_opts(
                    tex->m_type, slot.sampler->m_min, slot.sampler->m_mag);
        index++;
    }
    return true;
}

inline void undo_command_modifier(
    program_t const& /*program*/,
    shader_bookkeeping_t& /*bookkeeping*/,
    base_instance_sampler_list&& list)
{
    /* first_unit and the slot count give the exact run of units this bound */
    u32 index = list.first_unit;
    for(auto const& slot : list.slots)
    {
        if(auto* tex = slot.resolve(0); tex)
        {
            cmd::active_texture(group::texture_unit::texture0 + index);
            cmd::bind_texture(convert::to(tex->m_type), 0);
#if GLEAM_MAX_VERSION_ES != 0x200
            if(tex->m_features.samplers && slot.sampler)
                cmd::bind_sampler(index, 0);
#endif
        }
        index++;
    }
    if(!list.slots.empty())
        cmd::active_texture(group::texture_unit::texture0);
}

} // namespace gleam::detail
