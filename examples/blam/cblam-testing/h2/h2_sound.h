#pragma once

#include "h2_scene.h"

#include <blam/dimeter/map.h>
#include <blam/dimeter/sound.h>
#include <coffee/core/CDebug>

#include <string>
#include <vector>

/* Halo 2 audio: the loader fills H2SoundBank from the map, DimeterSoundSystem
 * plays it. Nothing here points back at the loader or the shell */
namespace h2 {

/* One permutation's samples: Xbox ADPCM blocks as OpenAL's IMA4 takes
 * them, or a whole WMA file for the "codec" encoding */
struct H2Sound
{
    std::string       name;
    std::vector<char> blocks;
    bool              wma{false};
    u32               rate{44100};
    u16               channels{1};
};

/* A looping sound's first track: the intro once, then the loop */
struct H2LoopingSound
{
    std::string name;
    H2Sound     in;
    H2Sound     loop;
    f32         gain{1.f};
};

struct H2SoundBank : compo::SubsystemBase
{
    using type = H2SoundBank;

    bool loaded{false};
    u32  generation{0};

    /* The map's background music, when it has one (mainmenu's wigl) */
    H2LoopingSound music;
};

/* The map's sound gestalt, which every snd!'s ranges and permutations index */
template<typename V>
inline dim::snd::gestalt const* gestalt_of(dim::map_container<V> const& map)
{
    for(auto const& tag : map.tags())
        if(tag.valid() && tag.matches(blam::tag_class_t::ugh))
            return tag.template data<dim::snd::gestalt>(map.magic());
    return nullptr;
}

/* Permutation 0 of a snd!, its chunks joined: Xbox ADPCM blocks, or
 * a WMA file for the "codec" encoding (whatever the compression byte
 * says) */
template<typename V>
inline bool sound_blocks(
    dim::map_container<V> const& map,
    dim::raw_pool const&         pool,
    dim::datum_index             id,
    dim::snd::gestalt const*     gestalt,
    H2Sound&                     sound_out)
{
    auto const* tag = map.tag_at(id);
    auto const* sound =
        tag && tag->matches(blam::tag_class_t::snd) ? tag->template data<dim::snd::sound>(map.magic())
                                    : nullptr;
    bool const wma = sound && sound->encoding == dim::snd::encoding_t::codec;
    if(!sound || !gestalt ||
       (!wma && sound->compression != dim::snd::compression_t::xbox_adpcm))
    {
        cDebug(
            "H2: sound {}: {} (compression {}, encoding {})",
            tag ? map.name_of(*tag) : std::string_view("<none>"),
            !sound ? "no sound body" : !gestalt ? "no gestalt" : "unsupported",
            sound ? static_cast<int>(sound->compression) : -1,
            sound ? static_cast<int>(sound->encoding) : -1);
        return false;
    }
    auto ranges = gestalt->pitch_ranges.data(map.magic());
    auto perms  = gestalt->permutations.data(map.magic());
    auto chunks = gestalt->chunks.data(map.magic());
    if(ranges.has_error() || perms.has_error() || chunks.has_error())
        return false;
    auto ri = from_le(sound->pitch_range_index);
    if(ri < 0 || static_cast<size_t>(ri) >= ranges.value().size())
        return false;
    auto const& range = ranges.value()[ri];
    auto        pi    = from_le(range.first_permutation);
    if(pi < 0 || static_cast<size_t>(pi) >= perms.value().size() ||
       from_le(range.permutation_count) < 1)
        return false;
    auto const& perm   = perms.value()[pi];
    auto&       blocks = sound_out.blocks;
    blocks.clear();
    blocks.reserve(perm.sample_size());
    i16 first = from_le(perm.first_chunk), count = from_le(perm.chunk_count);
    for(i16 c = first; c < first + count; c++)
    {
        if(c < 0 || static_cast<size_t>(c) >= chunks.value().size())
            return false;
        auto const& chunk = chunks.value()[c];
        auto        raw   = pool.resolve(chunk.offset, chunk.size());
        if(!raw)
            return false;
        blocks.insert(
            blocks.end(),
            reinterpret_cast<char const*>(raw->data()),
            reinterpret_cast<char const*>(raw->data()) + raw->size());
    }
    sound_out.name     = std::string(map.name_of(*tag));
    sound_out.wma      = wma;
    sound_out.channels = sound->encoding == dim::snd::encoding_t::stereo ? 2 : 1;
    sound_out.rate     = dim::snd::to_hertz(sound->sample_rate);
    cDebug(
        "H2: sound {}: {} Hz {}ch, {} bytes{}",
        sound_out.name,
        sound_out.rate,
        sound_out.channels,
        blocks.size(),
        wma ? " (wma)" : "");
    return !blocks.empty();
}

/* Hands `sound` to the SoundCache as a one-shot under `key`; false if it
 * does not play */
bool register_sound(compo::EntityContainer& e, H2Sound const& sound, u64 key);

/* `api` is the audio system BlamGraphics already brought up, null without
 * sound */
void alloc_h2_sound(compo::EntityContainer& e, void* api);

} // namespace h2
