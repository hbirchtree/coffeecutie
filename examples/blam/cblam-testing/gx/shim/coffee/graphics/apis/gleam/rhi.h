#pragma once

/* Stands in for gleam on the GameCube, where the game code compiles without
 * GL: the types it stores and passes on, holding nothing. gx/renderer.cpp draws */

#include <peripherals/libc/types.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/semantic/enum/data_types.h>
#include <peripherals/stl/type_safety.h>
#include <peripherals/typing/enum/graphics/shader_stage.h>
#include <peripherals/typing/enum/pixels/format.h>
#include <peripherals/typing/enum/pixels/format_transform.h>
#include <peripherals/typing/geometry/size.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <coffee/components/subsystem.h>
#include <coffee/core/coffee.h>
#include <coffee/core/task_queue/task.h>

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace gleam {

using namespace libc_types;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf4;
using typing::vector_types::Veci2;

namespace drawing {
enum class primitive
{
    point,
    line,
    line_strip,
    triangle,
    triangle_strip,
    triangle_fan,
};
} // namespace drawing

struct draw_command
{
    struct call_spec_t
    {
        bool               indexed{false};
        bool               instanced{false};
        drawing::primitive mode{drawing::primitive::triangle};
    } call;

    struct data_t
    {
        struct
        {
            u32 count{0};
            u32 offset{0};
        } arrays{};
        struct
        {
            u32              count{0};
            u32              offset{0};
            u32              vertex_offset{0};
            semantic::type_t type{semantic::type_t::u16};
        } elements{};
        struct
        {
            u32 count{1};
            u32 offset{0};
        } instances{};
    };

    std::vector<data_t> data;
};

struct blend_state
{
    bool additive{false};
    bool multiply{false};
    bool premultiplied{false};
};
struct sampler_t
{
};
struct texture_t
{
};
struct texture_2d_t : texture_t
{
};
struct buffer_t
{
    template<typename T>
    semantic::Span<T> map(size_t, size_t = 0)
    {
        return {};
    }
    semantic::Span<u8> map(size_t)
    {
        return {};
    }
    void unmap()
    {
    }
    template<typename T>
    void update(size_t, T const&)
    {
    }
};
struct span_timer_t
{
    template<typename Api>
    bool alloc(Api&)
    {
        return false;
    }
    void dealloc()
    {
    }
    std::optional<f32> collect()
    {
        return std::nullopt;
    }
    void begin()
    {
    }
    void end()
    {
    }
};
struct revolving_buffer_t
{
};
struct vertex_array_t
{
};
struct rendertarget_t
{
};

struct program_t
{
    using compile_error_t = std::tuple<std::string>;

    bool m_async_waiting{false};

    stl_types::result<bool, compile_error_t> check_async_ready()
    {
        return stl_types::success(true);
    }
};

struct workarounds
{
    struct
    {
        bool lowmem{true};
    } buffer;
};

struct api
{
    struct limits_t
    {
        struct
        {
            u32 fragment_units{8};
            u32 texture_units{8};
        } textures;
    };
    struct debug_t
    {
        [[nodiscard]] int scope(std::string_view) const
        {
            return 0;
        }
    };

    struct features_t
    {
        struct
        {
            bool readdraw_buffers{false};
        } rendertarget;
        struct
        {
            bool vertex_attrib_i_pointer{false};
        } vertex;
        struct
        {
            struct
            {
                struct
                {
                    bool etc2{false};
                } gl;
                struct
                {
                    bool s3tc{false};
                } ext, angle;
            } tex;
        } texture;
    };

    std::tuple<u32, u32> api_version() const
    {
        return {2, 0};
    }
    features_t feature_info() const
    {
        return {};
    }
    limits_t limits() const
    {
        return {};
    }
    debug_t debug() const
    {
        return {};
    }
};

namespace compat {
struct texture_2da_t : texture_t
{
    texture_2da_t(api*, typing::pixels::PixDesc const&, u32)
    {
    }
    std::shared_ptr<sampler_t> sampler() const
    {
        return nullptr;
    }
    template<typename... T>
    void upload(T const&...)
    {
    }
};
} // namespace compat

struct system
    : api
    , compo::SubsystemBase
{
    using type = system;

    enum class queues
    {
        texture_decode,
    };

    template<queues>
    rq::runtime_queue* queue()
    {
        return nullptr;
    }
};

} // namespace gleam
