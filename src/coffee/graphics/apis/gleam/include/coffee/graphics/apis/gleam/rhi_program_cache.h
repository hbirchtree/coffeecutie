#pragma once

#include <peripherals/libc/types.h>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gleam {

/* Linked program binaries on disk, one file per source hash. The directory is
 * emptied when GL_VERSION changes, and least recently used files go first once
 * it grows past max_bytes */
struct program_cache_t
{
    struct binary_t
    {
        libc_types::u32   format;
        std::vector<char> data;
        /* Attribute locations the program was linked with */
        std::vector<std::pair<std::string, libc_types::u32>> attributes;
    };

    program_cache_t(
        std::string dir, std::string_view gl_version, libc_types::u64 max_bytes);

    std::optional<binary_t> load(libc_types::u64 key);
    void store(
        libc_types::u64                                         key,
        libc_types::u32                                         format,
        std::span<const char>                                   data,
        std::span<const std::pair<std::string_view, libc_types::u32>> attributes);
    void drop(libc_types::u64 key);

  private:
    std::string     m_dir;
    libc_types::u64 m_max_bytes;
};

} // namespace gleam
