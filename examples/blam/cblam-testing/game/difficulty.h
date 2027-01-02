#pragma once

#include "loading/blam_files.h"
#include "selected_version.h"

#include <blam/volta/blam_globals.h>

#include <atomic>

/* The globals tag; where it was last found is tried first, as this is asked
 * for every frame */
inline blam::tag_t const* globals_tag(BlamFiles<halo_version> const& files)
{
    static std::atomic<libc_types::u32> found{0};
    blam::tag_index_view<halo_version>  index(files.container);
    auto const                          tags = index.span();
    auto const                          at   = found.load(std::memory_order_relaxed);
    if(at < tags.size() && tags[at].matches(blam::tag_class_t::matg) &&
       tags[at].to_name().to_string(files.container.magic) == "globals\\globals")
        return &tags[at];
    auto const it = index.find("globals\\globals", blam::tag_class_t::matg);
    if(it == index.end())
        return nullptr;
    found.store(static_cast<libc_types::u32>(&*it - tags.data()), std::memory_order_relaxed);
    return &*it;
}

/* The globals' difficulty block, null without one */
inline blam::globals::difficulty const* difficulty_block(BlamFiles<halo_version> const& files)
{
    auto const* tag = globals_tag(files);
    if(!tag)
        return nullptr;
    auto globals = tag->template data<blam::globals::globals>(files.container.magic);
    if(!globals.has_value())
        return nullptr;
    auto levels = globals.value()->difficulty_levels.data(files.container.magic);
    return levels.has_value() && !levels.value().empty() ? &levels.value()[0] : nullptr;
}

/* The globals' falling damage block, null without one */
inline blam::globals::falling_damage const* falling_block(BlamFiles<halo_version> const& files)
{
    auto const* tag = globals_tag(files);
    if(!tag)
        return nullptr;
    auto globals = tag->template data<blam::globals::globals>(files.container.magic);
    if(!globals.has_value())
        return nullptr;
    auto falling = globals.value()->falling.data(files.container.magic);
    return falling.has_value() && !falling.value().empty() ? &falling.value()[0] : nullptr;
}

/* A row's scale at a level (easy 0 to legendary 3), 1 without a block */
inline libc_types::f32 difficulty_scale(
    blam::globals::difficulty const* block,
    libc_types::f32 const (blam::globals::difficulty::*row)[4],
    libc_types::u16 level)
{
    return block ? (block->*row)[std::min<libc_types::u16>(level, 3)] : 1.f;
}
