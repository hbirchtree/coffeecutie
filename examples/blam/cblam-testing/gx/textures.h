#pragma once

#include "caching/bitmap_cache.h"
#include "selected_version.h"

#include <coffee/graphics/apis/gexxo/rhi.h>

#include <map>
#include <memory>

namespace gx {

using texture_ptr = std::shared_ptr<gexxo::texture_t>;

/* The images being drawn with, copied out of the map as they are asked for:
 * MapTranscode stored them the way GX reads them. The longest unused make
 * room for new ones */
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
    /* After the GP is done with them */
    void clear();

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

    bool make_room(u32 bytes);
    void load(bitmaps_t& bitmaps, BitmapItem const& item, u8 wrap, entry_t& out);

    std::map<std::pair<blam::bitm::image_t const*, u8>, entry_t> m_entries;
    u32                                                          m_bytes{0};
    u32                                                          m_frame{0};
};

} // namespace gx
