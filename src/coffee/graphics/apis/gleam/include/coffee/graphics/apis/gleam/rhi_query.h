#pragma once

#include "peripherals/concepts/graphics_api.h"
#include "rhi_features.h"
#include "rhi_translate.h"
#include "rhi_versioning.h"

#include <glw/extensions/EXT_disjoint_timer_query.h>

#include <array>
#include <optional>

namespace gleam {
namespace detail {

inline void query_alloc(
    [[maybe_unused]] queries::type      type,
    [[maybe_unused]] hnd&               handle,
    [[maybe_unused]] features::queries& features)
{
#if GLEAM_MAX_VERSION >= 0x450
    if(features.dsa)
    {
        cmd::create_queries(convert::to(type), SpanOne<u32>(handle));
        return;
    }
#endif
#if defined(GL_EXT_disjoint_timer_query)
    if(features.disjoint_timer_query)
    {
        gl::ext::disjoint_timer_query::gen_queries(SpanOne<u32>(handle));
        return;
    }
#endif
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
    cmd::gen_queries(SpanOne<u32>(handle));
#else
    Throw(unimplemented_path("allocator not available"));
#endif
}

inline void query_dealloc(
    [[maybe_unused]] hnd& handle, [[maybe_unused]] features::queries& features)
{
#if defined(GL_EXT_disjoint_timer_query)
    if(features.disjoint_timer_query)
    {
        gl::ext::disjoint_timer_query::delete_queries(SpanOne<u32>(handle));
        return;
    }
#endif
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
    cmd::delete_queries(SpanOne<u32>(handle));
#else
    Throw(unimplemented_path("allocator not available"));
#endif
}

} // namespace detail

#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
struct query_t
{
    query_t(features::queries& features, queries::type type)
        : m_features(features)
        , m_type(type)
    {
    }

    inline void alloc()
    {
        detail::query_alloc(m_type, m_handle, m_features);
    }

    inline void dealloc()
    {
        detail::query_dealloc(m_handle, m_features);
        m_handle.release();
    }

    inline void start()
    {
        m_state = queries::state::pending;
        cmd::begin_query(convert::to(m_type), m_handle);
    }

    inline void stop()
    {
        cmd::end_query(convert::to(m_type));
    }

    inline i64 resultSync()
    {
        u32 result = 0;
        cmd::get_query_objectuiv(
            m_handle,
            group::query_object_parameter_name::query_result,
            SpanOne(result));
        m_state = queries::state::retrieved;
        return result;
    }

    inline std::optional<i64> result()
    {
        u32 available = 0;
        cmd::get_query_objectuiv(
            m_handle,
            group::query_object_parameter_name::query_result_available,
            SpanOne(available));
        if(!available)
            return std::nullopt;
        return resultSync();
    }

    inline queries::state state() const
    {
        return m_state;
    }

  private:
    features::queries m_features;
    hnd               m_handle;
    queries::type     m_type;
    queries::state    m_state{queries::state::clear};
};
#else
struct query_t
{
    query_t(features::queries&, queries::type)
    {
    }

    // clang-format off
    inline void alloc() {}
    inline void dealloc() {}
    inline void start() {}
    inline void stop() {}
    inline i64 resultSync() const { return 0; }
    inline std::optional<i64> result() const { return std::nullopt; }
    inline queries::state state() const { return queries::state::clear; }

    // clang-format on
};
#endif

#if GLEAM_MAX_VERSION >= 0x300 || defined(GL_EXT_disjoint_timer_query)
struct timestamp_query
{
    timestamp_query(features::queries& features, queries::type)
        : m_features(features)
    {
    }

    inline void alloc()
    {
        detail::query_alloc(queries::type::timestamp, m_handle, m_features);
    }

    inline void dealloc()
    {
        detail::query_dealloc(m_handle, m_features);
        m_handle.release();
    }

    inline u64 sample()
    {
#if defined(GL_EXT_disjoint_timer_query)
        if(m_features.disjoint_timer_query)
        {
            gl::ext::disjoint_timer_query::query_counter(
                m_handle, group::query_counter_target::timestamp_ext);
        }
#elif GLEAM_MAX_VERSION >= 0x300
        {
            cmd::query_counter(
                m_handle, group::query_counter_target::timestamp);
        }
#else
        Throw(unimplemented_path("no query counter impl"));
#endif

        u32 result = 0;
#if defined(GL_EXT_disjoint_timer_query)
        if(m_features.disjoint_timer_query)
        {
            gl::ext::disjoint_timer_query::get_query_objectuiv(
                m_handle,
                static_cast<group::query_object_parameter_name>(
                    gl::ext::disjoint_timer_query::values::query_result),
                SpanOne(result));
            return result;
        }
#elif GLEAM_MAX_VERSION >= 0x300
        cmd::get_query_objectuiv(
            m_handle,
            group::query_object_parameter_name::query_result,
            SpanOne(result));
#endif
        return result;
    }

  private:
    features::queries m_features;
    hnd               m_handle;
};
#else
struct timestamp_query
{
    timestamp_query(features::queries&, queries::type)
    {
    }

    // clang-format off
    inline void alloc() {}
    inline void dealloc() {}
    inline u64 sample() { return 0; }

    // clang-format on
};
#endif

struct null_query_t
{
    null_query_t() = default;

    null_query_t(features::queries&, queries::type)
    {
    }

    // clang-format off
    inline void alloc() {}
    inline void dealloc() {}
    inline void start() {}
    inline void stop() {}
    inline i64 resultSync() const { return 0; }
    inline std::optional<i64> result() const { return std::nullopt; }

    // clang-format on
};

#if defined(GL_EXT_disjoint_timer_query)
namespace ext_disjoint_timer {
namespace detail {
using namespace ::gl::ext::disjoint_timer_query;
}

struct query_t
{
    query_t(features::queries&, queries::type type)
        : m_type(type)
    {
    }

    inline void alloc()
    {
        detail::gen_queries(SpanOne<u32>(m_handle));
    }

    inline void dealloc()
    {
        detail::delete_queries(SpanOne<u32>(m_handle));
        m_handle.release();
    }

    inline void start()
    {
        detail::begin_query(convert::to(m_type), m_handle);
    }

    inline void stop()
    {
        detail::end_query(convert::to(m_type));
    }

    inline i64 resultSync() const
    {
        i32 result = 0;
        detail::get_query_objectiv(
            m_handle,
            static_cast<group::query_object_parameter_name>(
                gl::ext::disjoint_timer_query::values::query_result),
            SpanOne(result));
        return result;
    }

    inline std::optional<i64> result() const
    {
        i32 available = 0;
        detail::get_query_objectiv(
            m_handle,
            static_cast<group::query_object_parameter_name>(
                gl::ext::disjoint_timer_query::values::query_result),
            SpanOne(available));
        if(!available)
            return std::nullopt;
        return resultSync();
    }

  private:
    hnd           m_handle;
    queries::type m_type;
};

} // namespace ext_disjoint_timer
#endif

struct api;

/*!
 * GPU time of spans of work, one at a time, from a small ring of queries read
 * only once their results are in, so nothing waits. Timestamps on core GL 3.3
 * or ARB_timer_query, as TIME_ELAPSED cannot nest within gpu_timer_t scopes;
 * TIME_ELAPSED on GL ES 3 with EXT_disjoint_timer_query and WebGL 2 with
 * EXT_disjoint_timer_query_webgl2. Otherwise unavailable
 */
struct span_timer_t
{
    /* False when the context cannot time spans */
    bool alloc(api& api);
    void dealloc();

    inline bool available() const
    {
        return m_available;
    }

    /* Skipped while every query still waits on its result */
    void begin();
    void end();
    /* ms of the newest span finished since the last call; spans the GPU was
     * disjoint across are dropped */
    std::optional<f32> collect();

  private:
    static constexpr size_t ring_size = 4;

    /* Start and end timestamps, or a TIME_ELAPSED query and nothing */
    std::array<std::array<u32, 2>, ring_size> m_queries{};
    size_t m_oldest{0};  /*!< First span waiting */
    size_t m_waiting{0}; /*!< Spans waiting on results */
    u32    m_stale{0};   /*!< Bit per span to drop */
    u32    m_stuck{0};   /*!< Collects with a full ring and nothing in */
    bool   m_open{false};
    bool   m_available{false};
    bool   m_timestamps{false};
    bool   m_disjoint{false}; /*!< GPU_DISJOINT_EXT */
};

} // namespace gleam
