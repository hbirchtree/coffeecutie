#pragma once

#include "caching/caching.h"
#include "selected_version.h"

#define GLM_ENABLE_EXPERIMENTAL
#include "../../gx-bsp/skinning.h"

#include <coffee/graphics/apis/gexxo/rhi.h>

#include <memory>
#include <vector>

namespace gx {

/* As MapTranscode writes them (sbsp_gx_vertex, mod2_gx_skinned_vertex) */
struct bsp_vertex
{
    f32             pos[3];
    f32             uv[2];
    libc_types::i16 light_uv[2]; /*!< 15 fraction bits */
    f32             detail_uv[2];
};

static_assert(sizeof(bsp_vertex) == 32);

struct model_vertex
{
    f32            pos[3];
    libc_types::i8 nrm[3]; /*!< 6 fraction bits, as GX lights them */
    u8             node0;  /*!< The nodes it hangs off; node1 0xFF = none */
    f32            uv[2];
    u8             node1;
    u8             weight; /*!< node0's, of 255 */
    u8             pad[2];
};

static_assert(sizeof(model_vertex) == 28);

/* Vertices and indices in main memory, where the GP can read them */
struct mesh_t
{
    std::shared_ptr<gexxo::vertex_array_t> array;
    u32                                    indices{0};
    u32                                    vertices{0};
    u32                                    bytes{0};
    u32                                    used{0}; /*!< Frame it was last drawn in */
};

/* A model part's triangles, by the ten matrices or fewer they need */
struct skinned_mesh_t
{
    struct batch_t
    {
        mesh_t                      mesh;
        std::vector<gx_skin::key_t> keys;
    };

    std::vector<batch_t> batches;
    u32                  used{0};
};

/* What has been drawn of the map so far, copied when it is first seen */
struct geometry_store
{
    explicit geometry_store(gexxo::api& api)
        : m_api(api)
    {
    }

    mesh_t const& structure(BSPItem const& bsp, blam::bsp::material const& material);
    mesh_t const& model(ModelCache<halo_version>& cache, blam::mod2::part const& part);
    skinned_mesh_t const& skinned(ModelCache<halo_version>& cache, blam::mod2::part const& part);

    void begin_frame()
    {
        m_frame++;
    }
    /* What wasn't drawn for a while, once the GP is done */
    void drop_unused();
    void clear();

    u32 bytes() const
    {
        return m_bytes;
    }

  private:
    struct source_t
    {
        semantic::Span<model_vertex const> vertices;
        semantic::Span<u16 const>          strip;
    };

    static std::optional<source_t> source(ModelCache<halo_version>& cache, blam::mod2::part const& part);

    template<typename Vertex>
    mesh_t upload(semantic::Span<Vertex const> vertices, semantic::Span<u16 const> indices);

    gexxo::api&                    m_api;
    std::map<void const*, mesh_t>         m_structure, m_models;
    std::map<void const*, skinned_mesh_t> m_skinned;
    u32                                   m_bytes{0};
    u32                                   m_frame{0};
};

} // namespace gx
