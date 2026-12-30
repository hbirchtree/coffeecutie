#pragma once

#include "gx/quads.h"
#include "ui/ui_caching.h"
#include "ui/ui_quads.h"

#include <map>

namespace gx {

/* The menus UIRenderer laid out */
struct menu_t
{
    using bitmaps_t = BitmapCache<halo_version>;
    using fonts_t   = FontCache<halo_version>;

    void draw(quads_t& quads, UIQuads const& menu, bitmaps_t& bitmaps, fonts_t& fonts, texture_store& textures);

    void clear()
    {
        m_fonts.clear();
    }

  private:
    texture_ptr const& font(fonts_t& fonts, u32 id);

    std::map<u32, texture_ptr> m_fonts; /*!< By atlas_layer */
};

} // namespace gx
