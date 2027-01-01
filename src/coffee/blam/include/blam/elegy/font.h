#pragma once

#include "../common/endian.h"
#include "../common/glyph_code.h"

#include <array>
#include <cstring>
#include <optional>

/* Halo 3's fonts, all in the disc's fonts/font_package.bin: a header with
 * the fonts' own, then 32 KiB pages of glyphs. Little-endian, unlike the maps */
namespace blam::elegy::font {

constexpr u32 page_size = 0x8000;

struct header_t
{
    u32                   version; /*!< 0xF0000005 */
    std::array<char, 32>  name;
    i16                   ascending_height;
    i16                   descending_height;
    i16                   leading;
    i16                   unknown_0;
    /* Kerning follows */
};

static_assert(sizeof(header_t) == 0x2C);

struct package_entry_t
{
    u32 header_offset;
    u32 header_size;
    u16 first_page;
    u16 page_count;
};

struct package_header_t
{
    u32                             version; /*!< 0xC0000003 */
    u32                             font_count;
    std::array<package_entry_t, 16> fonts;
    std::array<u32, 16>             slots; /*!< A font for each use */
};

static_assert(offsetof(package_header_t, slots) == 0xC8);

struct page_header_t
{
    u16 entries_offset;
    u16 entry_count;
    u16 data_offset;
    u16 data_size;
};

struct page_entry_t
{
    u16 codepoint;
    u16 font;
    u32 offset; /*!< Into the page */
};

struct glyph_t
{
    u16 advance;
    u16 compressed_size;
    u16 width;
    u16 height;
    i16 origin_x;
    i16 origin_y; /*!< Rows above the baseline */
};

static_assert(sizeof(glyph_t) == 12);

/*! What each slot is for */
enum class slot_t : u32
{
    terminal,
    body_text,
    title,
    super_large,
    large_body_text,
    split_screen_hud_message,
    full_screen_hud_message,
    english_body_text,
    hud_number_text,
    subtitle,
    main_menu,
};

struct package_t
{
    Span<const u8>   file;
    package_header_t header;

    static std::optional<package_t> from_bytes(Span<const u8> file)
    {
        package_t out{.file = file, .header = {}};
        if(!out.read(0, out.header) || from_le(out.header.version) != 0xC0000003u)
            return std::nullopt;
        return out;
    }

    /*! The font for a use, as glyphs name it */
    std::optional<u32> font_of(slot_t slot) const
    {
        auto const at = static_cast<size_t>(slot);
        if(at >= header.slots.size())
            return std::nullopt;
        u32 const font = from_le(header.slots[at]);
        return font < header.fonts.size() && font < from_le(header.font_count) ? std::optional(font) : std::nullopt;
    }

    std::optional<header_t> metrics(u32 font) const
    {
        header_t out;
        return read(from_le(header.fonts[font].header_offset), out) ? std::optional(out) : std::nullopt;
    }

    /*! A glyph and its coded pixels, for decode_glyph() */
    std::optional<std::pair<glyph_t, Span<const u8>>> glyph(u32 font, char16_t codepoint) const
    {
        auto const& entry = header.fonts[font];
        for(size_t p = from_le(entry.first_page), last = p + from_le(entry.page_count); p < last; p++)
        {
            /* Page 0 is the first after the header's own */
            size_t const  page = (p + 1) * page_size;
            page_header_t index;
            if(!read(page, index))
                return std::nullopt;
            for(u32 i = 0; i < from_le(index.entry_count); i++)
            {
                page_entry_t at;
                if(!read(page + from_le(index.entries_offset) + i * sizeof(at), at))
                    return std::nullopt;
                if(from_le(at.font) != font || from_le(at.codepoint) != codepoint)
                    continue;
                size_t const from = page + from_le(at.offset);
                glyph_t      out;
                if(!read(from, out) || from + sizeof(out) + from_le(out.compressed_size) > file.size())
                    return std::nullopt;
                return std::pair{out, file.subspan(from + sizeof(out), from_le(out.compressed_size))};
            }
        }
        return std::nullopt;
    }

  private:
    template<typename T>
    bool read(size_t at, T& out) const
    {
        if(at + sizeof(T) > file.size())
            return false;
        std::memcpy(&out, file.data() + at, sizeof(T));
        return true;
    }
};

} // namespace blam::elegy::font
