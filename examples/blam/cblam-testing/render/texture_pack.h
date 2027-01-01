#pragma once

#include <blam/volta/blam_bitm.h>
#include <coffee/comp_app/file_mapper.h>
#include <coffee/components/types.h>
#include <peripherals/libc/types.h>

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/*! Extra textures for the maps' own bitmaps, from the sidecar
 *  tools/blam/texture-bake writes from the player's maps. Each bitmap tag can
 *  carry an image of any kind; all images of one kind share a size. Heights go
 *  into a texture array, normals and masks into the bitmap atlas */
struct TexturePack : compo::SubsystemBase
{
    using type = TexturePack;

    enum kind_t : libc_types::u8
    {
        height = 1, /*!< R = height, G = sqrt of the cone ratio over cone_max */
        normal  = 2, /*!< RG = x, y; +y along +v */
        surface = 3, /*!< 2x2 skin parameters, read on the CPU, see surface_t */
        mask    = 4, /*!< R = flesh, G = thin flesh that lets light through */
        relief = 5, /*!< R = a model's height, 128 at the surface, relief_max widths of the texture at 0 and 255;
                     *   G = how much tessellation rounds the model, the same all over */
        kind_count,
    };

    /*! A detail map's normals hold this many repeats of it each way; they tile
     *  densely, and few texels to a repeat are what stays visible from afar */
    static constexpr libc_types::f32 detail_repeats = 2.f;

    static constexpr libc_types::f32 relief_max = .04f;

    /*! An image for the bitmap atlas, posing as one of the map's own */
    struct atlas_image_t
    {
        blam::bitm::image_t                      image{};
        std::vector<std::vector<libc_types::u8>> levels;
    };

    struct layers_t
    {
        libc_types::u32                                     size{0};
        std::vector<libc_types::u8 const*>                  images; /*!< Each layer's base level, RG8, in the file */
        std::map<std::string, libc_types::i32, std::less<>> layers;

        libc_types::i32 layer_of(std::string_view tag) const
        {
            auto it = layers.find(tag);
            return it == layers.end() ? -1 : it->second;
        }
    };

    /*! For models without one: most have corners that are meant */
    static constexpr libc_types::f32 default_rounding = .5f;

    libc_types::f32 rounding_at(libc_types::i32 layer) const
    {
        auto const& set = kinds[relief];
        if(layer < 0 || static_cast<size_t>(layer) >= set.images.size())
            return default_rounding;
        return set.images[static_cast<size_t>(layer)][1] / 255.f;
    }

    /*! Scatter tint and wet sheen for a model's base map */
    struct surface_t
    {
        libc_types::f32 scatter[3];
        libc_types::f32 strength, sheen, power, wrap;
    };

    using resource_t = std::shared_ptr<comp_app::FileMapper::Resource>;

    /*! Looked for in the map's directory when no pack is given */
    static constexpr std::string_view default_name = "textures.bxtp";

    std::optional<platform::url::Url> url;  /*!< Fetched with each map; held from then on */
    bool                              picked{false}; /*!< url is default_name beside the map, not given */
    resource_t                        file; /*!< What the images point into */
    libc_types::u32                   revision{0}; /*!< Moves as another file is opened */

    libc_types::f32                  cone_max{0.f};
    std::array<layers_t, kind_count> kinds;

    layers_t const& operator[](kind_t kind) const
    {
        return kinds[kind];
    }

    std::optional<surface_t> surface_at(libc_types::i32 layer) const
    {
        auto const& set = kinds[surface];
        if(layer < 0 || static_cast<size_t>(layer) >= set.images.size())
            return std::nullopt;
        auto const* v = set.images[static_cast<size_t>(layer)];
        auto const  f = [v](int i) { return v[i] / 255.f; };
        return surface_t{
            .scatter  = {f(0), f(1), f(2)},
            .strength = f(3) * 2.f,
            .sheen    = f(4),
            .power    = std::exp2(f(5) * 7.f),
            .wrap     = f(6),
        };
    }

    /*! One layer with its mip chain, as a two-channel bitmap */
    std::shared_ptr<atlas_image_t const> atlas_image(kind_t kind, std::string_view tag) const
    {
        using libc_types::u8;
        auto const& set   = kinds[kind];
        auto const  layer = set.layer_of(tag);
        if(layer < 0)
            return nullptr;
        size_t const bytes = static_cast<size_t>(set.size) * set.size * 2;
        auto const*  base  = set.images[static_cast<size_t>(layer)];
        auto         out   = std::make_shared<atlas_image_t>();
        out->levels.emplace_back(base, base + bytes);
        for(size_t size = set.size / 2; size >= 4; size /= 2)
        {
            auto const&     from = out->levels.back();
            std::vector<u8> to(size * size * 2);
            for(size_t y = 0; y < size; y++)
                for(size_t x = 0; x < size; x++)
                    for(size_t c = 0; c < 2; c++)
                    {
                        auto const at = [&](size_t dx, size_t dy) {
                            return from[((y * 2 + dy) * size * 2 + x * 2 + dx) * 2 + c];
                        };
                        to[(y * size + x) * 2 + c] =
                            static_cast<u8>((at(0, 0) + at(1, 0) + at(0, 1) + at(1, 1) + 2) / 4);
                    }
            out->levels.push_back(std::move(to));
        }
        out->image.isize.x = static_cast<decltype(out->image.isize.x)>(set.size);
        out->image.isize.y = static_cast<decltype(out->image.isize.y)>(set.size);
        out->image.depth   = 1;
        out->image.type    = blam::bitm::type_t::tex_2d;
        out->image.format  = blam::bitm::format_t::A8Y8;
        out->image.mipmaps = static_cast<libc_types::u16>(out->levels.size() - 1);
        return out;
    }

    /*! Reads the pack's index; the images stay in the file. One that cannot
     *  be read leaves the pack empty */
    bool open(resource_t from)
    {
        if(from && from == file)
            return true;
        revision++;
        file     = std::move(from);
        cone_max = 0.f;
        kinds    = {};
        if(file && read_index())
            return true;
        file.reset();
        cone_max = 0.f;
        kinds    = {};
        return false;
    }

  private:
    static constexpr libc_types::u32 max_size = 4096;

    bool read_index()
    {
        using libc_types::u16;
        using libc_types::u32;
        using libc_types::u8;
        auto const  data = static_cast<semantic::BytesConst>(*file);
        auto const* at   = reinterpret_cast<u8 const*>(data.data);
        size_t      left = data.size;

        auto const take = [&](size_t bytes) -> u8 const* {
            if(bytes > left)
                return nullptr;
            auto const* out = at;
            at += bytes;
            left -= bytes;
            return out;
        };
        auto const read = [&take](auto& out) {
            auto const* from = take(sizeof(out));
            if(from)
                std::memcpy(&out, from, sizeof(out));
            return from != nullptr;
        };

        auto const* magic = take(4);
        u32         version{}, count{};
        if(!magic || std::memcmp(magic, "BXTP", 4) != 0 || !read(version) || version != 2 || !read(cone_max) ||
           !read(count))
            return false;
        for(u32 i = 0; i < count; i++)
        {
            u16         length{};
            u8          entry_kinds{};
            auto const* name = read(length) ? take(length) : nullptr;
            if(!name || !read(entry_kinds))
                return false;
            for(u8 k = 0; k < entry_kinds; k++)
            {
                u8  kind{};
                u16 width{}, rows{};
                if(!read(kind) || !read(width) || !read(rows))
                    return false;
                if(kind == 0 || kind >= kind_count || width == 0 || width != rows || width > max_size ||
                   (kind == surface && width != 2))
                    return false;
                auto const* image = take(static_cast<size_t>(width) * rows * 2);
                auto&       set   = kinds[kind];
                if(!image || (set.size != 0 && set.size != width))
                    return false;
                set.size = width;
                if(set.layers
                       .emplace(
                           std::string(reinterpret_cast<char const*>(name), length),
                           static_cast<libc_types::i32>(set.images.size()))
                       .second)
                    set.images.push_back(image);
            }
        }
        return true;
    }
};
