#include "gx/geometry.h"

#include <coffee/core/CDebug>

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

template<typename Vertex>
mesh_t geometry_store::upload(semantic::Span<Vertex const> vertices, semantic::Span<u16 const> indices)
{
    auto vbo = m_api.alloc_buffer(gexxo::buffers::vertex, semantic::RSCA::ReadOnly);
    auto ebo = m_api.alloc_buffer(gexxo::buffers::element, semantic::RSCA::ReadOnly);
    vbo->commit(gsl::span<Vertex const>(vertices.data(), vertices.size()));
    ebo->commit(gsl::span<u16 const>(indices.data(), indices.size()));
    mesh_t out{
        .array    = m_api.alloc_vertex_array(),
        .indices  = static_cast<u32>(indices.size()),
        .vertices = static_cast<u32>(vertices.size()),
    };
    describe(*out.array, static_cast<Vertex const*>(nullptr));
    out.array->set_buffer(gexxo::buffers::vertex, vbo, 0);
    out.array->set_buffer(gexxo::buffers::element, ebo);
    out.bytes = vertices.size_bytes() + indices.size_bytes();
    m_bytes += out.bytes;
    return out;
}

mesh_t const& geometry_store::structure(BSPItem const& bsp, blam::bsp::material const& material)
{
    auto [it, added] = m_structure.try_emplace(&material);
    it->second.used  = m_frame;
    if(!added)
        return it->second;
    auto const vertices = material.vertices().data(bsp.bsp_magic);
    auto const faces    = material.indices(*bsp.mesh).data(bsp.bsp_magic);
    if(vertices.has_error() || faces.has_error() || vertices.value().empty() || faces.value().empty())
        return it->second;
    if(blam::from_le(material.pc.type) != blam::vert::vertex_type_t::sbsp_gx_vertex)
    {
        cWarning("gx: structure without GX vertices, was the map transcoded?");
        return it->second;
    }
    it->second = upload<bsp_vertex>(
        {reinterpret_cast<bsp_vertex const*>(vertices.value().data()),
         vertices.value().size_bytes() / sizeof(bsp_vertex)},
        {reinterpret_cast<u16 const*>(faces.value().data()), faces.value().size() * 3});
    it->second.used = m_frame;
    return it->second;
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
    auto [it, added] = m_models.try_emplace(&part);
    if(added)
        if(auto const from = source(cache, part))
            it->second = upload<model_vertex>(from->vertices, from->strip);
    it->second.used = m_frame;
    return it->second;
}

skinned_mesh_t const& geometry_store::skinned(ModelCache<halo_version>& cache, blam::mod2::part const& part)
{
    auto [it, added] = m_skinned.try_emplace(&part);
    it->second.used  = m_frame;
    if(!added)
        return it->second;
    auto const from = source(cache, part);
    if(!from)
        return it->second;
    for(auto& batch : gx_skin::split(
            std::vector<model_vertex>(from->vertices.begin(), from->vertices.end()),
            std::vector<u16>(from->strip.begin(), from->strip.end())))
        it->second.batches.push_back({
            .mesh = upload<skinned_vertex>(
                {batch.verts.data(), batch.verts.size()}, {batch.triangles.data(), batch.triangles.size()}),
            .keys = std::move(batch.keys),
        });
    return it->second;
}

void geometry_store::drop_unused()
{
    constexpr u32 idle = 8; /* frames */

    auto const unused = [this](auto const& entry) { return entry.second.used + idle < m_frame; };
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
    m_bytes = 0;
}

} // namespace gx
