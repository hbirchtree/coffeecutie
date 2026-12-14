#include <coffee/graphics/apis/gleam/rhi_program_cache.h>

#include <coffee/core/debug/formatting.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace gleam {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view stamp_name = "gl_version";
/* Bumped when the file layout or the source rewriting changes */
constexpr std::string_view layout_version = "3 ";

fs::path entry_path(std::string const& dir, libc_types::u64 key)
{
    return fs::path(dir) / fmt::format("{:016x}.bin", key);
}

std::string read_all(fs::path const& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

} // namespace

program_cache_t::program_cache_t(
    std::string dir, std::string_view gl_version, libc_types::u64 max_bytes)
    : m_dir(std::move(dir))
    , m_max_bytes(max_bytes)
{
    std::error_code ec;
    auto const      stamp = fs::path(m_dir) / stamp_name;
    auto const      expected = std::string(layout_version) + std::string(gl_version);
    if(fs::exists(stamp, ec) && read_all(stamp) == expected)
        return;
    /* Binaries from another driver or context version are never reused */
    fs::remove_all(m_dir, ec);
    fs::create_directories(m_dir, ec);
    std::ofstream(stamp, std::ios::binary | std::ios::trunc)
        .write(expected.data(), expected.size());
    if(ec)
        Coffee::cWarning("Program cache unavailable at {}: {}", m_dir, ec.message());
}

std::optional<program_cache_t::binary_t> program_cache_t::load(
    libc_types::u64 key)
{
    auto const file = entry_path(m_dir, key);
    auto       raw  = read_all(file);
    size_t     at   = 0;
    auto       read_u32 = [&raw, &at](libc_types::u32& out) {
        if(raw.size() - at < sizeof(out))
            return false;
        std::copy_n(raw.data() + at, sizeof(out), reinterpret_cast<char*>(&out));
        at += sizeof(out);
        return true;
    };
    /* format, attribute count, then index + name length + name each */
    binary_t        out;
    libc_types::u32 count{0};
    if(!read_u32(out.format) || !read_u32(count))
        return std::nullopt;
    for(libc_types::u32 i = 0; i < count; i++)
    {
        libc_types::u32 index{0}, length{0};
        if(!read_u32(index) || !read_u32(length) || raw.size() - at < length)
            return std::nullopt;
        out.attributes.emplace_back(raw.substr(at, length), index);
        at += length;
    }
    if(at == raw.size())
        return std::nullopt;
    out.data.assign(raw.begin() + at, raw.end());
    /* Marks it recently used for trimming */
    std::error_code ec;
    fs::last_write_time(file, fs::file_time_type::clock::now(), ec);
    return out;
}

void program_cache_t::store(
    libc_types::u64                                         key,
    libc_types::u32                                         format,
    std::span<const char>                                   data,
    std::span<const std::pair<std::string_view, libc_types::u32>> attributes)
{
    {
        std::ofstream out(entry_path(m_dir, key), std::ios::binary | std::ios::trunc);
        auto write_u32 = [&out](libc_types::u32 value) {
            out.write(reinterpret_cast<char const*>(&value), sizeof(value));
        };
        write_u32(format);
        write_u32(static_cast<libc_types::u32>(attributes.size()));
        for(auto const& [name, index] : attributes)
        {
            write_u32(index);
            write_u32(static_cast<libc_types::u32>(name.size()));
            out.write(name.data(), name.size());
        }
        out.write(data.data(), data.size());
        if(!out)
            return;
    }

    struct entry_t
    {
        fs::path            path;
        fs::file_time_type  used;
        libc_types::u64     size;
    };
    std::vector<entry_t> entries;
    libc_types::u64      total{0};
    std::error_code      ec;
    for(auto const& it : fs::directory_iterator(m_dir, ec))
    {
        if(it.path().extension() != ".bin")
            continue;
        auto size = it.file_size(ec);
        entries.push_back({it.path(), it.last_write_time(ec), size});
        total += size;
    }
    if(total <= m_max_bytes)
        return;
    std::sort(entries.begin(), entries.end(), [](auto const& a, auto const& b) {
        return a.used < b.used;
    });
    for(auto const& entry : entries)
    {
        if(total <= m_max_bytes)
            break;
        fs::remove(entry.path, ec);
        total -= entry.size;
    }
}

void program_cache_t::drop(libc_types::u64 key)
{
    std::error_code ec;
    fs::remove(entry_path(m_dir, key), ec);
}

} // namespace gleam
