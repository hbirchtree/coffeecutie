#pragma once

#include "caching/caching_item.h"
#include "caching/data_cache.h"
#include "data.h"
#include "render/texture_pack.h"

#include <blam/common/swizzle.h>
#include <blam/volta/blam_stl.h>

using BitmapManifest = compo::SubsystemManifest<empty_list_t, empty_list_t, empty_list_t>;

using compo::time_point;
using libc_types::u8;

/*! caching/bitmap_cache.h without GL: finds and describes a map's images.
 *  Their texels stay in the map until gx::texture_store takes one to draw */
template<typename V>
struct BitmapCache
    : DataCache<BitmapItem, std::tuple<blam::tag_index<>, i16>, blam::tagref_t const&, i16>
    , compo::RestrictedSubsystem<BitmapCache<V>, BitmapManifest>
{
    using type  = BitmapCache<V>;
    using Proxy = compo::proxy_of<BitmapManifest>;

    BitmapCache(gfx::api* allocator, RenderingParameters const* params)
        : allocator(allocator)
        , params(params)
    {
    }

    inline void load_from(blam::map_container<V> const& map)
    {
        index                   = blam::tag_index_view(map);
        magic                   = map.magic;
        bitm_magic              = map.magic;
        bitm_magic.virtual_base = 0;
        this->evict_all();
    }

    inline void load_bitmaps_from(blam::map_ptr const&)
    {
    }

    void begin_map()
    {
    }

    BitmapItem predict_impl(blam::tagref_t const& bitmap, i16 idx) override
    {
        if(idx < 0 || !bitmap.valid() || bitmap.tag_class != blam::tag_class_t::bitm)
            return {};
        auto it = index.template resource<blam::bitm::header_t>(bitmap);
        if(!it.has_value())
            return {};
        auto [tag, header, curr_magic] = *it;
        auto images = header->images.data(curr_magic);
        if(images.has_error() || static_cast<size_t>(idx) >= images.value().size())
            return {};
        BitmapItem out;
        out.header       = header;
        out.tag          = tag;
        out.magic        = curr_magic;
        out.image.mip    = &images.value()[static_cast<size_t>(idx)];
        out.image.fmt    = out.image.mip->to_fmt();
        out.image.scale  = {1.f, 1.f};
        out.image.levels = static_cast<u32>(out.image.mip->mipmaps) + 1;
        out.mipmaps.last = out.image.mip->mipmaps;
        return out;
    }

    void evict_impl() override
    {
    }

    std::tuple<blam::tag_index<>, i16> get_id(blam::tagref_t const& tag, i16 idx) override
    {
        return std::make_tuple(tag.tag_id, idx);
    }

    generation_idx_t resolve(blam::tagref_t const& array, i16 idx = 0)
    {
        return this->predict(array, idx);
    }

    std::vector<generation_idx_t> resolve_all(blam::tagref_t const& array)
    {
        auto it = index.template resource<blam::bitm::header_t>(array);
        if(!it.has_value())
            return {};
        std::vector<generation_idx_t> out;
        for(u32 i = 0; i < std::get<1>(*it)->images.count; i++)
            out.push_back(this->predict(array, static_cast<i16>(i)));
        return out;
    }

    /* No texture packs here */
    generation_idx_t pack_image(blam::tagref_t const&, TexturePack::kind_t)
    {
        return {};
    }

    semantic::Span<u8 const> texels(BitmapItem const& item, u16 mip) const
    {
        auto const* img = item.image.mip;
        return img->data(img->shared() ? bitm_magic : magic.ptr_only(), mip);
    }

    template<typename T>
    BitmapItem const* assign_atlas_data(T& out, generation_idx_t bitm)
    {
        if(!bitm.valid())
            return nullptr;
        auto it = this->find(bitm);
        if(it == this->m_cache.end())
            return nullptr;
        out.atlas_offset = it->second.image.offset;
        out.atlas_scale  = it->second.image.scale;
        out.layer        = static_cast<u32>(bitm.i); /* For gx/menu.cpp to find it by */
        return &it->second;
    }

    blam::tag_index_view<V>    index;
    gfx::api*                  allocator;
    RenderingParameters const* params;

    blam::map_ptr           magic;
    blam::map_ptr           bitm_magic;
};
