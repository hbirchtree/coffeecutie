#pragma once

#include <blam/volta/blam_bitm.h>
#include <coffee/components/types.h>
#include <peripherals/libc/types.h>

#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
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
        kind_count,
    };

    /*! An image for the bitmap atlas, posing as one of the map's own */
    struct atlas_image_t
    {
        blam::bitm::image_t                      image{};
        std::vector<std::vector<libc_types::u8>> levels;
    };

    struct layers_t
    {
        libc_types::u32             size{0};
        std::vector<libc_types::u8> pixels; /*!< Every layer's base level, RG8, in order */
        std::map<std::string, libc_types::i32, std::less<>> layers;

        libc_types::i32 layer_of(std::string_view tag) const
        {
            auto it = layers.find(tag);
            return it == layers.end() ? -1 : it->second;
        }
    };

    /*! Scatter tint and wet sheen for a model's base map */
    struct surface_t
    {
        libc_types::f32 scatter[3];
        libc_types::f32 strength, sheen, power, wrap;
    };

    libc_types::f32                  cone_max{0.f};
    std::array<layers_t, kind_count> kinds;

    layers_t const& operator[](kind_t kind) const
    {
        return kinds[kind];
    }

    std::optional<surface_t> surface_at(libc_types::i32 layer) const
    {
        auto const& set = kinds[surface];
        if(layer < 0 || (static_cast<size_t>(layer) + 1) * 8 > set.pixels.size())
            return std::nullopt;
        auto const* v = set.pixels.data() + static_cast<size_t>(layer) * 8;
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
        auto const   base  = set.pixels.begin() + static_cast<std::ptrdiff_t>(layer * bytes);
        auto         out   = std::make_shared<atlas_image_t>();
        out->levels.emplace_back(base, base + static_cast<std::ptrdiff_t>(bytes));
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

    bool load(std::string const& path)
    {
        std::ifstream   in(path, std::ios::binary);
        char            magic[4]{};
        libc_types::u32 version{}, count{};
        if(!in.read(magic, 4) || std::memcmp(magic, "BXTP", 4) != 0)
            return false;
        in.read(reinterpret_cast<char*>(&version), 4);
        in.read(reinterpret_cast<char*>(&cone_max), 4);
        in.read(reinterpret_cast<char*>(&count), 4);
        if(!in || version != 2)
            return false;
        for(libc_types::u32 i = 0; i < count; i++)
        {
            libc_types::u16 len{};
            libc_types::u8  entry_kinds{};
            in.read(reinterpret_cast<char*>(&len), 2);
            std::string name(len, '\0');
            in.read(name.data(), len);
            in.read(reinterpret_cast<char*>(&entry_kinds), 1);
            for(libc_types::u8 k = 0; k < entry_kinds; k++)
            {
                libc_types::u8  kind{};
                libc_types::u16 width{}, height_px{};
                in.read(reinterpret_cast<char*>(&kind), 1);
                in.read(reinterpret_cast<char*>(&width), 2);
                in.read(reinterpret_cast<char*>(&height_px), 2);
                size_t const bytes = static_cast<size_t>(width) * height_px * 2;
                if(!in || kind == 0 || kind >= kind_count || width != height_px || width == 0)
                    return false;
                auto& set = kinds[kind];
                if(set.size == 0)
                    set.size = width;
                if(set.size != width)
                    return false;
                auto const at = set.pixels.size();
                set.pixels.resize(at + bytes);
                in.read(reinterpret_cast<char*>(set.pixels.data() + at), static_cast<std::streamsize>(bytes));
                set.layers.emplace(name, static_cast<libc_types::i32>(set.layers.size()));
            }
            if(!in)
                return false;
        }
        return true;
    }
};
