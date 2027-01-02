#include "gx/geometry.h"

#include "gx/faults.h"
#include "gx/strips.h"

#include <coffee/core/CDebug>

#include <new>

namespace gx {
namespace {

using attr_t         = gexxo::vertex_attribute;
using skinned_vertex = gx_skin::batch_vertex<model_vertex>;
using semantic::type_t;

/* In GX's order: matrix index, position, normal, texture coordinates */
void describe(gexxo::vertex_array_t& out, bsp_vertex const*)
{
    u32 const stride = sizeof(bsp_vertex);
    out.add({.index = 0, .role = attr_t::position, .value = {.offset = 0, .stride = stride, .count = 3}});
    out.add(
        {.index = 1,
         .role  = attr_t::texcoord0,
         .value = {.offset = offsetof(bsp_vertex, uv), .stride = stride, .count = 2}});
    out.add(
        {.index = 2,
         .role  = static_cast<attr_t::role_t>(attr_t::texcoord0 + 1),
         .value = {.offset = offsetof(bsp_vertex, light_uv),
                   .stride = stride,
                   .count  = 2,
                   .type   = type_t::i16,
                   .frac   = 15}});
    out.add(
        {.index = 3,
         .role  = static_cast<attr_t::role_t>(attr_t::texcoord0 + 2),
         .value = {.offset = offsetof(bsp_vertex, detail_uv), .stride = stride, .count = 2}});
}

void describe_model(gexxo::vertex_array_t& out, u32 index, u32 at, u32 stride)
{
    out.add({.index = index, .role = attr_t::position, .value = {.offset = at, .stride = stride, .count = 3}});
    out.add(
        {.index = index + 1,
         .role  = attr_t::normal,
         .value = {.offset = at + offsetof(model_vertex, nrm),
                   .stride = stride,
                   .count  = 3,
                   .type   = type_t::i8,
                   .frac   = 6}});
    out.add(
        {.index = index + 2,
         .role  = attr_t::texcoord0,
         .value = {.offset = at + offsetof(model_vertex, uv), .stride = stride, .count = 2}});
}

void describe(gexxo::vertex_array_t& out, model_vertex const*)
{
    describe_model(out, 0, 0, sizeof(model_vertex));
}

void describe(gexxo::vertex_array_t& out, skinned_vertex const*)
{
    out.add(
        {.index = 0,
         .role  = attr_t::matrix_index,
         .value = {.offset = 0, .stride = sizeof(skinned_vertex), .count = 1, .type = type_t::u8}});
    describe_model(out, 1, offsetof(skinned_vertex, v), sizeof(skinned_vertex));
}

} // namespace

/* What the game may ask for between two frames */
constexpr u32 play_needs = 1024 * 1024;
constexpr u32 least_block = 256 * 1024;

void geometry_memory::hold(u32 size)
{
    /* As much of it as there is a piece for */
    for(; !m_pool && size >= least_block; size -= least_block)
        if(!m_pool.emplace(size).size())
            m_pool.reset();
}

void* geometry_memory::do_allocate(size_t bytes, size_t align)
{
    if(m_pool)
        if(auto* block = m_pool->alloc(bytes))
            return block;
    if(free_memory() < bytes + play_needs)
        throw std::bad_alloc();
    return std::pmr::new_delete_resource()->allocate(bytes, align);
}

void geometry_memory::do_deallocate(void* block, size_t bytes, size_t align)
{
    if(m_pool && m_pool->holds(static_cast<u8*>(block)))
        m_pool->free(static_cast<u8*>(block), bytes);
    else
        std::pmr::new_delete_resource()->deallocate(block, bytes, align);
}

template<typename Vertex>
mesh_t geometry_store::upload(semantic::Span<Vertex const> vertices, semantic::Span<u16 const> indices)
{
    return upload<Vertex>(
        vertices.size(), [&](Vertex* out) { std::copy(vertices.begin(), vertices.end(), out); }, indices);
}

template<typename Vertex, typename Fill>
mesh_t geometry_store::upload(size_t count, Fill&& fill, semantic::Span<u16 const> indices)
{
    auto const buffer = [this](auto type) {
        return m_api.alloc_buffer(type, semantic::RSCA::ReadOnly, {.memory = &m_memory});
    };
    auto vbo = buffer(gexxo::buffers::vertex);
    auto ebo = buffer(gexxo::buffers::element);
    vbo->commit(count * sizeof(Vertex));
    fill(vbo->template map<Vertex>().data());
    vbo->unmap();
    ebo->commit(gsl::span<u16 const>(indices.data(), indices.size()));
    mesh_t out{
        .array    = m_api.alloc_vertex_array(),
        .indices  = static_cast<u32>(indices.size()),
        .vertices = static_cast<u32>(count),
    };
    describe(*out.array, static_cast<Vertex const*>(nullptr));
    out.array->set_buffer(gexxo::buffers::vertex, vbo, 0);
    out.array->set_buffer(gexxo::buffers::element, ebo);
    out.bytes = count * sizeof(Vertex) + indices.size_bytes();
    m_bytes += out.bytes;
    return out;
}

template<typename Mesh, typename Make>
Mesh const& geometry_store::find_or_make(std::map<void const*, Mesh>& made, void const* key, Make&& make)
{
    static Mesh const none{};

    if(auto it = made.find(key); it != made.end())
    {
        it->second.used = m_frame;
        return it->second;
    }
    if(m_short)
        return none;
    u32 const before = m_bytes;
    try
    {
        Mesh mesh = make();
        mesh.used = m_frame;
        return made.emplace(key, std::move(mesh)).first->second;
    } catch(std::bad_alloc const&)
    {
        m_bytes = before;
        m_short = true;
        return none;
    }
}

mesh_t const& geometry_store::structure(BSPItem const& bsp, blam::bsp::material const& material)
{
    return find_or_make(m_structure, &material, [&]() -> mesh_t {
        auto const vertices = material.vertices().data(bsp.bsp_magic);
        auto const faces    = material.indices(*bsp.mesh).data(bsp.bsp_magic);
        if(vertices.has_error() || faces.has_error() || vertices.value().empty() || faces.value().empty())
            return {};
        if(blam::from_le(material.pc.type) != blam::vert::vertex_type_t::sbsp_gx_vertex)
        {
            cWarning("gx: structure without GX vertices, was the map transcoded?");
            return {};
        }
        semantic::Span<u16 const> const list{
            reinterpret_cast<u16 const*>(faces.value().data()), faces.value().size() * 3};
        auto const strip = strip_of({list.data(), list.size()});
        mesh_t     out   = upload<bsp_vertex>(
            {reinterpret_cast<bsp_vertex const*>(vertices.value().data()),
             vertices.value().size_bytes() / sizeof(bsp_vertex)},
            strip.empty() ? list : semantic::Span<u16 const>{strip.data(), strip.size()});
        out.strip = !strip.empty();
        return out;
    });
}

std::optional<geometry_store::source_t> geometry_store::source(
    ModelCache<halo_version>& cache, blam::mod2::part const& part)
{
    if(blam::from_le(part.vertex_type) != blam::vert::vertex_type_t::mod2_gx_skinned_vertex)
    {
        cWarning("gx: model without GX vertices, was the map transcoded?");
        return std::nullopt;
    }
    auto const vertices = cache.vertex_data(part);
    auto const strip    = cache.index_data(part);
    if(!vertices.has_value() || !strip.has_value() || vertices.value().empty() || strip.value().size() < 3)
        return std::nullopt;
    return source_t{
        {reinterpret_cast<model_vertex const*>(vertices.value().data()), blam::from_le(part.vert_count)},
        {reinterpret_cast<u16 const*>(strip.value().data()), strip.value().size()}};
}

mesh_t const& geometry_store::model(ModelCache<halo_version>& cache, blam::mod2::part const& part)
{
    return find_or_make(m_models, &part, [&]() -> mesh_t {
        auto const from = source(cache, part);
        return from ? upload<model_vertex>(from->vertices, from->strip) : mesh_t{};
    });
}

skinned_mesh_t const& geometry_store::skinned(ModelCache<halo_version>& cache, blam::mod2::part const& part)
{
    return find_or_make(m_skinned, &part, [&] {
        skinned_mesh_t out;
        if(auto const from = source(cache, part))
            gx_skin::split_each<true>(
                from->vertices, from->strip,
                [&](size_t count, auto const& fill, auto const& indices, auto const& keys, bool strip) {
                    out.batches.push_back({
                        .mesh = upload<skinned_vertex>(count, fill, {indices.data(), indices.size()}),
                        .keys = keys,
                        .strip = strip,
                    });
                });
        return out;
    });
}

void geometry_store::drop_unused()
{
    u32 const idle = m_short ? 1 : 8; /* frames */

    auto const unused = [this, idle](auto const& entry) { return entry.second.used + idle < m_frame; };
    auto const drop   = [&](auto const& entry) {
        if(unused(entry))
            m_bytes -= entry.second.bytes;
        return unused(entry);
    };
    std::erase_if(m_structure, drop);
    std::erase_if(m_models, drop);
    std::erase_if(m_skinned, [&](auto const& entry) {
        if(unused(entry))
            for(auto const& batch : entry.second.batches)
                m_bytes -= batch.mesh.bytes;
        return unused(entry);
    });
}

void geometry_store::clear()
{
    m_structure.clear();
    m_models.clear();
    m_skinned.clear();
    m_memory.release();
    m_bytes = 0;
}

} // namespace gx
