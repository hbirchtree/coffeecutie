#pragma once

#include "caching/caching.h"
#include "gx/block_pool.h"
#include "selected_version.h"

#define GLM_ENABLE_EXPERIMENTAL
#include "../../gx-bsp/skinning.h"

#include <coffee/graphics/apis/gexxo/rhi.h>

#include <memory>
#include <memory_resource>
#include <optional>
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
    bool                                   strip{false};
};

/* A model part's triangles, by the ten matrices or fewer they need */
struct skinned_mesh_t
{
    struct batch_t
    {
        mesh_t                      mesh;
        std::vector<gx_skin::key_t> keys;
        bool                        strip{false};
    };

    std::vector<batch_t> batches;
    u32                  used{0};
};

/* A block for vertices and indices; what it has no room for goes elsewhere */
struct geometry_memory final : std::pmr::memory_resource
{
    void hold(u32 size);
    bool held() const
    {
        return m_pool.has_value();
    }
    /* Once nothing is in it */
    void release()
    {
        m_pool.reset();
    }

  private:
    void* do_allocate(size_t bytes, size_t align) override;
    void  do_deallocate(void* block, size_t bytes, size_t align) override;
    bool  do_is_equal(std::pmr::memory_resource const& other) const noexcept override
    {
        return this == &other;
    }

    std::optional<block_pool_t> m_pool;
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
    /* Where a part's vertices are; empty without any */
    static semantic::Span<model_vertex const> vertices(
        ModelCache<halo_version>& cache, blam::mod2::part const& part)
    {
        auto const from = source(cache, part);
        return from ? from->vertices : semantic::Span<model_vertex const>{};
    }

    /* For what else takes the place of geometry. Empty before clear() */
    std::pmr::memory_resource& memory()
    {
        return m_memory;
    }
    /* Takes a map's block, once */
    void hold(u32 size)
    {
        m_memory.hold(size);
    }
    bool held() const
    {
        return m_memory.held();
    }
    void begin_frame()
    {
        m_frame++;
        m_short = false;
    }
    /* Something had no room this frame: it is left out until there is */
    bool short_of_room() const
    {
        return m_short;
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

    /* What `make` fills in when it isn't in `made` yet, or nothing if there is no room */
    template<typename Mesh, typename Make>
    Mesh const& find_or_make(std::map<void const*, Mesh>& made, void const* key, Make&& make);

    template<typename Vertex>
    mesh_t upload(semantic::Span<Vertex const> vertices, semantic::Span<u16 const> indices);
    /* fill() writes `count` vertices to where they stay */
    template<typename Vertex, typename Fill>
    mesh_t upload(size_t count, Fill&& fill, semantic::Span<u16 const> indices);

    gexxo::api&                           m_api;
    geometry_memory                       m_memory; /*!< Before what is in it */
    std::map<void const*, mesh_t>         m_structure, m_models;
    std::map<void const*, skinned_mesh_t> m_skinned;
    u32                                   m_bytes{0};
    u32                                   m_frame{0};
    bool                                  m_short{false};
};

} // namespace gx
