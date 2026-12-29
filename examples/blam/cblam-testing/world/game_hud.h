#pragma once

#include "render/texture_pack.h"

#include <blam/common/hud.h>
#include <blam/volta/blam_tag_ref.h>
#include <coffee/components/subsystem.h>

#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace world {

/*! What the HUD of a Halo 2 or 3 map is drawn from, filled by its loader */
struct GameHud : compo::SubsystemBase
{
    using type = GameHud;

    struct weapon_t
    {
        blam::hud::layout_t layout;
        libc_types::u16     loaded_most{0};
    };

    std::unordered_map<libc_types::u32, weapon_t> weapons; /*!< By tag */
    blam::hud::layout_t                           unit;
    /*! What BitmapCache knows the layouts' images as */
    std::vector<blam::tagref_t> images;

    void clear()
    {
        weapons.clear();
        unit = {};
        images.clear();
    }
};

/*! The images a map's HUD layouts use, each read once */
struct HudImages
{
    using image_t = TexturePack::atlas_image_t;

    std::vector<std::shared_ptr<image_t const>> images;

    /*! RGBA8 texels as the cache takes them: B, G, R, A, whole blocks */
    static std::shared_ptr<image_t const> of_texels(
        std::vector<libc_types::u8> const& rgba, libc_types::u32 width, libc_types::u32 height);
    /*! BC1 to 3, whole blocks already */
    static std::shared_ptr<image_t const> of_blocks(
        blam::bitm::format_t format, std::vector<libc_types::u8> blocks, libc_types::u32 width, libc_types::u32 height);

    /*! The part `rect` (left, top, right, bottom) of a tag's image, of
     * `width` by `height`; read() gives it the first time it is asked for */
    template<typename F>
    std::optional<blam::hud::image_t> add(
        libc_types::u32                     tag,
        libc_types::u32                     image,
        libc_types::u32                     width,
        libc_types::u32                     height,
        typing::vector_types::Vecf4 const& rect,
        F&&                                 read)
    {
        auto [it, fresh] = m_index.try_emplace({tag, image}, -1);
        if(fresh)
            if(auto pixels = read())
            {
                it->second = static_cast<libc_types::i32>(images.size());
                images.push_back(std::move(pixels));
            }
        if(it->second < 0)
            return std::nullopt;
        auto const&                       kept = images[static_cast<size_t>(it->second)]->image.isize;
        typing::vector_types::Vecf2 const size(width, height);
        typing::vector_types::Vecf2 const part = size / typing::vector_types::Vecf2(kept.x, kept.y);
        return blam::hud::image_t{
            .index = it->second,
            .uv    = rect * typing::vector_types::Vecf4(part, part),
            .size  = typing::vector_types::Vecf2(rect.z - rect.x, rect.w - rect.y) * size,
        };
    }

    /*! A font's digits side by side in an image of their own: `glyph(c)`
     * gives each, or none */
    struct glyph_t
    {
        libc_types::u32              width{0}, height{0};
        libc_types::f32              advance{0.f};
        typing::vector_types::Vecf2  bearing{0.f}; /*!< As digits_t's */
        std::vector<libc_types::u8>  rgba;
    };
    std::shared_ptr<blam::hud::digits_t const> add_digits(
        libc_types::f32 height, std::function<std::optional<glyph_t>(char)> const& glyph);

  private:
    std::map<std::pair<libc_types::u32, libc_types::u32>, libc_types::i32> m_index;
};

/*! Hands a map's images to the bitmap cache, and the HUD their names in it */
void publish_hud(compo::EntityContainer& e, HudImages images);

} // namespace world
