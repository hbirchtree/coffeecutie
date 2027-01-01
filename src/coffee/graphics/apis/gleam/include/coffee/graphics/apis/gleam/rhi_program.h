#pragma once

#include <algorithm>
#include <unordered_map>

#include "rhi_debug.h"
#include "rhi_features.h"
#include "rhi_program_cache.h"
#include "rhi_translate.h"
#include "rhi_versioning.h"

#include <coffee/core/debug/formatting.h>
#include <peripherals/error/result.h>
#include <peripherals/identify/compiler/unreachable.h>

#include <glw/enums/ProgramPropertyARB.h>
#include <glw/enums/ShaderParameterName.h>
#include <glw/extensions/KHR_parallel_shader_compile.h>

namespace gleam {
namespace detail {

inline std::string shader_log(u32 handle)
{
    using shader_param = group::shader_parameter_name;
    std::string info;
    i32         info_len{0};
    cmd::get_shaderiv(handle, shader_param::info_log_length, SpanOne(info_len));
    if(info_len == 0)
        return {};
    info.resize(info_len);
    cmd::get_shader_info_log(
        handle, info_len, semantic::Span<char>(info.data(), info.size()));
    return info;
}

inline std::string program_log(u32 handle)
{
    using program_param = group::program_property_arb;
    std::string info;
    i32         info_len{0};
    cmd::get_programiv(
        handle, program_param::info_log_length, SpanOne(info_len));
    info.resize(info_len);
    cmd::get_program_info_log(
        handle, info_len, semantic::Span<char>(info.data(), info.size()));
    return info;
}

using namespace std::string_view_literals;

constexpr auto default_entrypoint = "main"sv;

} // namespace detail

using shader_format_t = semantic::concepts::graphics::programs::shader_format_t;

struct shader_t
{
    using constants_t = std::map<std::string, std::string>;

    template<typename CharType>
    shader_t(
        semantic::mem_chunk<CharType> const& data,
        constants_t const&                   constants = {})
        : shader_t(data.view, constants)
    {
    }

    template<class span_data>
    requires semantic::concepts::Span<span_data>
    shader_t(span_data const& data, constants_t const& constants = {})
        : m_data(reinterpret_cast<const char*>(data.data()), data.size())
        , m_constants(constants)
    {
    }

    shader_t(std::string_view const& data, constants_t const& constants = {})
        : m_data(data.data(), data.size())
        , m_constants(constants)
    {
    }

    template<class span_data>
    requires semantic::concepts::Span<span_data>
    shader_t(
        span_data const&   data,
        shader_format_t    format,
        constants_t const& constants  = {},
        std::string_view   entrypoint = detail::default_entrypoint)
        : m_data(reinterpret_cast<const char*>(data.data()), data.size())
        , m_constants(constants)
        , m_entrypoint(entrypoint)
        , m_format(format)
    {
    }

    /* GLSL takes its constants as #defines, right after any #version */
    std::vector<std::string_view> glsl_sources(std::string& defines) const
    {
        std::string_view source(m_data.data(), m_data.size());
        if(m_constants.empty() && m_unused_samplers.empty())
            return {source};
        for(auto const& [name, value] : m_constants)
            defines += "#define " + name + " " + value + "\n";
        size_t cut = 0;
        if(source.starts_with("#version"))
        {
            cut = source.find('\n');
            cut = cut == std::string_view::npos ? source.size() : cut + 1;
        }
        std::vector<std::string_view> out{source.substr(0, cut), {}};
        auto dropped = unused_declarations(source, defines);
        std::sort(dropped.begin(), dropped.end());
        for(auto const& [begin, end] : dropped)
        {
            out.push_back(source.substr(cut, begin - cut));
            cut = end;
        }
        out.push_back(source.substr(cut));
        out[1] = defines;
        return out;
    }

    /* Where m_unused_samplers are declared. Their dead code is pointed at
     * another sampler of the type; without one the declaration stays */
    std::vector<std::pair<size_t, size_t>> unused_declarations(
        std::string_view source, std::string& defines) const
    {
        struct declaration_t
        {
            std::string_view type, name;
            size_t           begin, end;
        };
        std::vector<declaration_t> samplers;
        for(size_t begin = 0; !m_unused_samplers.empty() && begin < source.size();)
        {
            size_t const end  = std::min(source.find('\n', begin), source.size() - 1) + 1;
            auto const   line = source.substr(begin, end - begin);
            size_t const type = line.find("sampler"), stop = line.find(';');
            if(line.starts_with("layout(") && line.find(" uniform ") < type && type < stop &&
               stop != std::string_view::npos)
            {
                size_t const name = line.find(' ', type) + 1;
                samplers.push_back({line.substr(type, name - 1 - type), line.substr(name, stop - name), begin, end});
            }
            begin = end;
        }
        auto const unused = [this](declaration_t const& s) {
            return std::find(m_unused_samplers.begin(), m_unused_samplers.end(), s.name) != m_unused_samplers.end();
        };
        std::vector<std::pair<size_t, size_t>> out;
        for(auto const& sampler : samplers)
        {
            if(!unused(sampler))
                continue;
            auto const other = std::find_if(samplers.begin(), samplers.end(), [&](declaration_t const& s) {
                return s.type == sampler.type && !unused(s);
            });
            if(other == samplers.end())
                continue;
            defines += fmt::format("#define {} {}\n", sampler.name, other->name);
            out.emplace_back(sampler.begin, sampler.end);
        }
        return out;
    }

    semantic::Span<const char> m_data;
    constants_t                m_constants;
    /* GLSL samplers the constants leave without a use: Adreno 540 gives them
     * slots all the same, and slots past 15 wrap onto others' filtering */
    std::vector<std::string_view> m_unused_samplers;
    std::string_view           m_entrypoint;
    hnd                        m_handle;
    shader_format_t            m_format{shader_format_t::source};
};

struct program_t
{
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300 || \
    defined(GL_KHR_debug)
    static constexpr auto debug_identifier = group::object_identifier::program;
#endif

    using stage_t     = typing::graphics::ShaderStage;
    using stage_map_t = std::map<stage_t, std::shared_ptr<shader_t>>;

    using compile_error_t = std::tuple<std::string>;
    using compile_log_t = std::tuple<std::string /* log text*/, int /* ??? */>;

    program_t(
        features::programs features,
        debug::api&        debug,
        bool               adreno       = false,
        program_cache_t*   cache        = nullptr,
        bool               highp_floats = false)
        : m_features(features)
        , m_debug(debug)
        , m_adreno(adreno)
        , m_cache(cache)
        , m_highp_floats(highp_floats)
    {
    }

    /* On Adreno big enough programs fail to link */
    static constexpr libc_types::szptr adreno_large_stage = 160 * 1024;

    std::string stage_sizes() const
    {
        std::string out;
        for(auto const& [stage, shader] : m_stages)
            out += fmt::format(
                "{}{}: {} KB",
                out.empty() ? "" : ", ",
                stage == stage_t::Vertex     ? "vertex"
                : stage == stage_t::Fragment ? "fragment"
                : stage == stage_t::Compute  ? "compute"
                : stage == stage_t::TessControl ? "tessellation control"
                : stage == stage_t::TessEval    ? "tessellation evaluation"
                                                : "other",
                shader->m_data.size() / 1024);
        return out;
    }

    void warn_adreno_size() const
    {
        if(!m_adreno)
            return;
        for(auto const& [stage, shader] : m_stages)
            if(shader->m_format == shader_format_t::source &&
               shader->m_data.size() >= adreno_large_stage)
            {
                Coffee::cWarning(
                    "Adreno: large shader ({}), linking may fail with an empty "
                    "log. Shrink it (hoist work out of branches) or split it",
                    stage_sizes());
                return;
            }
    }

    /* Empty-log link failures on Adreno: for a large program the compiler
     * giving up, otherwise a mismatch between the stages it does not name */
    std::string explain_link_failure(std::string info) const
    {
        constexpr std::string_view blank{" \t\r\n\0", 5};
        if(!m_adreno || info.find_first_not_of(blank) != std::string::npos)
            return info;
        bool large = false;
        for(auto const& [stage, shader] : m_stages)
            large |= shader->m_format == shader_format_t::source &&
                     shader->m_data.size() >= adreno_large_stage;
        if(!large)
            return fmt::format(
                "Adreno: program link failed with no info log ({}). Not a size "
                "limit at this size: check that the stages agree on varyings, "
                "attributes and shared uniforms",
                stage_sizes());
        return fmt::format(
            "Adreno: program link failed with no info log. The driver likely "
            "hit an internal compiler limit because the program is too large "
            "or complex ({}). Shrink it (hoist work out of branches) or split "
            "it",
            stage_sizes());
    }

    void add(stage_t stage, std::shared_ptr<shader_t> shader)
    {
        m_stages.insert({stage, shader});
    }

    void dealloc()
    {
#if GLEAM_MAX_VERSION >= 0x430 || GLEAM_MAX_VERSION_ES >= 0x310
        if(m_features.separable_programs)
        {
            cmd::delete_program_pipelines(SpanOne<u32>(m_handle));
            for(auto& shader : m_stages)
            {
                cmd::delete_program(shader.second->m_handle);
                shader.second->m_handle.release();
            }
        } else
#endif
        {
            cmd::delete_program(m_handle);
            for(auto& shader : m_stages)
            {
                cmd::delete_shader(shader.second->m_handle);
                shader.second->m_handle.release();
            }
        }
        m_handle.release();
        m_stages.clear();
    }

    semantic::result<compile_log_t, compile_error_t> validate_shader(
        shader_t const* stage_info)
    {
        auto info = detail::shader_log(stage_info->m_handle);

        i32 status{0};
        cmd::get_shaderiv(
            stage_info->m_handle,
            gl::group::shader_parameter_name::compile_status,
            SpanOne(status));
        if(!status)
            return stl_types::failure(compile_error_t{info});
        return stl_types::success(compile_log_t{info, 1});
    }

    semantic::result<compile_log_t, compile_error_t> validate_program()
    {
        auto info = detail::program_log(m_handle);

        i32 link_status{0};
        cmd::get_programiv(
            m_handle,
            gl::group::program_property_arb::link_status,
            SpanOne(link_status));
        if(!link_status)
            return stl_types::failure(
                compile_error_t{explain_link_failure(std::move(info))});

        return stl_types::success(compile_log_t{info, 1});
    }

    NO_DISCARD semantic::result<compile_log_t, compile_error_t> compile()
    {
        Coffee::DProfContext __(__PRETTY_FUNCTION__);

        m_buffer_locations.clear();
        m_uniform_locations.clear();
        m_sampler_units.clear();
        m_samplers_parked = false;
        m_explicit_uniform_state.clear();
        m_uniform_values.clear();
        m_block_bindings.clear();

        [[maybe_unused]] auto _ = m_debug.scope(__PRETTY_FUNCTION__);
        warn_adreno_size();
#if GLEAM_MAX_VERSION >= 0x460
        while(m_features.spirv)
        {
            using shader_def  = std::pair<stage_t, std::shared_ptr<shader_t>>;
            auto contains_spv = std::any_of(
                m_stages.begin(), m_stages.end(), [](shader_def const& shader) {
                    return shader.second->m_format == shader_format_t::spv;
                });

            if(!contains_spv)
                break;

            m_handle = cmd::create_program();

            for(auto const& [stage, shader] : m_stages)
            {
                shader->m_handle =
                    cmd::create_shader(convert::to<group::shader_type>(stage));
                cmd::shader_binary(
                    semantic::SpanOne<u32>(shader->m_handle),
                    group::shader_binary_format::spir_v,
                    shader->m_data,
                    shader->m_data.size());
                cmd::specialize_shader(
                    shader->m_handle,
                    shader->m_entrypoint,
                    null_span<u32>{},
                    null_span<u32>{});
                i32 status{0};
                cmd::get_shaderiv(
                    shader->m_handle,
                    group::shader_parameter_name::compile_status,
                    SpanOne(status));
                if(!status)
                {
                    return stl_types::failure(
                        compile_error_t{detail::shader_log(shader->m_handle)});
                }
                cmd::attach_shader(m_handle, shader->m_handle);
            }

            cmd::link_program(m_handle);
            i32 status{0};
            cmd::get_programiv(
                m_handle,
                group::program_property_arb::link_status,
                SpanOne(status));
            if(!status)
            {
                return stl_types::failure(
                    compile_error_t{detail::program_log(m_handle)});
            }

            return stl_types::success(compile_log_t{});
        }
#endif

#if GLEAM_MAX_VERSION >= 0x430 || GLEAM_MAX_VERSION_ES >= 0x310
        if(m_features.separable_programs)
        {
            using pip_param = group::pipeline_parameter_name;

            // TODO: KHR_parallel_shader_compile

#if GLEAM_MAX_VERSION >= 0x450
            if(m_features.dsa)
                cmd::create_program_pipelines(SpanOne<u32>(m_handle));
            else
#endif
            {
                cmd::gen_program_pipelines(SpanOne<u32>(m_handle));
                cmd::bind_program_pipeline(m_handle);
            }
            for(auto const& stage : m_stages)
            {
                auto [stage_type, stage_info] = stage;

                std::string defines;
                stage_info->m_handle = cmd::create_shader_programv(
                    convert::to<group::shader_type>(stage_type),
                    stage_info->glsl_sources(defines));
                auto log = detail::program_log(stage_info->m_handle);
                if(stage_info->m_handle == 0)
                    return stl_types::failure(compile_error_t{log});
                cmd::active_shader_program(m_handle, stage_info->m_handle);
            }

            cmd::validate_program_pipeline(m_handle);

            i32 log_len{0};
            cmd::get_program_pipelineiv(
                m_handle, pip_param::info_log_length, SpanOne(log_len));
            std::string log;
            log.resize(log_len);
            cmd::get_program_pipeline_info_log(
                m_handle,
                log_len,
                semantic::Span<char>(log.data(), log.size()));

            return stl_types::success(compile_log_t{log, 0});
        } else
#endif
        {
            m_handle = cmd::create_program();
            if(load_cached())
                return compile_log_t{"Loaded from program cache", 1};

            for(auto const& stage : m_stages)
            {
                auto [stage_type, stage_info] = stage;

                if(stage_info->m_handle != 0)
                    continue;

                if(stage_info->m_data.empty())
                    return stl_types::failure(
                        compile_error_t{
                            "No data provided for one of the shaders"});

                start_shader(stage_type, *stage_info);
                if(!m_features.khr.parallel_shader_compile)
                {
                    if(auto res = validate_shader(stage_info.get());
                       res.has_error())
                        return stl_types::failure(res.error());
                } else
                {
                    // KHR_parallel_shader_compile stops at two points:
                    // - shader compile
                    // - link time
                    // We need to avoid attach now and wait for shader compile
                    // to finish
                    Coffee::Profiler::DeepProfile(
                        "Started async shader compile");
                    continue;
                }

                cmd::attach_shader(m_handle, stage_info->m_handle);
            }
            if(m_features.khr.parallel_shader_compile)
            {
                m_async_state   = async_compile_state::shaders_compiling;
                m_async_waiting = true;
                return compile_log_t{
                    "Waiting for KHR_parallel_shader_compile", 1};
            }
            cmd::link_program(m_handle);
            auto res = validate_program();
            if(res.has_value())
                store_cached();
            return res;
        }
    }

    void start_shader(stage_t stage_type, shader_t& stage_info) const
    {
        stage_info.m_handle =
            cmd::create_shader(convert::to<group::shader_type>(stage_type));
        std::string      defines;
        auto             sources = stage_info.glsl_sources(defines);
        std::string      highp_body;
        constexpr std::string_view mediump = "precision mediump float;";
        if(auto it = std::find_if(sources.begin(), sources.end(), [&](auto const& s) {
               return s.find(mediump) != std::string_view::npos;
           });
           m_highp_floats && it != sources.end())
        {
            auto& body = *it;
            highp_body = std::string(body);
            highp_body.replace(
                highp_body.find(mediump), mediump.size(), "precision highp float;");
            body = highp_body;
        }
        std::vector<i32> lengths;
        for(auto const& source : sources)
            lengths.push_back(static_cast<i32>(source.size()));
        cmd::shader_source(
            stage_info.m_handle,
            sources,
            semantic::Span<const i32>(lengths.data(), lengths.size()));
        cmd::compile_shader(stage_info.m_handle);
    }

    /* Links again with the vertex array's attribute names */
    void relink(std::vector<std::pair<std::string_view, u32>> const& names)
    {
        /* A program from the cache has no shaders to link with yet */
        for(auto const& [stage_type, stage_info] : m_stages)
            if(stage_info->m_handle == 0)
            {
                start_shader(stage_type, *stage_info);
                cmd::attach_shader(m_handle, stage_info->m_handle);
            }
        for(auto const& attrib : names)
            cmd::bind_attrib_location(m_handle, attrib.second, attrib.first);
        cmd::link_program(m_handle);
        m_uniform_values.clear();
        m_block_bindings.clear();
        /* Linking resets every sampler to unit 0: park them again */
        m_samplers_parked = false;
        m_sampler_units.clear();
        m_attribute_names = names;
        if(m_features.khr.parallel_shader_compile && !m_features.separable_programs)
        {
            /* Polled like the first link, so the driver's queue isn't waited on */
            m_async_state   = async_compile_state::program_linking;
            m_async_waiting = true;
            return;
        }
        if(validate_program().has_value())
            store_cached();
    }

    /* Restores a linked program from the cache, keyed by its sources */
    bool load_cached()
    {
#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x300
        if(!m_cache)
            return false;
        libc_types::u64 key = 0xcbf29ce484222325;
        auto mix = [&key](std::string_view data) {
            for(auto c : data)
                key = (key ^ static_cast<unsigned char>(c)) * 0x100000001b3;
        };
        for(auto const& [stage_type, stage_info] : m_stages)
        {
            std::string defines;
            mix(std::to_string(static_cast<u32>(stage_type)));
            for(auto const& source : stage_info->glsl_sources(defines))
                mix(source);
        }
        /* The highp rewrite happens at compile time, after this */
        mix(m_highp_floats ? "highp" : "");
        m_cache_key = key;
        cmd::program_parameter(
            m_handle,
            group::program_parameter_prop::program_binary_retrievable_hint,
            1);

        auto binary = m_cache->load(key);
        if(!binary)
            return false;
        cmd::program_binary(
            m_handle,
            binary->format,
            semantic::Span<const char>(binary->data.data(), binary->data.size()),
            static_cast<i32>(binary->data.size()));
        i32 link_status{0};
        cmd::get_programiv(
            m_handle,
            gl::group::program_property_arb::link_status,
            SpanOne(link_status));
        if(!link_status)
        {
            /* Rejected by the driver, compile it the normal way */
            m_cache->drop(key);
            cmd::delete_program(m_handle);
            m_handle = cmd::create_program();
            cmd::program_parameter(
                m_handle,
                group::program_parameter_prop::program_binary_retrievable_hint,
                1);
            return false;
        }
        m_attribute_storage.clear();
        m_attribute_names.clear();
        for(auto& [name, index] : binary->attributes)
            m_attribute_storage.push_back(std::move(name));
        for(size_t i = 0; i < m_attribute_storage.size(); i++)
            m_attribute_names.emplace_back(
                m_attribute_storage[i], binary->attributes[i].second);
        m_async_state   = async_compile_state::linked;
        m_async_waiting = false;
        return true;
#else
        return false;
#endif
    }

    void store_cached()
    {
#if GLEAM_MAX_VERSION >= 0x410 || GLEAM_MAX_VERSION_ES >= 0x300
        if(!m_cache)
            return;
        i32 length{0};
        cmd::get_programiv(
            m_handle,
            gl::group::program_property_arb::program_binary_length,
            SpanOne(length));
        if(length <= 0)
            return;
        std::vector<char> data(static_cast<size_t>(length));
        GLenum            format{0};
        cmd::get_program_binary(
            m_handle,
            length,
            format,
            semantic::Span<char>(data.data(), data.size()));
        m_cache->store(
            m_cache_key,
            format,
            std::span<const char>(data.data(), length),
            m_attribute_names);
#endif
    }

    stl_types::result<bool, compile_error_t> check_async_ready()
    {
        if(!m_features.khr.parallel_shader_compile)
            return true;
#if defined(GL_KHR_parallel_shader_compile)
        if(m_error_state)
            return stl_types::failure(compile_error_t{});
        if(m_features.separable_programs)
        {
            // There's no documentation on separable programs + pipelines
            // It will always stall at CreateShaderProgram()
            unreachable();
        } else
        {
            if(m_async_state == async_compile_state::none)
            {
                unreachable();
            }
            if(m_async_state == async_compile_state::shaders_compiling)
            {
                // Attach only once every stage is done, polls repeat
                for(auto const& [stage, stage_info] : m_stages)
                {
                    i32 status{};
                    cmd::get_shaderiv(
                        stage_info->m_handle,
                        group::shader_parameter_name::completion_status_khr,
                        SpanOne(status));
                    if(status == GL_FALSE)
                        return false;
                }
                for(auto const& [stage, stage_info] : m_stages)
                {
                    if(auto res = validate_shader(stage_info.get());
                       res.has_error())
                    {
                        Coffee::Profiler::DeepProfile(
                            "Async shader compile failed");
                        m_error_state = true;
                        return stl_types::failure(res.error());
                    }
                    Coffee::Profiler::DeepProfile(
                        "Async shader compile finished");
                    cmd::attach_shader(m_handle, stage_info->m_handle);
                }
                Coffee::Profiler::DeepProfile("Async program link started");
                cmd::link_program(m_handle);
                m_async_state = async_compile_state::program_linking;
            }
            if(m_async_state == async_compile_state::program_linking)
            {
                i32 status = 0;
                cmd::get_programiv(
                    m_handle,
                    gl::group::program_property_arb::completion_status_khr,
                    semantic::SpanOne(status));
                if(status == GL_FALSE)
                    return false;
                std::string error_log;
                if(auto res = validate_program(); res.has_value())
                {
                    Coffee::Profiler::DeepProfile(
                        "Async program link finished");
                    store_cached();
                    m_async_waiting = false;
                    m_async_state   = async_compile_state::linked;
                    return true;
                } else
                    error_log = std::get<0>(res.error());
                Coffee::Profiler::DeepProfile("Async program link failed");
                for(auto const& stage : m_stages)
                {
                    auto [stage_type, stage_info] = stage;
                    if(auto res = validate_shader(stage_info.get());
                       res.has_error())
                        error_log += "\nShader log:" + std::get<0>(res.error());
                }
                m_error_state = true;
                return stl_types::failure(compile_error_t{error_log});
            }
            if(m_async_state == async_compile_state::linked)
                return true;
            unreachable();
        }
#else
        return false;
#endif
    }

    features::programs m_features;
    debug::api         m_debug;
    bool               m_adreno{false};
    stage_map_t        m_stages;
    hnd                m_handle;
    bool               m_async_waiting{false};
    program_cache_t*   m_cache{nullptr};
    bool               m_highp_floats{false};
    libc_types::u64    m_cache_key{0};
    bool               m_error_state{false};
    enum class async_compile_state
    {
        none,
        shaders_compiling,
        program_linking,
        linked,
    } m_async_state{async_compile_state::none};

    std::vector<std::pair<std::string_view, u32>> m_attribute_names;
    /* Owns the names of a program restored from the cache */
    std::vector<std::string> m_attribute_storage;
    /*! Buffer location + queried size*/
    struct name_hash
    {
        using is_transparent = void;
        size_t operator()(std::string_view name) const noexcept
        {
            return std::hash<std::string_view>{}(name);
        }
    };
    template<typename T>
    using by_name = std::unordered_map<std::string, T, name_hash, std::equal_to<>>;

    by_name<std::pair<u32, i32>> m_buffer_locations;
    by_name<u32>                 m_uniform_locations;
    /* Unit each sampler uniform was last given; linking resets them */
    std::vector<std::pair<std::string, u32>> m_sampler_units;
    /* Samplers no draw has set yet were given units of their own */
    bool m_samplers_parked{false};
    /* Last value written per location; linking resets them */
    std::vector<std::vector<std::byte>> m_uniform_values;
    /* Binding point + 1 set per uniform block index; linking resets them */
    std::unordered_map<u32, u32> m_block_bindings;
    /*! Per explicit uniform location: 0 unknown, 1 live, 2 compiled out.
     *  Indexed by location so the hot path costs no lookup or allocation. */
    std::vector<libc_types::u8> m_explicit_uniform_state;
};

} // namespace gleam

#define GLSHADER(source) #source
