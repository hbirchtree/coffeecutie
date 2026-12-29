#pragma once

#include "caching/caching_item.h"
#include "data.h"
#include "caching/data_cache.h"
#include "caching/resource_creation.h"
#include "graphics_api.h"

#include <blam/volta/blam_p8_palette.h>
#include <blam/common/swizzle.h>
#include <coffee/graphics/apis/gleam/rhi_texture_atlas.h>
#include <chrono>
#include <deque>
#include <mutex>

using BitmapManifest =
    compo::SubsystemManifest<empty_list_t, empty_list_t, empty_list_t>;

using compo::time_point;
using libc_types::u8;

template<typename V>
struct BitmapCache
    : DataCache<
          BitmapItem,
          std::tuple<blam::tag_index<>, i16>,
          blam::tagref_t const&,
          i16>
    , compo::RestrictedSubsystem<BitmapCache<V>, BitmapManifest>
{
    using type  = BitmapCache<V>;
    using Proxy = compo::proxy_of<BitmapManifest>;

    struct TextureBucket
    {
        std::shared_ptr<gfx::texture_t> surface;
        std::shared_ptr<gfx::sampler_t> sampler;

        u32                ptr;
        PixDesc            fmt;
        blam::bitm::type_t type;

        u32 mip_bias{0};

        Veci2 max_size{};
        u32   layers{0};
        /* Bumped when storage is replaced: decodes queued before it are stale */
        std::shared_ptr<u32> generation{std::make_shared<u32>(0)};

        gfx::texture_atlas_t packer;
        std::string          debug_name;

        template<typename T>
        auto& texture_as()
        {
            return *std::dynamic_pointer_cast<T>(surface);
        }
    };

    struct bitmap_slot_t
    {
        Veci2 max_size{}; /* bucket dimensions the UVs were normalized by */
        u32   layer{0};
        u32   array_level{0}; /* mip level a sub-sized cube sits at */
        Veci2 pixel_offset{}; /* where the upload writes */
        Veci2 gutter{};       /* wrap padding reserved around the tile */
        Vecf2 offset{};       /* normalized, what the shader samples with */
        Vecf2 scale{};
        u32   mip_base{0};
        u32   mip_last{0};
    };

    BitmapCache(gfx::api* allocator, RenderingParameters const* params)
        : allocator(allocator)
        , params(params)
    {
        supports_tex3d = allocator->feature_info().texture.texture_3d;
        decode_bc      = decodes_bc(*allocator);
    }

    inline void load_from(blam::map_container<V> const& map)
    {
        index = blam::tag_index_view(map);
        magic = map.magic;
        if(map.map->version == blam::version_t::xbox)
        {
            bitm_magic             = map.magic;
            bitm_magic.virtual_base = 0;
        }
        m_adopted.clear();
        evict_all();
    }

    /*! Takes another game's images in place of a map's, and names them */
    std::vector<blam::tagref_t> adopt(std::vector<std::shared_ptr<TexturePack::atlas_image_t const>> images)
    {
        index     = decltype(index){};
        magic     = blam::map_ptr{};
        m_adopted = std::move(images);
        evict_all();
        begin_map();
        std::vector<blam::tagref_t> out(m_adopted.size());
        for(size_t i = 0; i < out.size(); i++)
        {
            out[i].tag_class = blam::basic_tag_class<std::endian::little>::of(blam::tag_class_t::bitm);
            out[i].tag_id    = blam::tag_index<>{adopted_tag + static_cast<u32>(i)};
        }
        return out;
    }

    /*! Should not be called if we're parsing Xbox maps! */
    inline void load_bitmaps_from(blam::map_ptr const& bitmap_magic)
    {
        index.add_atlas(blam::atlas_type_t::bitmaps, bitmap_magic.data());
        bitm_header = blam::atlas_view::from_data(bitmap_magic.data());
        bitm_magic  = bitmap_magic;
        bitm_magic.virtual_base = 0;
    }

    blam::tag_index_view<V>    index;
    gfx::api*                  allocator;
    RenderingParameters const* params;

    blam::map_ptr    magic;
    blam::map_ptr    bitm_magic;
    blam::atlas_view bitm_header;

    struct storage_reservation_t
    {
        PixDesc            fmt;
        blam::bitm::type_t type;
        Veci2              max_size{};
    };

    struct census_entry_t
    {
        bitm_format_hash bucket;
        Veci2            size{};
        u32              bias{0};
        u16              mipmaps{0};
        bool             own_layer{false};
    };

    using slot_map_t = std::map<std::tuple<blam::tag_index<>, i16>, bitmap_slot_t>;

    std::map<bitm_format_hash, TextureBucket>           tex_buckets;
    std::map<bitm_format_hash, storage_reservation_t>   m_reservations;
    std::map<std::tuple<blam::tag_index<>, i16>, census_entry_t> m_census;
    slot_map_t                                          m_slots;

    static constexpr u32 adopted_tag = 0xAD000000;
    std::vector<std::shared_ptr<TexturePack::atlas_image_t const>> m_adopted; /*!< By tag past `adopted_tag` */

    u32  max_mipmap{3};
    bool supports_tex3d{true};
    bool decode_bc{false}; /* BC1-3 go to the RGBA8 bucket, see decodes_bc() */
    /* Extra images for the map's bitmaps, atlased beside them */
    TexturePack const* textures{nullptr};
    static constexpr std::array atlased_kinds{TexturePack::normal, TexturePack::mask};

    /* A pack image's place in its bitmap's keys, below the -1 of no image */
    static constexpr i16 pack_index(TexturePack::kind_t kind)
    {
        return static_cast<i16>(-1 - kind);
    }

    generation_idx_t pack_image(blam::tagref_t const& bitmap, TexturePack::kind_t kind)
    {
        i16 const idx = pack_index(kind);
        if(!bitmap.valid() || !m_census.contains(std::make_tuple(bitmap.tag_id, idx)))
            return {};
        return this->predict(bitmap, idx);
    }

    /* Where BC1-3 are decoded, off the main thread; null decodes in place */
    rq::runtime_queue* decode_queue{nullptr};

    struct decoded_upload_t
    {
        std::shared_ptr<gfx::compat::texture_2da_t> surface;
        std::shared_ptr<u32>                        generation;
        u32                                         expected;
        std::vector<u8>                             bits;
        Veci3                                       offset;
        Veci3                                       extent;
        u32                                         level;
    };
    struct decoded_queue_t
    {
        std::mutex                   lock;
        std::deque<decoded_upload_t> ready;
    };
    /* Filled by the decoder, drained a few milliseconds per frame */
    std::shared_ptr<decoded_queue_t> decoded{std::make_shared<decoded_queue_t>()};
    static constexpr auto upload_budget = std::chrono::milliseconds(4);

    void start_restricted(Proxy&, time_point const&)
    {
        auto const start = std::chrono::steady_clock::now();
        while(std::chrono::steady_clock::now() - start < upload_budget)
        {
            decoded_upload_t next;
            {
                std::lock_guard _(decoded->lock);
                if(decoded->ready.empty())
                    return;
                next = std::move(decoded->ready.front());
                decoded->ready.pop_front();
            }
            if(*next.generation != next.expected)
                continue;
            next.surface->upload(std::move(next.bits), next.offset, next.extent, static_cast<i32>(next.level));
        }
    }
#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
    /* Decoded RGBA as the RGBA8 bucket's B,G,R,A bytes */
    static constexpr gfx::texture_t::soft_swizzle_t bgra_order{{
        gfx::textures::swizzle_t::blue,
        gfx::textures::swizzle_t::green,
        gfx::textures::swizzle_t::red,
        gfx::textures::swizzle_t::alpha,
    }};
#endif

    static inline bitm_format_hash create_hash(
        PixDesc const& fmt, blam::bitm::type_t type)
    {
        return std::make_tuple(
            type, fmt.pixfmt, fmt.comp, fmt.bfmt, fmt.cmpflg, fmt.pixflg);
    }

    static bool is_bc(blam::bitm::format_t format)
    {
        using blam::bitm::format_t;
        return format == format_t::BC1 || format == format_t::BC2 || format == format_t::BC3;
    }

    PixDesc upload_fmt(blam::bitm::image_t const& image) const
    {
        if(image.format == blam::bitm::format_t::P8 || (decode_bc && is_bc(image.format)))
            return PixDesc(pix_fmt::RGBA8, bit_fmt::u8, pix_components::RGBA);
        return image.to_fmt();
    }


    template<typename T>
    requires std::is_same_v<T, gfx::compat::texture_2da_t>
    auto bucket_to_type()
    {
        return gfx::textures::d2_array;
    }

    template<typename T>
    requires std::is_same_v<T, gfx::compat::texture_cube_array_t>
    auto bucket_to_type()
    {
        return gfx::textures::cube_array;
    }

    template<typename T>
    TextureBucket& get_bucket(
        PixDesc const&     fmt,
        blam::bitm::type_t type = blam::bitm::type_t::tex_2d)
    {
        using typing::Filtering;

        auto hash = create_hash(fmt, type);

        auto it = tex_buckets.find(hash);

        if(it != tex_buckets.end())
            return it->second;

        auto& bucket = tex_buckets.insert({hash, {}}).first->second;

        bucket.ptr = 0;
        bucket.fmt = fmt;

        bool no_mipmap = fmt.pixfmt == pix_fmt::RGB565;

        /* At least one level stays: a bias of max_mipmap left no storage */
        bucket.mip_bias = no_mipmap ? 0 : std::min(params->mipmap_bias, max_mipmap - 1);

        if constexpr(std::is_same_v<T, gfx::compat::texture_cube_array_t>)
        {
            auto surface = std::make_shared<gfx::compat::texture_cube_array_t>(
                allocator, fmt, max_mipmap);
            surface->set_usage_hint(
                gfx::compat::texture_usage_hint_t::per_base_instance);
            /* GL ES 2 samples a cube's base level only: each gets a texture
             * its own size */
            if(!supports_tex3d)
                surface->set_usage_hint(
                    gfx::compat::texture_usage_hint_t::sparse_atlas);
            bucket.surface = std::move(surface);
        } else
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
            if constexpr(std::is_same_v<T, gfx::texture_3d_t>)
        {
            // TODO: Find fallback on GL ES 2.0
            // Problem here is that shader_plasma uses TWO 3D textures
            // So shimming it to single-texture is not an option
            // Special-case shader_plasma on GL ES 2.0?
            bucket.surface =
                allocator->alloc_texture(gfx::textures::d3, fmt, max_mipmap);
        } else
#endif
        {
            auto surface = std::make_shared<gfx::compat::texture_2da_t>(
                allocator, fmt, no_mipmap ? 1 : (max_mipmap - bucket.mip_bias));
            surface->set_usage_hint(
                gfx::compat::texture_usage_hint_t::sparse_atlas);
            bucket.surface = std::move(surface);
        }

        bucket.type    = type;
        bucket.sampler = bucket.surface->sampler();

        bucket.sampler->alloc();
        bucket.sampler->set_filtering(
            Filtering::Linear, Filtering::Linear, Filtering::Linear);
        bucket.sampler->set_anisotropic(4);

        return bucket;
    }

    template<typename BucketType>
    inline bool upload_mipmap(
        TextureBucket&       bucket,
        BitmapItem const&    img,
        blam::map_ptr const& magic,
        u16                  mipmap)
    {
        u32 mips = bucket.surface->m_mipmaps;

        if(mipmap + img.image.array_level >= mips ||
           mipmap > img.image.mip->mipmaps)
            return false;

        auto size = img.image.mip->isize;
        size.x >>= img.mipmaps.base + mipmap;
        size.y >>= img.mipmaps.base + mipmap;

        if(size.x % 4 != 0 || size.y % 4 != 0)
            return false;

        Veci2 const pool_offset = img.image.pixel_offset;
        u32 const   dst_level   = mipmap;

        mipmap += img.mipmaps.base;

        if(bucket.type == blam::bitm::type_t::tex_cube)
        {
            gfx::compat::texture_cube_array_t& texture =
                bucket.template texture_as<gfx::compat::texture_cube_array_t>();
            auto face_size = img.image.mip->layer_mip_bytes(mipmap);

            /* Xbox swizzles each cube face like a 2D texture; deswizzle per
             * face into a linear buffer (compressed faces are never swizzled
             * and don't set the flag). */
            const bool swizzled =
                (static_cast<u16>(img.image.mip->flags) &
                 static_cast<u16>(blam::bitm::flags_t::swizzled)) &&
                size.x > 0 && size.y > 0;
            const u32 bpp =
                swizzled
                    ? static_cast<u32>(
                          face_size / (static_cast<size_t>(size.x) * size.y))
                    : 0u;
            std::array<std::vector<u8>, 6> linear_faces;
            auto face = [&](u32 idx) -> semantic::Span<const u8> {
                semantic::Span<const u8> raw =
                    img.image.mip->template cube_face<V>(magic, idx, mipmap);
#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
                if(decode_bc && is_bc(img.image.mip->format))
                {
                    linear_faces[idx] = texture.transcode(
                        img.image.mip->to_fmt(), raw, size_3d<i32>{size.x, size.y, 1}, bgra_order);
                    return semantic::Span<const u8>(linear_faces[idx].data(), linear_faces[idx].size());
                }
#endif
                if(swizzled && bpp != 0)
                {
                    linear_faces[idx].resize(face_size);
                    if(blam::swizzle::deswizzle_bytes(
                           semantic::Span<const u8>(
                               raw.data(), raw.size_bytes()),
                           semantic::Span<u8>(
                               linear_faces[idx].data(),
                               linear_faces[idx].size()),
                           static_cast<u32>(size.x),
                           static_cast<u32>(size.y),
                           bpp))
                        return semantic::Span<const u8>(
                            linear_faces[idx].data(), linear_faces[idx].size());
                }
                return raw;
            };
            std::array<semantic::Span<const u8>, 6> faces = {{
                face(0),
                face(1),
                face(2),
                face(3),
                face(4),
                face(5),
            }};
            texture.upload(
                faces,
                Veci3{0, 0, img.image.layer},
                Veci3{size.x, size.y, 1},
                mipmap - img.mipmaps.base + img.image.array_level);
        } else
#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
            if(bucket.type == blam::bitm::type_t::tex_3d)
        {
            /* A volume is a texture of its own in the bucket, every level
             * uploaded whole; Xbox swizzles it in three dimensions */
            gfx::texture_3d_t& texture =
                bucket.template texture_as<gfx::texture_3d_t>();
            u32 const depth = std::max<u32>(
                static_cast<u32>(std::max<i16>(img.image.mip->depth, 1)) >> mipmap, 1);
            if(bucket.layers == 0)
            {
                texture.alloc(size_3d<u32>{
                    static_cast<u32>(img.image.mip->isize.x),
                    static_cast<u32>(img.image.mip->isize.y),
                    static_cast<u32>(std::max<i16>(img.image.mip->depth, 1))});
                bucket.layers = 1;
            }
            auto            mip_data = img.image.mip->data(magic, mipmap);
            std::vector<u8> linear;
            size_t const    pixels = static_cast<size_t>(size.x) * size.y * depth;
            u32 const       bpp    = pixels ? static_cast<u32>(mip_data.size_bytes() / pixels) : 0;
            if((static_cast<u16>(img.image.mip->flags) &
                static_cast<u16>(blam::bitm::flags_t::swizzled)) &&
               bpp != 0)
            {
                linear.resize(mip_data.size_bytes());
                if(!blam::swizzle::deswizzle_level(
                       semantic::Span<const u8>(mip_data.data(), mip_data.size_bytes()),
                       semantic::Span<u8>(linear.data(), linear.size()),
                       static_cast<u32>(img.image.mip->isize.x),
                       static_cast<u32>(img.image.mip->isize.y),
                       static_cast<u32>(std::max<i16>(img.image.mip->depth, 1)),
                       bpp,
                       mipmap))
                    linear.clear();
            }
            Veci3 const dst_size{size.x, size.y, static_cast<i32>(depth)};
            texture.upload(
                linear.empty()
                    ? semantic::Span<const u8>(mip_data.data(), mip_data.size_bytes())
                    : semantic::Span<const u8>(linear.data(), linear.size()),
                Veci3{0, 0, 0},
                dst_size,
                static_cast<i32>(dst_level));
        } else
#endif
        {
            gfx::compat::texture_2da_t& texture =
                bucket.template texture_as<gfx::compat::texture_2da_t>();

            semantic::Span<const u8> mip_data;
            if(img.image.pack)
            {
                auto const& level = img.image.pack->levels.at(mipmap);
                mip_data          = semantic::Span<const u8>(level.data(), level.size());
            } else
                mip_data = img.image.mip->data(magic, mipmap);

            std::vector<u8> owned;

            /* Xbox stores uncompressed textures Morton-swizzled; deswizzle into
             * a linear buffer before upload (compressed are never swizzled). */
            std::vector<u8> linear;
            if((static_cast<u16>(img.image.mip->flags) &
                static_cast<u16>(blam::bitm::flags_t::swizzled)) &&
               size.x > 0 && size.y > 0)
            {
                size_t pixels = static_cast<size_t>(size.x) * size.y;
                u32    bpp = static_cast<u32>(mip_data.size_bytes() / pixels);
                linear.resize(mip_data.size_bytes());
                if(bpp != 0 &&
                   blam::swizzle::deswizzle_bytes(
                       semantic::Span<const u8>(
                           mip_data.data(), mip_data.size_bytes()),
                       semantic::Span<u8>(linear.data(), linear.size()),
                       static_cast<u32>(size.x),
                       static_cast<u32>(size.y),
                       bpp))
                {
                    owned = std::move(linear);
                    mip_data =
                        semantic::Span<const u8>(owned.data(), owned.size());
                }
            }

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
            if(decode_bc && is_bc(img.image.mip->format) && decode_queue)
            {
                queue_decode(bucket, img, mip_data, Veci2{size.x, size.y}, pool_offset, dst_level);
                return true;
            }
            if(decode_bc && is_bc(img.image.mip->format))
            {
                owned = texture.transcode(
                    img.image.mip->to_fmt(), mip_data, size_3d<i32>{size.x, size.y, 1}, bgra_order);
                mip_data = semantic::Span<const u8>(owned.data(), owned.size());
            }
#endif

            std::vector<u8> expanded;
            if(img.image.mip->format == blam::bitm::format_t::P8)
            {
                expanded.resize(mip_data.size_bytes() * 4);
                if(blam::bitm::expand_p8(
                       semantic::Span<const u8>(
                           mip_data.data(), mip_data.size_bytes()),
                       semantic::Span<blam::bitm::vecb4>(
                           reinterpret_cast<blam::bitm::vecb4*>(
                               expanded.data()),
                           expanded.size() / 4)))
                {
                    owned = std::move(expanded);
                    mip_data =
                        semantic::Span<const u8>(owned.data(), owned.size());
                }
            }

            /* The gutter around the tile is filled with copies of its own
             * opposite edges, so a filter tap leaving the tile lands on the
             * texels a repeat wrap would have given it. */
            std::vector<u8> padded;
            auto            tile = gfx::pad_tile(
                padded,
                gl::tex::format_of(bucket.fmt),
                pool_offset,
                img.image.gutter,
                dst_level,
                Veci2{size.x, size.y},
                mip_data);

            if(tile.in_scratch)
                owned = std::move(padded);

            Veci3 const dst_offset{
                tile.offset[0],
                tile.offset[1],
                static_cast<i32>(img.image.layer)};
            Veci3 const dst_size{tile.size[0], tile.size[1], 1};

            if(owned.empty())
                texture.upload(
                    tile.data,
                    dst_offset,
                    dst_size,
                    static_cast<i32>(dst_level));
            else
                texture.upload(
                    std::move(owned),
                    dst_offset,
                    dst_size,
                    static_cast<i32>(dst_level));
        }
        return true;
    }

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
    /* Decodes a BC level on the worker, uploads it back on this thread. The
     * level is copied first: a map switch frees what it points into */
    void queue_decode(
        TextureBucket&           bucket,
        BitmapItem const&        img,
        semantic::Span<const u8> mip_data,
        Veci2                    size,
        Veci2                    pool_offset,
        u32                      dst_level)
    {
        rq::runtime_queue::QueueImmediate(
            decode_queue,
            {},
            [surface    = std::dynamic_pointer_cast<gfx::compat::texture_2da_t>(bucket.surface),
             out        = decoded,
             generation = bucket.generation,
             expected   = *bucket.generation,
             source     = img.image.mip->to_fmt(),
             fmt        = bucket.fmt,
             data       = std::vector<u8>(mip_data.begin(), mip_data.end()),
             size,
             pool_offset,
             gutter = img.image.gutter,
             layer  = img.image.layer,
             dst_level]() mutable {
                if(*generation != expected)
                    return;
                auto decoded = surface->transcode(
                    source, semantic::Span<const u8>(data.data(), data.size()),
                    size_3d<i32>{size.x, size.y, 1}, bgra_order);
                std::vector<u8> padded;
                auto            tile = gfx::pad_tile(
                    padded, gl::tex::format_of(fmt), pool_offset, gutter, dst_level, size,
                    semantic::Span<const u8>(decoded.data(), decoded.size()));
                decoded_upload_t upload{
                    .surface    = surface,
                    .generation = generation,
                    .expected   = expected,
                    .bits       = tile.in_scratch ? std::move(padded)
                                                  : std::vector<u8>(tile.data.begin(), tile.data.end()),
                    .offset     = Veci3{tile.offset[0], tile.offset[1], static_cast<i32>(layer)},
                    .extent     = Veci3{tile.size[0], tile.size[1], 1},
                    .level      = dst_level,
                };
                std::lock_guard _(out->lock);
                out->ready.push_back(std::move(upload));
            })
            .assume_value();
    }
#endif

    template<typename BucketType>
    void commit_bitmap(BitmapItem& img)
    {
        auto _ = allocator->debug().scope(img.tag ? img.tag->to_name().to_string(magic) : "adopted");

        auto& bucket =
            get_bucket<BucketType>(img.image.fmt, img.image.mip->type);
        /* A volume sizes itself as it uploads */
        if(img.image.mip->type != blam::bitm::type_t::tex_3d)
            ensure_layers<BucketType>(bucket, img.image.layer + 1);

        auto bmagic = img.image.mip->shared() ? bitm_magic : magic.ptr_only();

        /* `last` is the image's deepest level, not one past it */
        img.image.levels = 0;
        for(auto i : range<u16>(img.mipmaps.last - img.mipmaps.base + 1))
        {
            auto offset = img.image.pixel_offset;
            if(offset.x % 4 != 0 || offset.y % 4 != 0 ||
               !upload_mipmap<BucketType>(bucket, img, bmagic, i))
                break;
            img.image.levels++;
        }

        img.image.bias = -std::max<f32>(
            static_cast<f32>(bucket.surface->m_mipmaps) -
                static_cast<f32>(img.image.mip->mipmaps),
            0.f);

    }

    u32 bias_of(blam::bitm::image_t const& img) const;

    void calculate_storage();

    void reserve_storage();

    typename slot_map_t::iterator assign_slot(
        std::tuple<blam::tag_index<>, i16> const& key);

    /* Gives an item its slot, cut on first request; false without storage */
    bool place(BitmapItem& out, std::tuple<blam::tag_index<>, i16> const& key);

    /* Storage follows demand: a bucket starts empty and is reallocated the
     * first time a slot lands past its last layer. Immutable storage cannot
     * grow, so everything resident is uploaded again into the new array; the
     * headroom keeps that rare once the load burst is over. */
    template<typename T>
    void ensure_layers(TextureBucket& bucket, u32 needed)
    {
        if(needed <= bucket.layers)
            return;
        u32 const layers = std::max(
            needed, bucket.layers + std::max<u32>(4, bucket.layers / 4));
        auto& texture = bucket.template texture_as<T>();
        if(bucket.layers > 0)
            texture.dealloc();
        texture.alloc(
            size_3d<u32>{
                static_cast<u32>(bucket.max_size.x),
                static_cast<u32>(bucket.max_size.y),
                layers});
        allocator->debug().annotate(texture, bucket.debug_name.data());
        u32 const before = std::exchange(bucket.layers, layers);
        size_t    layer_bytes = 0;
        for(u32 mip = 0; mip < texture.m_mipmaps; mip++)
            layer_bytes += gl::tex::format_of(bucket.fmt).data_size(
                Veci2{
                    std::max(bucket.max_size.x >> mip, 1),
                    std::max(bucket.max_size.y >> mip, 1)});
        if(bucket.type == blam::bitm::type_t::tex_cube)
            layer_bytes *= 6;
        cDebug(
            "Texture bucket {}: {} -> {} layers of {}x{}, {:.1f} MB",
            bucket.debug_name,
            before,
            layers,
            bucket.max_size.x,
            bucket.max_size.y,
            static_cast<f32>(layer_bytes * layers) / (1024.f * 1024.f));
        if(before == 0)
            return;
        ++*bucket.generation;
        auto const hash = create_hash(bucket.fmt, bucket.type);
        for(auto const& [key, id] : this->m_cache_key)
        {
            auto it = this->find_id(id);
            if(it == this->m_cache.end())
                continue;
            BitmapItem& item = it->second;
            if(!item.valid() || item.image.bucket != hash)
                continue;
            commit_bitmap<T>(item);
        }
    }

    void begin_map()
    {
        calculate_storage();
        reserve_storage();
    }

    virtual BitmapItem predict_impl(
        blam::tagref_t const& bitmap, i16 idx) override;

    virtual void evict_impl() override
    {
        for(auto& bucket : tex_buckets)
        {
            ++*bucket.second.generation;
            bucket.second.sampler->dealloc();
            bucket.second.surface->dealloc();
        }

        tex_buckets.clear();
        m_reservations.clear();
        m_census.clear();
        m_slots.clear();
    }

    virtual std::tuple<blam::tag_index<>, i16> get_id(
        blam::tagref_t const& tag, i16 idx) override
    {
        return std::make_tuple(tag.tag_id, idx);
    }

    generation_idx_t resolve(blam::tagref_t const& array, i16 idx = 0)
    {
        return predict(array, idx);
    }

    std::vector<generation_idx_t> resolve_all(blam::tagref_t const& array)
    {
        auto it = index.find(array);
        if(it == index.end())
            return {};
        blam::tag_t const& tag     = *it;
        auto               img_opt = tag.image(magic, bitm_header);
        if(img_opt.has_error())
            return {};
        std::vector<generation_idx_t> out;
        blam::bitm::header_t const*   img = img_opt.value().first;
        for(auto i : range<u32>(img->images.count))
            out.push_back(predict(array, i));
        return out;
    }

    u32 type_mask(BitmapItem const& bitm)
    {
        using typing::pixels::pix_fmt;
        switch(bitm.image.fmt.pixfmt)
        {
        case pix_fmt::BCn: {
            switch(bitm.image.fmt.cmpflg)
            {
            case typing::pixels::comp_flags::BC1:
                return 0x01000000;
            case typing::pixels::comp_flags::BC2:
                return 0x02000000;
            case typing::pixels::comp_flags::BC3:
                return 0x03000000;
            default:
                break;
            }
            break;
        }
        case pix_fmt::ETC2:
            return bitm.image.fmt.pixflg == typing::pixels::pix_flags::RGBA
                       ? 0x0E000000
                       : 0x0D000000;
        case pix_fmt::RGB565:
            return 0x04000000;
        case pix_fmt::R8:
            /* Xbox luminance/alpha formats all upload as R8; the shader
             * needs the semantic to reconstruct rgb/alpha (A8=000A,
             * Y8=LLL1, AY8=LLLL). */
            switch(bitm.image.mip->format)
            {
            case blam::bitm::format_t::A8:
                return 0x09000000;
            case blam::bitm::format_t::Y8:
                return 0x0A000000;
            case blam::bitm::format_t::AY8:
                return 0x0B000000;
            default:
                return 0x05000000;
            }
        case pix_fmt::RG8:
            /* A8Y8 = luminance + alpha in r/g; volumes have their own sampler */
            if(bitm.image.mip->type == blam::bitm::type_t::tex_3d)
                return 0x0F000000;
            return bitm.image.mip->format == blam::bitm::format_t::A8Y8
                       ? 0x0C000000
                       : 0x06000000;
        case pix_fmt::RGBA4:
            return 0x07000000;
        case pix_fmt::RGBA8:
            return 0x08000000;
        default:
            break;
        }
        return 0x0;
    }

    /* The mean colour of a bitmap's smallest level, decoded to RGBA. BC blocks
     * count their two endpoints. For shaders that fade a map out where they
     * cannot sample its mipmaps. */
    Vecf4 average_color(BitmapItem const& bitm)
    {
        using blam::bitm::format_t;

        auto const* img = bitm.image.mip;
        if(!img)
            return Vecf4(1.f);
        /* Compressed levels under a 4x4 block hold no bytes */
        u16 mip = img->mipmaps > 0 ? img->mipmaps - 1 : 0;
        if(img->compressed())
            while(mip > 0 &&
                  ((img->isize.x >> mip) < 4 || (img->isize.y >> mip) < 4))
                mip--;
        auto       bmagic = img->shared() ? bitm_magic : magic.ptr_only();
        auto const data   = img->data(bmagic, mip);
        auto       u16_at = [&data](size_t i) {
            return static_cast<u32>(data[i]) |
                   (static_cast<u32>(data[i + 1]) << 8);
        };
        auto rgb565 = [](u32 c) {
            return Vecf3((c >> 11) & 31, (c >> 5) & 63, c & 31) /
                   Vecf3(31.f, 63.f, 31.f);
        };

        Vecf4  sum{0.f};
        size_t count = 0;
        switch(img->format)
        {
        case format_t::BC1:
        case format_t::BC2:
        case format_t::BC3: {
            size_t const block = img->format == format_t::BC1 ? 8 : 16;
            size_t const color = block - 8;
            for(size_t i = 0; i + block <= data.size(); i += block, count++)
            {
                Vecf3 const rgb = (rgb565(u16_at(i + color)) +
                                   rgb565(u16_at(i + color + 2))) *
                                  .5f;
                f32 alpha = 1.f;
                if(img->format == format_t::BC2)
                {
                    alpha = 0.f;
                    for(size_t j = 0; j < 8; j++)
                        alpha +=
                            ((data[i + j] & 0xF) + (data[i + j] >> 4)) / 30.f;
                    alpha /= 8.f;
                } else if(img->format == format_t::BC3)
                    alpha = (data[i] + data[i + 1]) / 510.f;
                sum += Vecf4(rgb, alpha);
            }
            break;
        }
        case format_t::R5G6B5:
            for(size_t i = 0; i + 2 <= data.size(); i += 2, count++)
                sum += Vecf4(rgb565(u16_at(i)), 1.f);
            break;
        case format_t::A1RGB5:
            for(size_t i = 0; i + 2 <= data.size(); i += 2, count++)
            {
                u32 const c = u16_at(i);
                sum +=
                    Vecf4(
                        (c >> 10) & 31, (c >> 5) & 31, c & 31, (c >> 15) * 31) /
                    31.f;
            }
            break;
        case format_t::ARGB4:
            for(size_t i = 0; i + 2 <= data.size(); i += 2, count++)
            {
                u32 const c = u16_at(i);
                sum +=
                    Vecf4((c >> 8) & 15, (c >> 4) & 15, c & 15, c >> 12) / 15.f;
            }
            break;
        case format_t::XRGB8:
        case format_t::ARGB8:
            /* Bytes are B, G, R, A */
            for(size_t i = 0; i + 4 <= data.size(); i += 4, count++)
                sum += Vecf4(
                    data[i + 2] / 255.f,
                    data[i + 1] / 255.f,
                    data[i] / 255.f,
                    img->format == format_t::XRGB8 ? 1.f : data[i + 3] / 255.f);
            break;
        case format_t::A8:
            for(size_t i = 0; i < data.size(); i++, count++)
                sum += Vecf4(1.f, 1.f, 1.f, data[i] / 255.f);
            break;
        case format_t::Y8:
        case format_t::AY8:
            for(size_t i = 0; i < data.size(); i++, count++)
            {
                f32 const l = data[i] / 255.f;
                sum += Vecf4(l, l, l, img->format == format_t::Y8 ? 1.f : l);
            }
            break;
        case format_t::A8Y8:
            for(size_t i = 0; i + 2 <= data.size(); i += 2, count++)
                sum += Vecf4(Vecf3(data[i] / 255.f), data[i + 1] / 255.f);
            break;
        default:
            break;
        }
        return count ? sum / static_cast<f32>(count) : Vecf4(.5f);
    }

    /*! A bitmap's top level as alpha alone, row-major, and its size; none
     *  for formats without a plain alpha byte */
    std::optional<std::pair<std::vector<u8>, Veci2>> alpha_plane(generation_idx_t bitm)
    {
        using blam::bitm::format_t;
        auto it = find(bitm);
        if(it == m_cache.end() || !it->second.image.mip)
            return std::nullopt;
        auto const* img = it->second.image.mip;
        u32         bpp = 0, at = 0;
        switch(img->format)
        {
        case format_t::A8:
        case format_t::AY8:
        case format_t::Y8: /* intensity alone, e.g. a flashlight's gel */
            bpp = 1;
            break;
        case format_t::A8Y8:
            bpp = 2, at = 1;
            break;
        case format_t::ARGB8: /* B, G, R, A */
            bpp = 4, at = 3;
            break;
        default:
            return std::nullopt;
        }
        Veci2 const  size{img->isize.x, img->isize.y};
        size_t const texels = static_cast<size_t>(size.x) * static_cast<size_t>(size.y);
        semantic::Span<const u8> data = img->data(img->shared() ? bitm_magic : magic.ptr_only(), 0);
        if(texels == 0 || data.size() < texels * bpp)
            return std::nullopt;
        std::vector<u8> linear;
        if(static_cast<u16>(img->flags) & static_cast<u16>(blam::bitm::flags_t::swizzled))
        {
            linear.resize(texels * bpp);
            if(!blam::swizzle::deswizzle_bytes(
                   semantic::Span<const u8>(data.data(), texels * bpp),
                   semantic::Span<u8>(linear.data(), linear.size()),
                   static_cast<u32>(size.x),
                   static_cast<u32>(size.y),
                   bpp))
                return std::nullopt;
            data = semantic::Span<const u8>(linear.data(), linear.size());
        }
        std::vector<u8> out(texels);
        for(size_t i = 0; i < texels; i++)
            out[i] = data[i * bpp + at];
        return std::make_pair(std::move(out), size);
    }

    u32 get_atlas_layer(generation_idx_t bitm)
    {
        if(!bitm.valid())
            return 0;
        auto bitmit = find(bitm);
        if(bitmit == m_cache.end())
            return 0;
        BitmapItem const& bitmap = bitmit->second;
        return type_mask(bitmap) | (bitmap.image.array_level << 16) |
               bitmap.image.layer;
    }

    std::shared_ptr<gfx::sampler_t> cube_sampler()
    {
        for(auto& [hash, bucket] : tex_buckets)
            if(bucket.type == blam::bitm::type_t::tex_cube)
                return bucket.sampler;
        return nullptr;
    }

    std::shared_ptr<gfx::texture_t> cube_texture(generation_idx_t bitm)
    {
        if(!bitm.valid())
            return nullptr;
        auto bitmit = find(bitm);
        if(bitmit == m_cache.end())
            return nullptr;
        BitmapItem const& bitmap = bitmit->second;
        if(bitmap.image.mip->type != blam::bitm::type_t::tex_cube)
            return nullptr;
        auto bucket = tex_buckets.find(
            create_hash(bitmap.image.fmt, bitmap.image.mip->type));
        if(bucket == tex_buckets.end())
            return nullptr;
        auto cube =
            std::dynamic_pointer_cast<gfx::compat::texture_cube_array_t>(
                bucket->second.surface);
        if(!cube)
            return nullptr;
        return cube->subtexture(bitmap.image.layer);
    }

    template<typename T>
    BitmapItem const* assign_atlas_data(T& out, generation_idx_t bitm)
    {
        if(!bitm.valid())
            return nullptr;
        auto bitmit = find(bitm);
        if(bitmit == m_cache.end())
            return nullptr;
        BitmapItem const& bitmap = bitmit->second;
        out.atlas_offset         = bitmap.image.offset;
        out.atlas_scale          = bitmap.image.scale;
        /* We encode the type of texture here. This lets the shader
         * pick out BC1, BC2, BC3 and etc. by itself.
         * Massive benefits to batching without doing bindless textures! */
        out.layer = type_mask(bitmap) | bitmap.image.layer;
        return &bitmap;
    }
};
