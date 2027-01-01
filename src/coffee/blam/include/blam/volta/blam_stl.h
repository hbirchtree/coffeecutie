#pragma once

#include "../common/tag_index.h"
#include "../common/tag_map.h"
#include "blam_atlas.h"
#include "blam_scenario.h"
#include "blam_sound.h"
#include "blam_structures.h"
#include "blam_tag_index.h"

#include <algorithm>
#include <coffee/core/task_queue/task.h>
#if __has_include(<corez/zlib.h>)
#include <corez/zlib.h>
#define BLAM_HAS_COMPRESSION 1
#endif
#include <functional>
#include <iterator>
#include <peripherals/semantic/chunk.h>

namespace blam {
namespace sound {
struct sound;
}

template<typename Ver>
struct map_container
{
    using result_type = result<map_container, map_load_error>;
    using tag_type    = tag_t;
    using handle_type = tag_index<>;

    /*! Custom Edition "protection" scrambles the index classes */
    static constexpr bool checks_class = !std::is_same_v<Ver, custom_version_t>;

    static void null_progress(std::string_view /*label*/, i16 /*progress*/)
    {
    }

    STATICINLINE auto from_bytes_async(
        rq::runtime_queue*                           queue,
        semantic::BytesConst const&                  map,
        Ver                                          ver,
        std::function<void(std::string_view, i16)>&& progress_cb =
            null_progress)
    {
        auto task = rq::dependent_task<void, result_type>::CreateSource(
            [map = map.view, ver, progress = std::move(progress_cb)]() mutable {
                return from_bytes(
                    semantic::BytesConst::ofContainer(map),
                    ver,
                    std::move(progress));
            });
        auto fut = task->output.get_future();
        auto res = rq::runtime_queue::Queue(queue, std::move(task));
        if(res.has_error())
        {
            decltype(task->output) error;
            error.set_value(
                stl_types::failure(map_load_error::failed_async_launch));
            return error.get_future();
        }
        return fut;
    }

    STATICINLINE result_type from_bytes(
        semantic::BytesConst const&                  map,
        Ver                                          ver,
        std::function<void(std::string_view, i16)>&& progress = null_progress)
    {
        if constexpr(std::is_same_v<Ver, trial_version_t>)
            return from_bytes_trial(map, std::move(progress));
        else
        {
            if(map.size < sizeof(file_header_t))
                return stl_types::failure(map_load_error::map_file_too_small);

            progress("Reading map header", 0);

            auto header_res = file_header_t::from_data(map, ver);
            if(header_res.has_error())
                return stl_types::failure(header_res.error());
            file_header_t const* header = header_res.value();
            if(!header)
                return stl_types::failure(map_load_error::not_a_map);

            if(from_le(header->decomp_len) == map.size || !std::is_same_v<Ver, xbox_version_t>)
            {
                progress("Reading tag index", 100);
                auto const* tags_index = &tag_index_t<Ver>::from_header(header);
                progress("Complete!", -1);
                return map_container{
                    .map   = header,
                    .tags  = tags_index,
                    .magic = tags_index->get_magic(header, map.size),
                    .store = map,
                };
            }

#if defined(BLAM_HAS_COMPRESSION)
            progress("Preparing map decompression", 10);
            semantic::mem_chunk<char> decompressed;
            using namespace libc_types::size_literals;
            using zlib = ::zlib::codec;

            auto compressed_segment = *map.at(
                sizeof(file_header_t),
                (map.size - sizeof(file_header_t) - header->trailing_space));

            progress("Copying file header to memory", 15);
            /* Time to decompress! */
            decompressed =
                semantic::mem_chunk<char>::withSize(sizeof(file_header_t));
            header->copy_to(decompressed.as<file_header_t>()[0]);
            auto map_data = std::move(decompressed.allocation);
            map_data.reserve(header->decomp_len);

            progress("Decompressing map data", 25);
            auto err = zlib::decompress(
                compressed_segment.view,
                map_data,
                zlib::options_t{.chunk_size = 10_MB});
            if(err)
                return stl_types::failure(map_load_error::decompression_error);
            decompressed = semantic::mem_chunk<char>::ofContainer(map_data);
            auto rehdr   = file_header_t::from_data(decompressed, ver);
            if(rehdr.has_error())
                return stl_types::failure(rehdr.error());
            header = rehdr.value();

            if(!header)
                return stl_types::failure(map_load_error::not_a_map);

            progress("Reading tag index", 50);
            auto const* tags_index = &tag_index_t<Ver>::from_header(header);

            return map_container{
                .map          = header,
                .tags         = tags_index,
                .magic        = tags_index->get_magic(header, map.size),
                .store        = decompressed,
                .decompressed = std::move(map_data),
            };
#else
            return stl_types::failure(map_load_error::decompression_error);
#endif
        } // else (non-trial)
    }

    STATICINLINE result_type from_bytes_trial(
        semantic::BytesConst const&                  map,
        std::function<void(std::string_view, i16)>&& progress)
    {
        if(map.size < sizeof(file_header_trial_t))
            return stl_types::failure(map_load_error::map_file_too_small);

        progress("Reading map header", 0);
        auto const* trial =
            reinterpret_cast<file_header_trial_t const*>(map.data);
        if(!trial->valid())
            return stl_types::failure(map_load_error::incompatible_map_version_expected_trial);

        file_header_t normalized = trial->to_retail();

        progress("Assembling Trial map", 25);
        auto header_chunk =
            semantic::mem_chunk<char>::withSize(sizeof(file_header_t));
        normalized.copy_to(header_chunk.as<file_header_t>()[0]);
        auto map_data = std::move(header_chunk.allocation);
        map_data.reserve(map.size);

        auto tail = *map.at(
            sizeof(file_header_trial_t),
            map.size - sizeof(file_header_trial_t));
        auto const* tail_begin =
            reinterpret_cast<char const*>(tail.view.data());
        map_data.insert(
            map_data.end(), tail_begin, tail_begin + tail.view.size());

        auto store = semantic::mem_chunk<char>::ofContainer(map_data);
        file_header_t const* header = &store.as<file_header_t>()[0];

        progress("Reading tag index", 50);
        auto const* tags_index = &tag_index_t<Ver>::from_header(header);
        progress("Complete!", -1);
        return map_container{
            .map          = header,
            .tags         = tags_index,
            .magic        = tags_index->get_magic(header, map.size),
            .store        = store,
            .decompressed = std::move(map_data),
        };
    }

    file_header_t const*    map{nullptr};
    tag_index_t<Ver> const* tags{nullptr};
    map_ptr                 magic;

    semantic::mem_chunk<const char> store;
    std::vector<char>               decompressed{};
    /*! The tag index with the classes "protection" stripped put back; in
     *  place of the map's own when set */
    std::shared_ptr<std::vector<tag_t> const> repaired{};

    inline semantic::Span<tag_t const> tag_span() const
    {
        if(repaired)
            return semantic::Span<tag_t const>(repaired->data(), repaired->size());
        if(!tags)
            return {};
        return semantic::Span<tag_t const>(tags->tags(map), from_le(tags->tag_count));
    }

    inline std::string_view name() const
    {
        return map->full_mapname();
    }

    inline std::string_view internal_name() const
    {
        return map->name;
    }

    template<typename T>
    inline std::string_view get_name(T const* ref) const
    {
        return ref->to_name().to_string(magic);
    }

    inline std::optional<scn::scenario<Ver> const*> scenario() const
    {
        return tags->scenario(map, magic);
    }

    inline auto map_type() const
    {
        return map->map_type;
    }
};

template<typename Ver>
class tag_index_view
{
    tag_index_t<Ver> const*                   m_idx;
    file_header_t const*                      m_file;
    map_ptr                                   m_ptr;
    std::map<atlas_type_t, atlas_view>        m_atlases;
    std::shared_ptr<std::vector<tag_t> const> m_repaired;

  public:
    using span_type = semantic::Span<const tag_t>;
    using iterator  = span_type::iterator;

    tag_index_view()
        : m_idx(nullptr)
        , m_file(nullptr)
    {
    }

    tag_index_view(map_container<Ver> const& map)
        : m_idx(map.tags)
        , m_file(map.map)
        , m_ptr(map.magic)
        , m_repaired(map.repaired)
    {
    }

    file_header_t const* file() const
    {
        return m_file;
    }

    tag_t const* tags() const
    {
        return m_idx;
    }

    span_type span() const
    {
        if(!m_idx)
            return span_type();
        if(m_repaired)
            return span_type(m_repaired->data(), m_repaired->size());
        return span_type(m_idx->tags(m_file), m_idx->tag_count);
    }

    void add_atlas(atlas_type_t type, map_ptr const& data)
    {
        auto view = atlas_view::from_data(data.data());
        /* MCC finds every sound permutation's samples by name */
        if constexpr(std::is_same_v<Ver, mcc_version_t>)
            if(type == atlas_type_t::sounds)
                view.index_names();
        m_atlases.insert(std::make_pair(type, std::move(view)));
    }

    /* A tag indexed into loc.map (Custom Edition fonts, strings and HUD
     * messages): its struct and the magic its pointers, relative to the
     * blob, resolve with */
    template<typename T>
    std::optional<std::pair<T const*, map_ptr>> localized(tag_t const& tag) const
    {
        if(tag.storage != tag_storage_t::external || !tag.matches(T::tag_class))
            return std::nullopt;
        auto atlas = m_atlases.find(atlas_type_t::localization);
        if(atlas == m_atlases.end())
            return std::nullopt;
        auto loc = atlas->second.header->by_name(tag.to_name().to_string(m_ptr));
        if(!loc)
            return std::nullopt;
        auto const file = atlas->second.magic.data();
        u32 const  at = from_le((*loc)->offset), size = from_le((*loc)->size);
        if(size < sizeof(T) || at > file.size() || size > file.size() - at)
            return std::nullopt;
        auto const blob = file.subspan(at, size);
        return std::make_pair(reinterpret_cast<T const*>(blob.data()), map_ptr(blob));
    }

    iterator begin() const
    {
        return span().begin();
    }

    iterator end() const
    {
        return span().end();
    }

    template<tag_class_t... Class>
    /*! The tag a reference names, end() when it names none */
    iterator find(tagref_typed_t<Class...> const& tag) const
    {
        /* TODO: Add tag validation */

        auto tag_unwrapped = *C_RCAST<tagref_t const*>(&tag);
        return find(tag_unwrapped);
    }

    /*! The tag a reference names, end() when it names none. Its runtime
     *  word is left set in MCC maps, so only the handle counts */
    iterator find(tagref_t const& tag) const
    {
        return find(tag.tag_id);
    }

    /*! The tag a handle names, end() for a null, unknown or stale one */
    template<tag_class_t... Class>
    iterator find(tag_index<Class...> id) const
    {
        auto        table = span();
        auto const* tag   = lookup_tag(
            table, id, [](tag_t const& t) { return t.tag_id.salt(); });
        return tag ? begin() + (tag - table.data()) : end();
    }

    /*! A raw little-endian handle, as stored in the map */
    iterator find(u32 tag_id) const
    {
        return find(tag_index<>{tag_id});
    }

    /*! Sequential search of tags based on tag name */
    iterator find(std::string_view name) const
    {
        for(iterator it = begin(); it != end(); ++it)
        {
            auto it_name = (*it).to_name().to_string(m_ptr);
            if(it_name == name)
                return it;
        }

        return end();
    }

    /*! The first tag of a class with exactly this name */
    iterator find(std::string_view name, tag_class_t cls) const
    {
        for(iterator it = begin(); it != end(); ++it)
            if((*it).matches(cls) && (*it).to_name().to_string(m_ptr) == name)
                return it;
        return end();
    }

    template<typename T, typename Key>
    std::optional<T const*> data(Key const& key) const
    {
        auto it = find(key);
        if(it == end())
            return std::nullopt;
        tag_t const& tag = (*it);
        auto         out = tag.template data<T>(m_ptr);
        if(!out.has_value())
            return std::nullopt;
        return out.value();
    }

    template<typename Key>
    std::optional<tag_t const*> tag_of(Key const& key) const
    {
        auto it = find(key);
        if(it == end())
            return std::nullopt;
        return &(*it);
    }

    std::string_view name_of(tagref_t const& tag) const
    {
        return tag.to_name().to_string(m_ptr);
    }

    std::string_view name_of(tag_t const& tag) const
    {
        return tag.to_name().to_string(m_ptr);
    }

    template<typename T, typename Key>
    requires(
        !std::is_same_v<T, bitm::header_t> && !std::is_same_v<T, sound::sound>)
    std::optional<std::tuple<tag_t const*, T const*, map_ptr>> resource(
        Key const& key) const
    {
        auto it = find(key);
        if(it == end())
            return std::nullopt;
        tag_t const& tag = (*it);
        auto         d   = data<T>(key);
        if(d.has_value())
            return std::make_tuple(&tag, d.value(), m_ptr);
        return std::nullopt;
    }

    template<typename T, typename Key>
    requires std::is_same_v<T, bitm::header_t>
    std::optional<std::tuple<tag_t const*, T const*, map_ptr>> resource(
        Key const& key) const
    {
        auto it = find(key);
        if(it == end())
            return std::nullopt;
        tag_t const& tag = (*it);
        if(tag.storage == tag_storage_t::internal)
            return std::make_tuple(&tag, tag.data<T>(m_ptr).value(), m_ptr);
        auto atlas = m_atlases.find(atlas_type_t::bitmaps);
        if(atlas == m_atlases.end())
            return std::nullopt;
        if(auto img = tag.image(m_ptr, atlas->second); img.has_value())
        {
            auto const& [ptr, heap] = img.value();
            return std::make_tuple(&tag, ptr, heap);
        }
        return std::nullopt;
    }

    template<typename T, typename Key>
    requires std::is_same_v<T, sound::sound>
    std::optional<std::tuple<tag_t const*, T const*, map_ptr>> resource(
        Key const& key) const
    {
        auto it = find(key);
        if(it == end())
            return std::nullopt;
        tag_t const& tag = (*it);
        bool const borrowed = borrows_sound(tag);
        /* The rest of MCC's sounds play from a retail sounds.map's samples,
         * found by name; without one there is nothing to play */
        if(std::is_same_v<Ver, mcc_version_t> && !borrowed)
        {
            if(!sample_entry(tag, 0, 0))
                return std::nullopt;
            return std::make_tuple(&tag, tag.data<T>(m_ptr).value(), m_ptr);
        }
        if(tag.storage == tag_storage_t::internal && !borrowed)
            return std::make_tuple(&tag, tag.data<T>(m_ptr).value(), m_ptr);
        auto atlas_ = m_atlases.find(atlas_type_t::sounds);
        if(atlas_ == m_atlases.end())
            return std::nullopt;
        auto const& atlas = atlas_->second;
        if(auto loc = atlas.header->by_name(tag.to_name().to_string(m_ptr)))
        {
            return std::make_tuple(
                &tag,
                &(*loc)
                     ->template to_reference<T>()
                     .data(atlas.magic)
                     .value()[0],
                atlas.magic);
        }
        /* Its samples are in an MCC sounds.map nobody has */
        return std::nullopt;
    }

    /* MCC keeps its sounds in the map but no sounds.map of their samples (it
     * plays FMOD banks); a sound that a Custom Edition sounds.map beside it
     * also has comes whole from there, laid out as CE has it */
    bool borrows_sound(tag_t const& tag) const
    {
        if constexpr(!std::is_same_v<Ver, mcc_version_t>)
            return false;
        auto atlas = m_atlases.find(atlas_type_t::sounds);
        return atlas != m_atlases.end() && atlas->second.find(tag.to_name().to_string(m_ptr));
    }

    /* A retail sounds.map keeps each permutation's samples under
     * "<tag>__<pitch range>__<permutation>" */
    std::optional<locator_block const*> sample_entry(tag_t const& tag, u32 range, u32 permutation) const
    {
        auto atlas = m_atlases.find(atlas_type_t::sounds);
        if(atlas == m_atlases.end())
            return std::nullopt;
        std::string name(tag.to_name().to_string(m_ptr));
        name += "__" + std::to_string(range) + "__" + std::to_string(permutation);
        return atlas->second.find(name);
    }

    /*! A permutation's samples: MCC's from a retail sounds.map by name,
     *  since its own offsets are for a file it never shipped */
    std::optional<gsl::span<char const>> sound_samples(
        tag_t const& tag, u32 range, u32 permutation, sound::pitch_permutation_t const& perm) const
    {
        if constexpr(std::is_same_v<Ver, mcc_version_t>)
            if(!borrows_sound(tag))
            {
                auto entry = sample_entry(tag, range, permutation);
                if(!entry || from_le((*entry)->size) != perm.sample_size)
                    return std::nullopt;
                auto ref   = perm.sample_data();
                ref.offset = (*entry)->offset;
                if(auto val = ref.data(m_atlases.find(atlas_type_t::sounds)->second.magic); val.has_value())
                    return val.value();
                return std::nullopt;
            }
        /* An offset into either file can fit in both */
        if constexpr(std::is_same_v<Ver, custom_version_t>)
        {
            auto atlas = m_atlases.find(atlas_type_t::sounds);
            auto from  = m_ptr.ptr_only();
            if(enum_helpers::feval(perm.sample_flags & sound::sample_flags_t::external))
            {
                if(atlas == m_atlases.end())
                    return std::nullopt;
                from = atlas->second.magic;
            }
            if(auto val = perm.sample_data().data(from); val.has_value())
                return val.value();
            return std::nullopt;
        }
        return deref(tag, perm.sample_data());
    }

    template<typename T>
    std::optional<gsl::span<T const>> deref(reference<T> const& ref) const
    {
        if(auto val = ref.data(m_ptr); !val.has_value())
            return std::nullopt;
        else
            return val.value();
    }

    template<typename T, typename V>
    std::optional<gsl::span<T const>> deref(
        tag_t const& tag, reference<T, V, atlas_type_t::sounds> ref) const
    {
        // If we receive a pointer like this, we don't know if it's within the
        // map or not, so try both approaches?
        constexpr bool relative_type =
            std::is_same_v<T, sound::pitch_permutation_t> || std::is_same_v<T, sound::pitch_range_t>;
        bool const borrowed = borrows_sound(tag);
        // Custom Edition keeps external sounds in sounds.map as the sound
        // struct followed by its pitch ranges. The pitch range pointer is
        // stale; permutation offsets are relative to the end of the struct.
        if(relative_type &&
           ((std::is_same_v<Ver, custom_version_t> && tag.storage == tag_storage_t::external) || borrowed))
        {
            auto atlas_ = m_atlases.find(atlas_type_t::sounds);
            if(atlas_ == m_atlases.end())
                return std::nullopt;
            auto const& atlas = atlas_->second;
            auto loc = atlas.header->by_name(tag.to_name().to_string(m_ptr));
            if(!loc)
                return std::nullopt;
            u32 base = from_le((*loc)->offset) + sizeof(sound::sound);
            if constexpr(std::is_same_v<T, sound::pitch_permutation_t>)
                base += from_le(ref.offset);
            ref.offset = to_le(base);
            if(auto val = ref.data(atlas.magic); val.has_value())
                return val.value();
            return std::nullopt;
        }
        if(borrowed)
        {
            if(auto val = ref.data(m_atlases.find(atlas_type_t::sounds)->second.magic); val.has_value())
                return val.value();
            return std::nullopt;
        }
        if(auto int_val = ref.data(m_ptr); int_val.has_value())
            return int_val.value();
        // Other times, we're getting sample data from the atlas
        if(!std::is_same_v<Ver, custom_version_t> ||
           tag.storage == tag_storage_t::external)
        {
            auto atlas_ = m_atlases.find(atlas_type_t::sounds);
            if(atlas_ == m_atlases.end())
                return std::nullopt;
            auto const& atlas = *atlas_;
            if(auto ext_val = ref.data(atlas.second.magic); ext_val.has_value())
                return ext_val.value();
        } else if(auto int_val = ref.data(m_ptr.ptr_only());
                  int_val.has_value())
        {
            // And for custom maps there might be sample data embedded in the
            // map file
            return int_val.value();
        }
        return std::nullopt;
    }

    inline std::optional<scn::scenario<Ver> const*> scenario() const
    {
        return m_idx->scenario(m_file, m_ptr);
    }

    inline map_ptr magic() const
    {
        return m_ptr;
    }
};

template<typename Ver>
inline Span<tag_t const> tags_of(map_container<Ver> const& map)
{
    return map.tag_span();
}

template<typename Ver>
inline tag_t const* tag_at(map_container<Ver> const& map, tag_index<> id)
{
    return lookup_tag(
        tags_of(map), id, [](tag_t const& t) { return t.tag_id.salt(); });
}

template<typename Ver>
inline tag_index<> handle_of(map_container<Ver> const&, tag_t const& tag)
{
    return {tag.tag_id};
}

template<typename Ver>
inline std::string_view name_of(map_container<Ver> const& map, tag_t const& tag)
{
    return tag.to_name().to_string(map.magic);
}

template<typename Ver>
inline tag_class_t class_of(map_container<Ver> const&, tag_t const& tag)
{
    return static_cast<tag_class_t>(from_le(static_cast<u32>(tag.tag_class())));
}

template<typename T, typename Ver>
inline T const* data_of(map_container<Ver> const& map, tag_t const& tag)
{
    return tag.template data<T>(map.magic).value_or(nullptr);
}

static_assert(tag_map<map_container<pc_version_t>>);
static_assert(tag_map<map_container<xbox_version_t>>);

} // namespace blam
