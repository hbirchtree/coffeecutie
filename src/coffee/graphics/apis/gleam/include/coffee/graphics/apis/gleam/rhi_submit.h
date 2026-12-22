#pragma once

#include "rhi.h"
#include "rhi_compat.h"
#include "rhi_translate.h"
#include "rhi_uniforms.h"

namespace gleam {
namespace detail {

std::string_view draw_error_to_string(error e);

std::optional<error> evaluate_draw_state(
    api_limits const&   limits,
    const workarounds&  workarounds,
    draw_command const& command);

inline constexpr auto unsupported_drawcall()
{
    using namespace std::string_view_literals;
    return std::make_tuple(
        error::no_implementation_for_draw_call,
        "draw call not implemented on this api"sv);
}

void compute_ubo_instance(
    buffer_list*          buffers,
    std::pair<u32, u32>&  span,
    shader_bookkeeping_t& bookkeeping,
    u32                   ubo_alignment);

std::optional<std::tuple<error, std::string_view>> legacy_draw(
    draw_command::call_spec_t const& call,
    draw_command::data_t const&      data,
    features const&                  features);

std::optional<std::tuple<error, std::string_view>> direct_draw(
    draw_command::call_spec_t const& call,
    draw_command::data_t const&      data,
    shader_bookkeeping_t&            bookkeeping,
    workarounds const&               workarounds,
    features const&                  features);

size_t element_size(draw_command::data_t const& data);

#if GLEAM_MAX_VERSION_ES != 0x200
union alignas(4) indirect_command_buffer
{
    struct elements_indirect_t
    {
        u32 count;
        u32 instanceCount;
        u32 first;
        i32 baseVertex;
        u32 baseInstance;
    } elements;

    struct arrays_indirect_t
    {
        u32 count;
        u32 instanceCount;
        u32 first;
        u32 baseInstance;
    } arrays;
};

void create_draw(
    draw_command::call_spec_t const& call,
    draw_command::data_t const&      data,
    indirect_command_buffer*         buffer);

void indirect_draw(
    [[maybe_unused]] draw_command::call_spec_t const& call,
    [[maybe_unused]] draw_command::data_t const&      data,
    [[maybe_unused]] circular_buffer_t&               buffer);

void multi_indirect_draw(
    [[maybe_unused]] draw_command::call_spec_t const&    call,
    [[maybe_unused]] decltype(draw_command::data) const& data,
    [[maybe_unused]] circular_buffer_t&                  buffer);
#endif

} // namespace detail

template<typename... MList>
inline optional<tuple<error, std::string_view>> api::submit(
    draw_command const& command, MList&&... modifiers)
{
    using namespace std::string_view_literals;

    auto const& call          = command.call;
    auto        data          = command.data;
    auto        program       = command.program.lock();
    auto        render_target = command.render_target.expired()
                                    ? default_rendertarget()
                                    : command.render_target.lock();
    auto        vao           = command.vertices.lock();

    /* Empty draws are no-ops; Adreno logs a warning for each */
    std::erase_if(data, [&call](auto const& d) {
        return (call.indexed ? d.elements.count : d.arrays.count) == 0 ||
               (call.instanced && d.instances.count == 0);
    });
    if(data.empty())
        return std::nullopt;

    if(!program)
        return std::make_tuple(error::no_program, "program is null");

#if defined(GL_KHR_parallel_shader_compile)
    if(program->m_async_waiting)
    {
        if(program->m_error_state)
        {
            usage().draw.failed_draws++;
            return std::make_tuple(
                error::program_error_state, "program is in error state");
        }
        auto res = program->check_async_ready();
        if(res.has_error())
        {
            program->m_error_state      = true;
            [[maybe_unused]] auto error = std::get<0>(res.error());
            debug().message(error, group::debug_severity::high);
            usage().draw.failed_draws++;
            usage().draw.failed_async_compiles++;
            Coffee::cWarning(
                "Program link error:\n{}", std::get<0>(res.error()));
            return std::make_tuple(
                error::async_shader_compile_failed, "program linking failed");
        } else if(!res.value())
        {
            // True means it's done compiling, false means we're waiting
            return std::nullopt;
        }
        usage().draw.async_compiles++;
    }
#endif

    [[maybe_unused]] auto _ = debug().scope();

    const bool change_render_target = !m_workarounds.draw.slow_state_changes ||
                                      render_target.get() != draw_cache.last_fb;
    const bool change_program = !m_workarounds.draw.slow_state_changes ||
                                program.get() != draw_cache.last_program;
    const bool change_vao = !m_workarounds.draw.slow_state_changes ||
                            vao.get() != draw_cache.last_vao;

    if(change_render_target)
    {
        usage().draw.framebuffers_bound++;
        draw_cache.last_fb = render_target.get();
        render_target->internal_bind(
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
            group::framebuffer_target::draw_framebuffer);
#else
            group::framebuffer_target::framebuffer);
#endif
    }

    const bool uses_baseinstance = stl_types::any_of(
        data, [](auto const& d) { return d.instances.offset > 0; });
    const bool uses_ubo_advancing = [&modifiers...]() {
        bool result = false;
        stl_types::for_each_if_type<buffer_list>(
            [&result](buffer_list const& list) {
                for(auto const& buffer : list)
                    if(buffer.buffer.m_type == buffers::type::constants)
                    {
                        if(buffer.stride == 0)
                            continue;

                        result = true;
                        break;
                    }
            },
            modifiers...);
        return result;
    }() && m_workarounds.draw.advance_ubos_by_baseinstance;
    const bool uses_per_draw_textures = [&modifiers...]() {
        bool result = false;
        stl_types::for_each_if_type<base_instance_sampler_list>(
            [&result](base_instance_sampler_list const& list) {
                if(!list.slots.empty())
                    result = true;
            },
            modifiers...);
        return result;
    }();
    const bool uses_vertex_offset =
        (call.indexed &&
         stl_types::any_of(
             data,
             [](auto const& d) { return d.elements.vertex_offset > 0; })) ||
        draw_cache.vertex_offset_changed ||
        (m_workarounds.draw.emulated_vertex_offset && vao &&
         vao->m_applied_vertex_offset != 0);
    draw_cache.vertex_offset_changed =
        uses_vertex_offset && m_workarounds.draw.slow_state_changes;
    /* Client-side indices only exist in GL ES 2.0; anywhere else the offset
     * would be read from whatever buffer is bound */
    if(!command.client_elements.empty() &&
       !(m_api_type == api_type_t::es && m_api_version == 0x200))
        Throw(undefined_behavior("client_elements used outside GL ES 2.0"));
    if(m_api_type == api_type_t::es && uses_baseinstance &&
       !m_workarounds.draw.emulated_base_instance)
    {
        usage().draw.failed_draws++;
        return std::make_tuple(
            error::no_implementation_for_draw_call,
            "baseinstance not enabled in GL ES"sv);
    }
    if(m_api_type == api_type_t::es && m_api_version == 0x200 &&
       call.instanced && !m_workarounds.draw.emulated_instance_id)
    {
        usage().draw.failed_draws++;
        return std::make_tuple(
            error::no_implementation_for_draw_call,
            "instancing not enabled in GL ES 2.0"sv);
    }
    if(m_api_type == api_type_t::es && m_api_version <= 0x300 &&
       uses_vertex_offset && !m_workarounds.draw.emulated_vertex_offset &&
       !(m_features.draw.oes.draw_elements_base_vertex ||
         m_features.draw.ext.draw_elements_base_vertex))
    {
        usage().draw.failed_draws++;
        return std::make_tuple(
            error::no_implementation_for_draw_call,
            "base vertex not enabled in GL ES 3.0 and below"sv);
    }

    if(!program || program->m_handle == 0)
    {
        usage().draw.failed_draws++;
        return std::make_tuple(error::no_program, "no program provided");
    }

    if(!vao)
    {
        usage().draw.failed_draws++;
        return std::make_tuple(error::no_data, "no vertex data provided");
    }

    std::shared_ptr<buffer_t> element_buf;
#if GLEAM_MAX_VERSION_ES != 0x200
    if(m_features.vertex.layout_binding && !vao->m_forced_attribute_names)
    {
        usage().draw.vaos_bound++;
        if(draw_cache.last_vao != vao.get())
        {
            draw_cache.last_vao = vao.get();
            draw_cache.last_vertex_offset =
                std::numeric_limits<libc_types::u32>::max();
        }
        cmd::bind_vertex_array(vao->m_handle);
        vao->m_applied_vertex_offset = 0;
    } else if(m_features.vertex.vertex_arrays)
    {
        while(!m_features.vertex.layout_binding ||
              m_workarounds.draw.force_vertex_attrib_names ||
              vao->m_forced_attribute_names)
        {
            if(program->m_attribute_names == vao->m_attribute_names)
                break;
            program->relink(vao->m_attribute_names);
            /* Linking in the background; drawn once it is done */
            if(program->m_async_waiting)
                return std::nullopt;
            break;
        }
        cmd::bind_vertex_array(vao->m_handle);
        vao->m_applied_vertex_offset = 0;
    } else
#endif
        if(change_vao)
    {
        using buffer_target = group::buffer_target_arb;

        draw_cache.last_vao = vao.get();
        if(program->m_attribute_names != vao->m_attribute_names)
        {
            program->relink(vao->m_attribute_names);
            if(program->m_async_waiting)
            {
                draw_cache.last_vao = nullptr;
                return std::nullopt;
            }
        }
        for(auto const& attrib : vao->m_attributes)
        {
            if(vao->m_buffers.at(attrib.buffer.id).expired())
            {
                // TODO: Add warning
                continue;
            }
            cmd::enable_vertex_attrib_array(attrib.index);
            cmd::bind_buffer(
                buffer_target::array_buffer,
                vao->m_buffers.at(attrib.buffer.id).lock()->m_handle);
            detail::vertex_setup_attribute(m_features.vertex, attrib);
        }
        /* Attribute pointers were just re-established at base offset 0. */
        draw_cache.last_vertex_offset = 0;
        vao->m_applied_vertex_offset  = 0;

        if(!command.client_elements.empty())
            cmd::bind_buffer(buffer_target::element_array_buffer, 0);
        else if(!vao->m_element_buffer.expired())
        {
            element_buf = vao->m_element_buffer.lock();
            cmd::bind_buffer(
                buffer_target::element_array_buffer, element_buf->m_handle);
        }
    } else
    {
        using buffer_target = group::buffer_target_arb;
        if(program->m_attribute_names != vao->m_attribute_names)
        {
            program->relink(vao->m_attribute_names);
            if(program->m_async_waiting)
                return std::nullopt;
        }
        if(!command.client_elements.empty())
            cmd::bind_buffer(buffer_target::element_array_buffer, 0);
        else if(!vao->m_element_buffer.expired())
            cmd::bind_buffer(
                buffer_target::element_array_buffer,
                vao->m_element_buffer.lock()->m_handle);
    }

    if(change_program)
    {
        usage().draw.programs_bound++;
        draw_cache.last_program = program.get();
        cmd::use_program(program->m_handle);
    }

    // Don't repeat this work from earlier
    /* Only takes effect at the next link; a program already linked with
     * these names has them */
    if((change_program || change_vao) && !m_workarounds.draw.slow_state_changes &&
       (m_features.program.separable_programs ||
        program->m_attribute_names != vao->m_attribute_names))
    {
        u32 vertex_program =
            m_features.program.separable_programs
                ? program->m_stages.at(program_t::stage_t::Vertex)->m_handle
                : program->m_handle;
        for(auto const& attrib : vao->m_attribute_names)
            cmd::bind_attrib_location(
                vertex_program, attrib.second, attrib.first);
    }

    /* Validate the state of the draw calls to see if there is anything that the
     * implementation will *definitely* fail on */
    if constexpr(compile_info::debug_mode)
    {
        if(auto error =
               detail::evaluate_draw_state(m_limits, m_workarounds, command);
           error.has_value())
        {
            usage().draw.failed_draws++;
            return std::make_tuple(
                *error, detail::draw_error_to_string(*error));
        }
    }

    detail::shader_bookkeeping_t bookkeeping{};
    (detail::apply_command_modifier(*program, bookkeeping, modifiers), ...);
    detail::apply_draw_buffers(bookkeeping);

    std::function<void()> apply_instance_id = []() {};
    std::function<draw_command::data_t(draw_command::data_t const&)>
        apply_base_instance =
            [](draw_command::data_t const& d) -> draw_command::data_t {
        return d;
    };
    std::function<void(u32)>      apply_vertex_offset = [](u32) {};
    std::function<void(u32, u32)> apply_ubo_offset    = [](u32, u32) {};

    if(m_workarounds.draw.emulated_instance_id)
    {
        if constexpr(compile_info::debug_mode)
        {
            auto loc = detail::get_program_uniform_location(
                *program, program_t::stage_t::Vertex, {"glw_InstanceID"sv});
            if(loc == invalid_uniform)
                debug().message(
                    "uniform 'glw_InstanceID' not located with emulated InstanceID enabled"sv);
        }
        apply_instance_id = [&bookkeeping, &program]() {
            auto instanceUniform = make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                uniform_pair{
                    {"glw_InstanceID"sv},
                    SpanOne<const i32>(bookkeeping.instanceId),
                });
            detail::apply_command_modifier(
                *program, bookkeeping, instanceUniform);
        };
    }
    const bool legacy_draw_only =
        m_api_type == api_type_t::es && m_api_version == 0x200;

    if((m_workarounds.draw.emulated_base_instance || uses_ubo_advancing) &&
       (uses_baseinstance || !legacy_draw_only))
    {
        if constexpr(compile_info::debug_mode)
        {
            auto loc = detail::get_program_uniform_location(
                *program, program_t::stage_t::Vertex, {"glw_BaseInstance"sv});
            if(loc == invalid_uniform && uses_baseinstance)
                debug().message(
                    "uniform 'glw_BaseInstance' not located with emulated BaseInstance enabled"sv);
        }
        /* Looked up once: core GL reads gl_BaseInstance and has no uniform */
        bool const has_base_uniform =
            detail::get_program_uniform_location(
                *program, program_t::stage_t::Vertex, {"glw_BaseInstance"sv}) !=
            invalid_uniform;
        apply_base_instance = [&bookkeeping, &program, has_base_uniform](
                                  draw_command::data_t const& data) {
            if(has_base_uniform)
            {
                auto baseUniform = make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    uniform_pair{
                        {"glw_BaseInstance"sv},
                        SpanOne<const i32>(bookkeeping.baseInstance),
                    });
                detail::apply_command_modifier(
                    *program, bookkeeping, baseUniform);
            }
            auto data_updated             = data;
            data_updated.instances.offset = bookkeeping.baseInstance;
            return data_updated;
        };
    }
    if(m_workarounds.draw.emulated_vertex_offset && uses_vertex_offset)
    {
        apply_vertex_offset = [this, &vao](u32 offset) {
            if(vao->m_applied_vertex_offset == offset)
                return;
#if GLEAM_MAX_VERSION_ES != 0x200
            /* One bind instead of re-pointing every attribute */
            if(u32 const handle = offset ? vao->offset_array(offset) : u32(vao->m_handle))
            {
                cmd::bind_vertex_array(handle);
                vao->m_applied_vertex_offset = offset;
                return;
            }
#endif
            for(auto const& attrib : vao->m_attributes)
            {
                if(vao->m_buffers.at(attrib.buffer.id).expired())
                {
                    // TODO: Add warning
                    continue;
                }
                cmd::bind_buffer(
                    gl::group::buffer_target_arb::array_buffer,
                    vao->m_buffers.at(attrib.buffer.id).lock()->m_handle);
                detail::vertex_setup_attribute(
                    m_features.vertex, attrib, offset * attrib.value.stride);
            }
            vao->m_applied_vertex_offset = offset;
        };
    }
    if(uses_ubo_advancing)
    {
        std::vector<buffer_list*> buffer_defs;
        stl_types::for_each_if_type<buffer_list>(
            [&buffer_defs](buffer_list& list) { buffer_defs.push_back(&list); },
            modifiers...);
        apply_ubo_offset =
            [this,
             buffer_defs = std::move(buffer_defs),
             bound       = std::vector<std::pair<u32, u32>>(),
             &program,
             &bookkeeping]
            //
            (u32 first_instance, u32 count_instances) mutable {
                bound.resize(buffer_defs.size(), {~0u, ~0u});
                for(auto i : stl_types::range(buffer_defs.size()))
                {
                    auto span = std::make_pair(first_instance, count_instances);
                    detail::compute_ubo_instance(
                        buffer_defs[i],
                        std::ref(span),
                        std::ref(bookkeeping),
                        m_limits.buffers.ubo_alignment);
                    /* Draws within one aligned block share the binding */
                    if(span == bound[i])
                        continue;
                    bound[i] = span;
                    detail::apply_command_modifier(
                        *program, bookkeeping, *buffer_defs[i], span);
                }
            };
    }

    const bool indirect_supported //= false;
        = m_features.draw.indirect &&
          (m_api_type == api_type_t::core ? m_api_version >= 0x430
                                          : m_api_version >= 0x310);
    const bool has_uniform_element_type =
        call.indexed && stl_types::all_of(data, [&data](auto const& d) {
            return d.elements.type == data.at(0).elements.type;
        });
    const bool multi_indirect_supported //= false;
        = !uses_ubo_advancing && !uses_per_draw_textures &&
          m_features.draw.multi_indirect &&
          (m_api_type == api_type_t::core ? m_api_version >= 0x430 : false);

    if constexpr(compile_info::debug_mode)
    {
        if(multi_indirect_supported && call.indexed &&
           !has_uniform_element_type)
            debug().message(
                "varying element types prevents use of MultiDrawIndirect"sv);
    }

    usage().draw.submits++;

    for(auto const& draw : data)
    {
        if(call.mode == drawing::primitive::triangle)
            m_usage.draw.triangles +=
                (draw.arrays.count + draw.elements.count) *
                draw.instances.count;
        else if(call.mode == drawing::primitive::triangle_strip)
            m_usage.draw.triangle_strips +=
                (draw.arrays.count + draw.elements.count) *
                draw.instances.count;
        else
            m_usage.draw.other_prims +=
                (draw.arrays.count + draw.elements.count) *
                draw.instances.count;
    }

#if GLEAM_MAX_VERSION_ES != 0x200
    if(multi_indirect_supported && (!call.indexed || has_uniform_element_type))
    {
        m_usage.draw.draws += data.size();
        m_usage.draw.instances += std::accumulate(
            std::begin(data),
            std::end(data),
            0u,
            [](u32 i, draw_command::data_t const& d) {
                return d.instances.count + i;
            });
        detail::multi_indirect_draw(call, data, *m_indirect_buffer);
    } else if(indirect_supported)
    {
        m_usage.draw.draws += data.size();
        bookkeeping.draw_index = 0;
        for(auto d : data)
        {
            decltype(debug().scope(std::string_view())) dbg_id{};
            if(d.debug_identifier)
                dbg_id = debug().scope(*d.debug_identifier);
            m_usage.draw.instances += d.instances.count;
            bookkeeping.baseInstance = d.instances.offset;
            apply_ubo_offset(d.instances.offset, d.instances.count);
            d = apply_base_instance(d);
            if(uses_per_draw_textures)
                (detail::apply_command_modifier_per_call(
                     *program,
                     bookkeeping,
                     modifiers,
                     d.instances.offset,
                     d.instances.offset),
                 ...);
            detail::indirect_draw(call, d, *m_indirect_buffer);
            bookkeeping.draw_index++;
        }
    } else if(!legacy_draw_only)
    {
        m_usage.draw.draws += data.size();
        bookkeeping.draw_index = 0;
        for(auto d : data)
        {
            decltype(debug().scope(std::string_view())) dbg_id{};
            if(d.debug_identifier)
                dbg_id = debug().scope(*d.debug_identifier);
            m_usage.draw.instances += d.instances.count;
            bookkeeping.baseInstance = d.instances.offset;
            apply_ubo_offset(d.instances.offset, d.instances.count);
            d = apply_base_instance(d);
            if(uses_per_draw_textures)
                (detail::apply_command_modifier_per_call(
                     *program,
                     bookkeeping,
                     modifiers,
                     d.instances.offset,
                     d.instances.offset),
                 ...);
            apply_vertex_offset(call.indexed ? d.elements.vertex_offset : 0);
            detail::direct_draw(
                call, d, bookkeeping, m_workarounds, m_features);
            bookkeeping.draw_index++;
        }
    } else
#endif
    {
        const bool supports_base_vertex =
            m_features.draw.ext.draw_elements_base_vertex ||
            m_features.draw.oes.draw_elements_base_vertex;
        using stl_types::range;
        for(auto d : data)
        {
            auto dbg_id = debug().scope(
                d.debug_identifier.value_or("legacy_draw::base_instance"));

            auto       num_instances    = std::max(d.instances.count, 1u);
            auto const base_sampler_idx = bookkeeping.sampler_idx;
            d                           = apply_base_instance(d);

            m_usage.draw.draws += num_instances;
            /* Re-establish the attrib pointers whenever this draw's base
             * vertex differs from the one currently programmed — including
             * a return to 0. Gating on `> 0` alone left a previous draw's
             * offset applied, corrupting subsequent offset==0 draws once
             * the per-submit VAO setup is skipped (state conservation). */
            const bool update_vertex_offset =
                d.elements.vertex_offset != draw_cache.last_vertex_offset;
            if(call.indexed && update_vertex_offset && !supports_base_vertex)
            {
                for(auto const& attrib : vao->m_attributes)
                {
                    if(vao->m_buffers.at(attrib.buffer.id).expired())
                    {
                        // TODO: Add warning
                        continue;
                    }
                    cmd::bind_buffer(
                        group::buffer_target_arb::array_buffer,
                        vao->m_buffers.at(attrib.buffer.id).lock()->m_handle);
                    detail::vertex_setup_attribute(
                        m_features.vertex,
                        attrib,
                        d.elements.vertex_offset * attrib.value.stride);
                }
                draw_cache.last_vertex_offset = d.elements.vertex_offset;
            }
            for([[maybe_unused]] auto i : range<u32>(num_instances))
            {
                [[maybe_unused]] auto _ =
                    debug().scope("legacy_draw::instance");
                (detail::apply_command_modifier_per_call(
                     *program,
                     bookkeeping,
                     modifiers,
                     bookkeeping.baseInstance,
                     d.instances.offset + bookkeeping.instanceId),
                 ...);
                apply_instance_id();
                if(command.client_elements.empty())
                    detail::legacy_draw(call, d, m_features);
                else
                {
                    if(d.elements.offset + d.elements.count * detail::element_size(d) >
                       command.client_elements.size())
                        Throw(std::out_of_range("draw runs past client_elements"));
                    /* With no element buffer bound, GL reads the offset as a pointer */
                    auto in_client = d;
                    in_client.elements.offset += reinterpret_cast<std::uintptr_t>(command.client_elements.data());
                    detail::legacy_draw(call, in_client, m_features);
                }
                /* We reset the sampler_idx between instances, to not run out
                 * when we exceed 16+ */
                bookkeeping.sampler_idx = base_sampler_idx;
                bookkeeping.instanceId++;
            }
            bookkeeping.baseInstance++;
        }
        m_usage.draw.instances = m_usage.draw.draws;
    }

    if(!m_features.vertex.vertex_arrays &&
       !m_workarounds.draw.slow_state_changes)
        for(auto const& attrib : vao->m_attributes)
            cmd::disable_vertex_attrib_array(attrib.index);

    if(element_buf && !m_workarounds.draw.slow_state_changes)
        cmd::bind_buffer(group::buffer_target_arb::element_array_buffer, 0);

#if GLEAM_MAX_VERSION_ES != 0x200
    if(m_features.vertex.vertex_arrays &&
       !m_workarounds.draw.slow_state_changes)
        cmd::bind_vertex_array(0);
#endif

    (detail::undo_command_modifier(*program, bookkeeping, std::move(modifiers)),
     ...);

    return std::nullopt;
}

} // namespace gleam
