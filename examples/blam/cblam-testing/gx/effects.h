#pragma once

#include "gx/quads.h"
#include "render/effects.h"

#include <map>
#include <tuple>

namespace gx {

/* The EffectScene as camera-facing quads, as EffectDrawer places them */
struct effects_t
{
    using bitmaps_t = BitmapCache<halo_version>;

    struct viewer_t
    {
        Matf4 view{1.f};
        Vecf3 eye{};
        f32   fov_y{70.f}, aspect{1.f};
        u32   seat{0};
    };

    /* Fills quads with what is in the world, or with what this seat's
     * first-person models give off */
    void build(
        quads_t& quads, EffectScene const& scene, bitmaps_t& bitmaps, texture_store& textures, viewer_t const& viewer,
        bool first_person);
    /* In view space, drawn without a view or depth */
    void build_flares(
        quads_t& quads, EffectScene const& scene, bitmaps_t& bitmaps, texture_store& textures, viewer_t const& viewer);

    void clear()
    {
        m_images.clear();
    }

  private:
    /* A sequence's frame: a sprite on a sheet, or a whole image */
    struct image_t
    {
        generation_idx_t bitmap;
        Vecf4            rect{0.f, 0.f, 1.f, 1.f}; /*!< left, top, right, bottom */
        Vecf2            pivot{.5f, .5f};          /*!< The registration point in the frame */
        f32              aspect{1.f};
        bool             glow{false}; /*!< No bitmap: a soft round one */
    };

    image_t const&     image(bitmaps_t& bitmaps, blam::tagref_t const* bitmap, i16 sequence, i16 frame);
    texture_ptr const& texture(bitmaps_t& bitmaps, texture_store& textures, image_t const& image, u8 wrap);

    std::map<std::tuple<blam::tagref_t const*, i16, i16>, image_t> m_images;
    std::vector<std::pair<f32, EffectScene::sprite_t const*>>      m_sprites;
    texture_ptr                                                    m_glow;
};

} // namespace gx
