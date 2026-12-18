#pragma once

#include <coffee/components/types.h>
#include <peripherals/libc/types.h>

#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

/*! Height and cone step maps for parallax occlusion, from the sidecar
 *  tools/blam/parallax-bake writes from the player's own maps. One RG8 image
 *  per bitmap tag (R = height, G = sqrt of the cone ratio over cone_max) */
struct ParallaxPack : compo::SubsystemBase
{
    using type = ParallaxPack;

    libc_types::u32             size{0};
    libc_types::f32             cone_max{0.f};
    std::vector<libc_types::u8> pixels; /*!< Every layer's base level, in order */
    std::map<std::string, libc_types::i32, std::less<>> layers;

    bool empty() const
    {
        return layers.empty();
    }

    libc_types::i32 layer_of(std::string_view tag) const
    {
        auto it = layers.find(tag);
        return it == layers.end() ? -1 : it->second;
    }

    bool load(std::string const& path)
    {
        std::ifstream in(path, std::ios::binary);
        char          magic[4]{};
        libc_types::u32 version{}, count{};
        if(!in.read(magic, 4) || std::memcmp(magic, "BPLX", 4) != 0)
            return false;
        in.read(reinterpret_cast<char*>(&version), 4);
        in.read(reinterpret_cast<char*>(&size), 4);
        in.read(reinterpret_cast<char*>(&count), 4);
        in.read(reinterpret_cast<char*>(&cone_max), 4);
        if(!in || version != 1 || size == 0 || size > 2048)
            return false;
        size_t const image = static_cast<size_t>(size) * size * 2;
        pixels.resize(image * count);
        for(libc_types::u32 i = 0; i < count; i++)
        {
            libc_types::u16 len{};
            in.read(reinterpret_cast<char*>(&len), 2);
            std::string name(len, '\0');
            in.read(name.data(), len);
            in.read(reinterpret_cast<char*>(pixels.data() + image * i), static_cast<std::streamsize>(image));
            if(!in)
                return false;
            layers.emplace(std::move(name), static_cast<libc_types::i32>(i));
        }
        return true;
    }
};
