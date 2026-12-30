#pragma once

#include "caching/bitmap_cache.h"
#include "selected_version.h"

#include <coffee/graphics/apis/gexxo/rhi.h>
#include <platforms/gekko/paged_mmap.h>

#include <map>
#include <memory>

namespace gx {

using texture_ptr = std::shared_ptr<gexxo::texture_t>;

/* One block for all texels, so that their coming and going leaves the rest of
 * memory whole */
struct texel_pool_t
{
    explicit texel_pool_t(u32 size);
    ~texel_pool_t();
    texel_pool_t(texel_pool_t const&) = delete;

    u8*  alloc(u32 bytes);
    void free(u8* block, u32 bytes);
    u32  size() const
    {
        return m_size;
    }

  private:
    static u32 round(u32 bytes)
    {
        return (bytes + 31) & ~31u;
    }

    u8*                m_base;
    u32                m_size;
    std::map<u32, u32> m_holes; /*!< Size by offset */
};

/* The images being drawn with, read out of the map as they are asked for:
 * MapTranscode stored them the way GX reads them. One is empty until it is
 * read. The longest unused make room for new ones */
struct texture_store
{
    using bitmaps_t = BitmapCache<halo_version>;

    /* wrap: GX_REPEAT, or GX_CLAMP for lightmaps and sprites */
    texture_ptr const& get(bitmaps_t& bitmaps, generation_idx_t id, u8 wrap = GX_REPEAT);
    texture_ptr const& get(bitmaps_t& bitmaps, BitmapItem const& item, u8 wrap = GX_REPEAT);

    void begin_frame()
    {
        m_frame++;
    }
    /* Takes in what was read and starts on the next; a few times a frame
     * keeps the drive going */
    void read_more(u32 micros = 6000);
    bool waiting() const
    {
        return m_job || !m_queue.empty();
    }
    /* Takes a map's block, once: of the `have` free all but what the `game` needs */
    void hold(u32 have, u32 game);
    /* When some found no room though all are in use: drops every one, to be
     * read a size smaller. After the GP is done with them */
    void shrink();
    bool short_of_room() const;
    /* After the GP is done with them */
    void clear();
    void start_map()
    {
        clear();
        m_pool.reset();
        m_smaller = 0;
        m_short   = false;
    }

    u32 bytes() const
    {
        return m_bytes;
    }
    size_t count() const
    {
        return m_entries.size();
    }

  private:
    struct entry_t
    {
        texture_ptr texture;
        u32         bytes{0};
        u32         used{0};     /*!< Frame it was last drawn in */
        u32         retry_at{0}; /*!< Frame to try again in, when it found no room */
    };
    using key_t = std::pair<blam::bitm::image_t const*, u8>;

    /* Which of an image's bytes are wanted, and what becomes of them */
    struct plan_t
    {
        u32                  skip{0}, size{0}; /*!< Of what is stored */
        u32                  bytes{0};         /*!< As a texture */
        u16                  w{0}, h{0};
        u8                   format{0}, levels{0};
        blam::bitm::format_t raw{};
        bool                 tiled{true}, swizzled{false};
    };

    struct job_t
    {
        key_t     key;
        plan_t    plan;
        u8 const* from{nullptr}; /*!< In the map */
        u8*       into{nullptr};
        u32       pad{0}; /*!< Before its first byte */
        u32       got{0}, asked{0};
    };

    static std::optional<plan_t> plan(blam::bitm::image_t const& img, u32 smaller);

    static u32 plan_bytes(plan_t const& plan);
    bool evict();
    bool make_room(u32 bytes);
    u8*  alloc(u32 bytes);
    void enqueue(bitmaps_t& bitmaps, BitmapItem const& item, key_t const& key, entry_t& out);
    bool next_job();
    void finish_job(bool ok);

    std::shared_ptr<texel_pool_t>         m_pool; /*!< Kept by each texture too */
    std::map<key_t, entry_t>              m_entries;
    std::multimap<u8 const*, job_t>       m_queue; /*!< By place on the disc */
    std::optional<job_t>                  m_job;
    volatile platform::file::gekko::vmem::read_state_t m_state{};
    u8 const*                             m_last{nullptr};
    u32                                   m_bytes{0};
    u32                                   m_smaller{0}; /*!< Halvings, of all */
    bool                                  m_short{false};
    u32                                   m_frame{0};
};

} // namespace gx
