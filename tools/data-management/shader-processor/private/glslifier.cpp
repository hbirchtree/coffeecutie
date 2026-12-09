#include <shader_proc/glslifier.h>

#include <shader_proc/optimizer.h>

#include <peripherals/semantic/chunk.h>
#include <peripherals/stl/any_of.h>

#include <glslang/Public/ShaderLang.h>
#include <spirv_cross/spirv_glsl.hpp>

#include <regex>

namespace shader_proc::glsl {

namespace {

void add_base_instance(spirv_cross::CompilerGLSL& compiler)
{
    compiler.add_header_line("uniform int glw_BaseInstance;");
    compiler.add_header_line(
        "#define gl_InstanceID (glw_BaseInstance + gl_InstanceID)");
}

void fix_base_instance(spirv_cross::CompilerGLSL& compiler)
{
    compiler.add_header_line(
        "#define gl_InstanceID (gl_BaseInstance + gl_InstanceID)");
}

void add_instance_definition(spirv_cross::CompilerGLSL& /*compiler*/)
{
    //    compiler.add_header_line("#define gl_InstanceID glw_InstanceID");
    //    compiler.add_header_line("uniform int glw_InstanceID;");
}

/* Many GLES drivers and WebGL reject the extension that declares clip
 * planes; the loader defines GLW_CLIP_DISTANCE where it is trusted */
std::string guard_clip_distance(std::string const& source)
{
    std::string out;
    out.reserve(source.size());
    size_t start = 0;
    while(start < source.size())
    {
        size_t end = source.find('\n', start);
        end        = end == std::string::npos ? source.size() : end + 1;
        auto line  = std::string_view(source).substr(start, end - start);
        bool clip  = line.find("gl_ClipDistance") != std::string_view::npos ||
                    line.find("GL_EXT_clip_cull_distance") != std::string_view::npos;
        /* The extension's built-in needs no redeclaring, which Adreno rejects */
        if(line.find("out float gl_ClipDistance") != std::string_view::npos)
        {
            start = end;
            continue;
        }
        if(clip)
            out.append("#ifdef GLW_CLIP_DISTANCE\n");
        out.append(line);
        if(clip && !line.ends_with('\n'))
            out.append("\n");
        if(clip)
            out.append("#endif\n");
        start = end;
    }
    return out;
}

/* `keep_outputs`: fragment outputs keep their location, which GLSL 330 and
 * ESSL 300 allow and more than one output needs */
void remove_decorator_location(spirv_cross::CompilerGLSL& compiler, bool keep_outputs)
{
    spirv_cross::ShaderResources resources = compiler.get_shader_resources();
    for(spirv_cross::Resource const& buffer : resources.uniform_buffers)
    {
        compiler.unset_decoration(buffer.id, spv::DecorationBinding);
        compiler.unset_decoration(buffer.id, spv::DecorationLocation);
    }
    for(spirv_cross::Resource const& sampler : resources.sampled_images)
    {
        compiler.unset_decoration(sampler.id, spv::DecorationBinding);
        compiler.unset_decoration(sampler.id, spv::DecorationLocation);
    }

    auto interface_variables = compiler.get_active_interface_variables();
    for(spirv_cross::VariableID const& id : interface_variables)
    {
        if(keep_outputs && compiler.get_storage_class(id) == spv::StorageClassOutput)
            continue;
        compiler.unset_decoration(id, spv::DecorationLocation);
    }
}

spv::ExecutionModel to_execution_model(typing::graphics::ShaderStage stage)
{
    using Stage = typing::graphics::ShaderStage;
    switch(stage)
    {
    case Stage::Vertex:
        return spv::ExecutionModelVertex;
    case Stage::Fragment:
        return spv::ExecutionModelFragment;
    case Stage::Compute:
        return spv::ExecutionModelGLCompute;
    case Stage::TessControl:
        return spv::ExecutionModelTessellationControl;
    case Stage::TessEval:
        return spv::ExecutionModelTessellationEvaluation;
    default:
        throw std::runtime_error("invalid stage");
    }
}

} // namespace

stl_types::result<std::string, glsl_error> generate(
    spv_input&& input, target_options&& output)
{
    using namespace std::string_literals;
    using Stage       = typing::graphics::ShaderStage;
    const bool legacy = output.version == 100;
    if(!stl_types::any_of(input.stage, Stage::Vertex, Stage::Fragment) &&
       legacy)
        return stl_types::failure(
            std::make_pair(
                "invalid shader stage"s,
                "OpenGL SL 1.00 only supports vertex and fragment shaders"s));

    if(auto optimized = opt::perform_optimization(input, output);
       optimized.has_value())
        input.content = optimized.value();
    else
        return stl_types::failure(
            std::make_pair<std::string>(
                "failed to optimize", optimized.error()));

    spirv_cross::CompilerGLSL compiler(input.content);
    compiler.set_entry_point(
        std::string(output.entrypoint.begin(), output.entrypoint.end()),
        to_execution_model(input.stage));
    spirv_cross::CompilerGLSL::Options opts;

    opts.es      = output.profile == profile_t::es;
    opts.version = output.version;

    opts.vertex.support_nonzero_base_instance = false;
    opts.force_temporary                      = output.force_temporary;

    const auto is_es        = output.profile == profile_t::es;
    const auto is_core      = output.profile == profile_t::core;
    const auto core_version = is_core ? output.version : 500;
    const auto es_version   = is_es ? output.version : 500;
    const auto is_vertex = input.stage == typing::graphics::ShaderStage::Vertex;

    compiler.set_variable_type_remap_callback(
        [es_version, core_version](
            spirv_cross::SPIRType const& /*type*/,
            std::string const& /*var_name*/,
            std::string& /*type_name*/) {
            if(es_version < 400 && es_version > 320)
                return;
            if(core_version < 490 && core_version > 430)
                return;
            // TODO: Flatten sampler2DArray
        });

    if((core_version < 460 || is_es || legacy) && is_vertex)
        add_base_instance(compiler);
    else if(is_vertex)
        fix_base_instance(compiler);
    if(core_version < 420 || es_version < 310 || legacy)
        remove_decorator_location(
            compiler, input.stage == typing::graphics::ShaderStage::Fragment && !legacy);
    if(es_version < 310 || legacy)
        opts.force_flattened_io_blocks = true;
    if(legacy && is_vertex)
    {
        add_instance_definition(compiler);
        opts.emit_uniform_buffer_as_plain_uniforms = true;
    }
    compiler.set_common_options(opts);

    try
    {
        auto source = compiler.compile();
        if(is_es)
            source = guard_clip_distance(source);
        if(output.compact)
            source = std::regex_replace(source, std::regex(" +"), " ");
        return stl_types::success(std::move(source));
    } catch(std::exception const& exc)
    {
        return stl_types::failure(
            std::make_pair<std::string>(
                exc.what(), compiler.get_partial_source()));
    }
}

std::optional<std::string> validate_source(const std::string& /*source*/)
{
    return std::nullopt;
}

} // namespace shader_proc::glsl
