/* Prints decoded tag data straight out of a .map, so shader questions can be
 * answered from the tag instead of from the rendered frame. */

#include "blam/volta/blam_antr.h"
#include "blam/volta/blam_recorded_animation.h"
#include "blam/volta/blam_tag_classes.h"
#include "blam/volta/blam_tag_ref.h"
#include "peripherals/stl/enumerate.h"
#include <blam/volta/blam_actor.h>
#include <blam/volta/blam_antr_sample.h>
#include <blam/volta/blam_bitm.h>
#include <blam/volta/blam_bsp_structures.h>
#include <blam/volta/blam_collision.h>
#include <blam/volta/blam_font.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_mod2.h>
#include <blam/volta/blam_particles.h>
#include <blam/volta/blam_p8_palette.h>
#include <blam/volta/blam_physics.h>
#include <blam/volta/blam_scenario.h>
#include <blam/volta/blam_shaders.h>
#include <blam/volta/blam_sound.h>
#include <blam/volta/blam_stl.h>
#include <blam/common/swizzle.h>
#include <blam/volta/blam_ui.h>
#include <blam/volta/blam_versions.h>
#include <cmath>
#include <coffee/application/application_start.h>
#include <coffee/core/coffee_args.h>
#include <coffee/core/debug/formatting.h>
#include <coffee/core/files/cfiles.h>
#include <coffee/image/cimage.h>
#include <cstdlib>
#include <cstring>
#include <cxxopts.hpp>
#include <fmt_extensions/format.h>
#include <fmt_extensions/vector_types.h>
#include <glm/gtc/quaternion.hpp>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <peripherals/libc/types.h>
#include <peripherals/stl/flag_print.h>
#include <url/url.h>
#include <vector>

#if defined(__cpp_lib_reflection) && defined(__cpp_impl_reflection) && !defined(__clang_analyzer__)
#include <meta>
#endif

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include <bcdec.h>

using Coffee::Logging::cWarning;
using libc_types::f32;
using libc_types::i16;
using libc_types::i32;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Quatf;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;

namespace {

blam::map_ptr g_magic;
blam::vertex_ptr g_vertex_magic; /* model vertices, by version */
void const*      g_tags{nullptr}; /* the map's tag index, for vertex segments */
/* Pixel data is addressed by absolute file offset, unlike tag data */
blam::map_ptr g_raw_magic;
bool          g_dump_hex = false;
bool          g_dump_mirrors  = false;
bool          g_dump_overlay_frames = false;
size_t        g_scan_window   = 0;
bool          g_find_refs     = false;
bool          g_dump_player   = false;
bool          g_dump_scenario = false;
bool          g_dump_encounters = false;
bool          g_dump_bones    = false;
bool          g_dump_meshes   = false;
bool          g_dump_recanim  = false;
bool          g_check_lookup  = false;
bool          g_spawn_hex     = false;
u32           g_spawn_hex_limit = 3;
bool          g_channel_stats{false};
std::string   g_dump_prefix{};
std::string   g_dump_png_prefix{};
/* PC and Custom Edition keep bitmap pixels in bitmaps.map; Xbox keeps them in
 * the map itself, and then this stays equal to g_raw_magic. */
blam::map_ptr g_bitm_magic;
bool          g_have_bitmaps_file = false;

/* Calls fn(i, item) or fn(item) per block element; skips unreadable blocks */
template<
    typename T,
    typename V,
    blam::atlas_type_t A,
    blam::heap_t       P,
    typename Fn>
void each(
    blam::map_ptr_base<P> const&       magic,
    blam::reference<T, V, A, P> const& block,
    Fn&&                               fn)
{
    auto items = block.data(magic);
    if(items.has_error())
        return;
    for(auto const& [i, item] : stl_types::enumerate(items.value()))
        if constexpr(std::is_invocable_v<Fn&, size_t, T const&>)
            fn(i, item);
        else
            fn(item);
}

template<typename T, typename V, blam::atlas_type_t A, blam::heap_t P>
size_t count_of(
    blam::map_ptr_base<P> const&       magic,
    blam::reference<T, V, A, P> const& block)
{
    auto items = block.data(magic);
    return items.has_error() ? 0 : items.value().size();
}

/* Writes each byte position of a 32-bit image as its own greyscale PGM, so the
 * channel order can be settled by looking at which one carries the mask. */
void dump_planes(
    std::string const&                   name,
    semantic::Span<const libc_types::u8> px,
    u32                                  w,
    u32                                  h)
{
    for(u32 c = 0; c < 4; c++)
    {
        auto  path = fmt::format("{}_{}_byte{}.pgm", g_dump_prefix, name, c);
        auto* fp   = fopen(path.c_str(), "wb");
        if(!fp)
            continue;
        fmt::print(fp, "P5\n{} {}\n255\n", w, h);
        for(size_t i = 0; i < static_cast<size_t>(w) * h; i++)
            fputc(px[i * 4 + c], fp);
        fclose(fp);
        fmt::print("      wrote {}\n", path);
    }
}

std::string_view sv(std::string_view v)
{
    return v;
}

template<typename E>
std::string_view enum_name(E value)
{
    auto name = magic_enum::enum_name(value);
    return name.empty() ? sv("?") : name;
}

template<typename E>
std::string flags_to_string(E flags)
{
    if(!stl_types::flag_print_supported)
        return "[unsupported]";
    return stl_types::flags_to_string(flags);
}

/* Enums are stored as flag words as often as they are stored as values;
 * print the number either way so an unnamed bit is still visible. */
template<typename E>
void print_enum(char const* label, E value)
{
    fmt::print("{}={}({}) ", label, enum_name(value), static_cast<u32>(value));
}

/* Dumping a range as hex */

void hex_dump(gsl::span<libc_types::u8 const> data, libc_types::u32 stride = 16)
{
    using libc_types::f32;
    using libc_types::u32;
    using libc_types::u16;

    for(size_t offset = 0; offset < data.size_bytes(); offset += stride)
    {
        auto current_span = std::min<size_t>(stride, data.size_bytes() - offset);
        auto span = data.subspan(offset, current_span);

        std::string printable;
        for(auto c : span)
        {
            if(std::isprint(c))
                printable.push_back(c);
            else
                printable.push_back('.');
        }

        auto f32_view = gsl::span<f32 const>(
            reinterpret_cast<f32 const*>(span.data()), span.size_bytes() / 4);
        auto u32_view = gsl::span<u32 const>(
            reinterpret_cast<u32 const*>(span.data()), span.size_bytes() / 4);
        auto u16_view = gsl::span<u16 const>(
            reinterpret_cast<u16 const*>(span.data()), span.size_bytes() / 2);

        fmt::print("  0x{:04x}:", offset);
        for(size_t i = 0; i < span.size_bytes(); i += 4)
        {
            fmt::print(" {:02x} {:02x} {:02x} {:02x}",
                span[i + 0], span[i + 1], span[i + 2], span[i + 3]);
        }
        fmt::print("  | {} |", printable);
        for(size_t i = 0; i < f32_view.size(); i++)
            fmt::print(" {: .6g}", f32_view[i]);
        fmt::print("\n");
    }
}

/* Everything is a D3D format read little-endian. A8R8G8B8 lands in memory as
 * B, G, R, A and has to be swapped; the packed 16-bit formats already carry
 * red in the high bits of the u16, so they are unpacked as-is. (The renderer
 * samples R5G6B5 with a .bgra swizzle, which does not follow from that -- it
 * goes unnoticed because the only R5G6B5 content is near-greyscale lightmaps
 * and dim cube maps. The red-yellow checker in a lightmap's unused space is
 * what pins the layout down.) Returns empty for anything it cannot decode. */
std::vector<u8> decode_rgba8(
    blam::bitm::format_t fmt, semantic::Span<const u8> px, u32 w, u32 h)
{
    using blam::bitm::format_t;

    size_t const    texels = static_cast<size_t>(w) * h;
    std::vector<u8> out(texels * 4, 0);

    auto put = [&out](size_t i, u8 r, u8 g, u8 b, u8 a) {
        out[i * 4 + 0] = r;
        out[i * 4 + 1] = g;
        out[i * 4 + 2] = b;
        out[i * 4 + 3] = a;
    };
    auto packed = [&px](size_t i) {
        return static_cast<u32>(px[i * 2]) |
               (static_cast<u32>(px[i * 2 + 1]) << 8);
    };
    /* 5 bits of 31 must reach 255, so replicate the value's own high bits
     * into the slack rather than shifting zeroes in. */
    auto widen = [](u32 v, u32 bits) {
        u32 const s = v << (8 - bits);
        return static_cast<u8>(s | (s >> bits));
    };
    auto need = [&](size_t bytes) { return px.size_bytes() >= bytes; };

    switch(fmt)
    {
    case format_t::A8: /* 000A */
        if(!need(texels))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i, 255, 255, 255, px[i]);
        break;
    case format_t::Y8: /* LLL1 */
        if(!need(texels))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i, px[i], px[i], px[i], 255);
        break;
    case format_t::AY8: /* LLLL */
        if(!need(texels))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i, px[i], px[i], px[i], px[i]);
        break;
    case format_t::A8Y8: /* r=L, g=A */
        if(!need(texels * 2))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i, px[i * 2], px[i * 2], px[i * 2], px[i * 2 + 1]);
        break;
    case format_t::P8: {
        if(!need(texels))
            return {};
        std::vector<u8> expanded(texels * 4);
        if(!blam::bitm::expand_p8(
               px,
               semantic::Span<blam::bitm::vecb4>(
                   reinterpret_cast<blam::bitm::vecb4*>(expanded.data()),
                   expanded.size() / 4)))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i,
                expanded[i * 4 + 2],
                expanded[i * 4 + 1],
                expanded[i * 4 + 0],
                expanded[i * 4 + 3]);
        break;
    }
    case format_t::R5G6B5: /* R:11-15 G:5-10 B:0-4 */
        if(!need(texels * 2))
            return {};
        for(size_t i = 0; i < texels; i++)
        {
            u32 const v = packed(i);
            put(i,
                widen((v >> 11) & 31u, 5),
                widen((v >> 5) & 63u, 6),
                widen(v & 31u, 5),
                255);
        }
        break;
    case format_t::A1RGB5: /* A:15 R:10-14 G:5-9 B:0-4 */
        if(!need(texels * 2))
            return {};
        for(size_t i = 0; i < texels; i++)
        {
            u32 const v = packed(i);
            put(i,
                widen((v >> 10) & 31u, 5),
                widen((v >> 5) & 31u, 5),
                widen(v & 31u, 5),
                ((v >> 15) & 1u) ? 255 : 0);
        }
        break;
    case format_t::ARGB4: /* A:12-15 R:8-11 G:4-7 B:0-3 */
        if(!need(texels * 2))
            return {};
        for(size_t i = 0; i < texels; i++)
        {
            u32 const v = packed(i);
            put(i,
                widen((v >> 8) & 15u, 4),
                widen((v >> 4) & 15u, 4),
                widen(v & 15u, 4),
                widen((v >> 12) & 15u, 4));
        }
        break;
    case format_t::XRGB8:
    case format_t::ARGB8:
        if(!need(texels * 4))
            return {};
        for(size_t i = 0; i < texels; i++)
            put(i,
                px[i * 4 + 2],
                px[i * 4 + 1],
                px[i * 4 + 0],
                fmt == format_t::ARGB8 ? px[i * 4 + 3] : 255);
        break;
    case format_t::BC1:
    case format_t::BC2:
    case format_t::BC3: {
        /* bcdec writes whole 4x4 blocks, so a mip narrower than one block has
         * nowhere to land. */
        if(w % 4 != 0 || h % 4 != 0)
            return {};
        u32  block_bytes = BCDEC_BC1_BLOCK_SIZE;
        auto transform   = &bcdec_bc1;
        if(fmt == format_t::BC2)
        {
            block_bytes = BCDEC_BC2_BLOCK_SIZE;
            transform   = &bcdec_bc2;
        } else if(fmt == format_t::BC3)
        {
            block_bytes = BCDEC_BC3_BLOCK_SIZE;
            transform   = &bcdec_bc3;
        }
        u32 const blocks_x = w / 4, blocks_y = h / 4;
        if(!need(static_cast<size_t>(blocks_x) * blocks_y * block_bytes))
            return {};
        for(u32 by = 0; by < blocks_y; by++)
            for(u32 bx = 0; bx < blocks_x; bx++)
                transform(
                    &px[(static_cast<size_t>(by) * blocks_x + bx) *
                        block_bytes],
                    &out[(static_cast<size_t>(by) * 4 * w + bx * 4) * 4],
                    static_cast<int>(w) * 4);
        break;
    }
    default:
        return {};
    }
    return out;
}

bool write_png(
    std::string const& path, std::vector<u8> const& rgba, u32 w, u32 h)
{
    Coffee::stb::image_const im;
    im.data = rgba.data();
    im.size = Coffee::Size(w, h);
    im.bpp  = 4;

    Coffee::stb::stb_error ec;
    auto                   encoded = Coffee::PNG::Save(im, ec);
    if(encoded.size == 0)
        return false;

    auto* fp = fopen(path.c_str(), "wb");
    if(!fp)
        return false;
    bool ok = fwrite(encoded.data, 1, encoded.size, fp) == encoded.size;
    fclose(fp);
    return ok;
}

/* A tag name is a path with backslashes and spaces; flatten it so the dump
 * lands in one directory. */
std::string flatten_name(std::string_view name)
{
    std::string out(name.substr(name.find_last_of('\\') + 1));
    for(auto& ch : out)
        if(ch == ' ' || ch == '/' || ch == '\\')
            ch = '_';
    return out;
}

/* Same rule BitmapCache uses: a shared image's pixels are in bitmaps.map, an
 * unshared one's are in the map itself. */
blam::map_ptr const& pixel_magic(blam::bitm::image_t const& img)
{
    return (img.shared() && g_have_bitmaps_file) ? g_bitm_magic : g_raw_magic;
}

/* Deswizzle if the Xbox flag says so, decode, write. `label` already carries
 * the image index and, for a cube, the face. */
void dump_image_png(
    blam::bitm::image_t const& img,
    semantic::Span<const u8>   px,
    std::string const&         label,
    u32                        w,
    u32                        h)
{
    /* An image whose pixels live in a store we did not open reports a span
     * that is empty or nonsense; deswizzling that allocates wildly. */
    u32 const expect = img.layer_mip_bytes(0);
    if(w == 0 || h == 0 || expect == 0 || px.size_bytes() < expect)
    {
        fmt::print(
            "      {}: no pixel data ({} bytes, need {})\n",
            label,
            px.size_bytes(),
            expect);
        return;
    }
    px = semantic::Span<const u8>(px.data(), expect);

    std::vector<u8> linear;
    if(static_cast<u16>(img.flags) &
       static_cast<u16>(blam::bitm::flags_t::swizzled))
    {
        size_t const pixels = static_cast<size_t>(w) * h;
        u32 const    bpp    = static_cast<u32>(px.size_bytes() / pixels);
        linear.resize(px.size_bytes());
        if(bpp != 0 &&
           blam::swizzle::deswizzle_bytes(
               px, semantic::Span<u8>(linear.data(), linear.size()), w, h, bpp))
            px = semantic::Span<const u8>(linear.data(), linear.size());
    }

    auto rgba = decode_rgba8(img.format, px, w, h);
    if(rgba.empty())
    {
        fmt::print(
            "      {}: no decoder for {}\n", label, enum_name(img.format));
        return;
    }

    auto path = fmt::format("{}{}.png", g_dump_png_prefix, label);
    if(write_png(path, rgba, w, h))
        fmt::print("      wrote {} ({}x{})\n", path, w, h);
    else
        fmt::print("      failed to write {}\n", path);
}

std::string name_of(blam::tagref_t const& ref)
{
    if(!ref.valid())
        return "<none>";
    return std::string(ref.to_name().to_string(g_magic));
}

/* A font's glyphs are loose 8-bit coverage bitmaps at their own offsets into
 * one pixel block, so a PNG each is not worth looking at. Pack them into a
 * grid, one cell per character, with coverage in rgb as well as alpha so the
 * sheet reads on any background. */
void dump_font_png(blam::font const* font, std::string_view name)
{
    auto chars_opt = font->characters.data(g_magic);
    if(!chars_opt.has_value() || chars_opt.value().empty())
    {
        fmt::print("      no characters to dump\n");
        return;
    }
    auto chars = chars_opt.value();

    i32 cell_w = 0, cell_h = 0;
    for(auto const& ch : chars)
    {
        cell_w = std::max(cell_w, static_cast<i32>(ch.bitmap_width));
        cell_h = std::max(cell_h, static_cast<i32>(ch.bitmap_height));
    }
    if(cell_w <= 0 || cell_h <= 0)
    {
        fmt::print("      characters carry no bitmaps\n");
        return;
    }
    /* A texel of gutter keeps neighbours from reading as one glyph. */
    cell_w += 1;
    cell_h += 1;

    u32 const cols = static_cast<u32>(
        std::ceil(std::sqrt(static_cast<double>(chars.size()))));
    u32 const rows = static_cast<u32>((chars.size() + cols - 1) / cols);
    u32 const w    = cols * static_cast<u32>(cell_w);
    u32 const h    = rows * static_cast<u32>(cell_h);

    std::vector<u8> rgba(static_cast<size_t>(w) * h * 4, 0);
    u32             placed = 0, missing = 0;

    each(g_magic, font->characters, [&](size_t idx, auto const& ch) {
        u32 const cell_x = (idx % cols) * static_cast<u32>(cell_w);
        u32 const cell_y = (idx / cols) * static_cast<u32>(cell_h);

        i32 const bw = ch.bitmap_width, bh = ch.bitmap_height;
        if(bw <= 0 || bh <= 0)
            return;

        auto const data_size = static_cast<u32>(bw) * static_cast<u32>(bh);
        auto pix = font->pixel_data(ch.pixel_offset, data_size).data(g_magic);
        if(!pix.has_value() || pix.value().size() < data_size)
        {
            missing++;
            return;
        }
        auto const* src = reinterpret_cast<u8 const*>(pix.value().data());
        for(i32 row = 0; row < bh; row++)
            for(i32 col = 0; col < bw; col++)
            {
                u8 const     v = src[row * bw + col];
                size_t const o =
                    ((static_cast<size_t>(cell_y + row) * w) + cell_x + col) *
                    4;
                rgba[o + 0] = v;
                rgba[o + 1] = v;
                rgba[o + 2] = v;
                rgba[o + 3] = v;
            }
        placed++;
    });

    auto path = fmt::format("{}{}.png", g_dump_png_prefix, flatten_name(name));
    if(write_png(path, rgba, w, h))
        fmt::print(
            "      wrote {} ({}x{}, {} glyphs in a {}x{} grid{})\n",
            path,
            w,
            h,
            placed,
            cols,
            rows,
            missing ? ", some pixel data missing" : "");
    else
        fmt::print("      failed to write {}\n", path);
}

void dump_dela(blam::ui_element const* info)
{
    print_enum("  type", info->widget_type);
    print_enum("controller", info->controller_index);
    fmt::print("\n");
    auto name = info->name.str();
    fmt::print("  name=\"{}\"\n", name);
    fmt::print("  flags={}", flags_to_string(info->flags));
    fmt::print("\n");
    fmt::print(
        "  bounds=({},{},{},{}) auto_close={}ms fade={}ms\n",
        info->bounds[0],
        info->bounds[1],
        info->bounds[2],
        info->bounds[3],
        info->millis_to_auto_close,
        info->millis_auto_close_fade_time);
    fmt::print("  background={}\n", name_of(info->background));
    fmt::print(
        "  list_items_flags={:#x}\n",
        static_cast<u32>(info->list_items.flags));

    /* data_inputs are what let a widget show something the tag cannot know --
     * a profile name, a map count -- so a widget that changes at runtime and
     * has no obvious animation usually has one of these. */
    fmt::print("  data_inputs={}\n", count_of(g_magic, info->data_inputs));
    each(g_magic, info->data_inputs, [](size_t i, auto const& in) {
        fmt::print(
            "    input {}: function={}\n",
            i,
            static_cast<unsigned>(in.function));
    });

    fmt::print(
        "  event_handlers={}\n", count_of(g_magic, info->event_handlers));
    each(g_magic, info->event_handlers, [](auto const& ev) {
        fmt::print("    ");
        print_enum("event", ev.event_type);
        fmt::print(
            "flags={} ({})",
            flags_to_string(ev.flags),
            static_cast<u32>(ev.flags));
        fmt::print(" function={} ", static_cast<u32>(ev.function));
        auto script = ev.script.str();
        fmt::print(
            "widget={} sound={} script=\"{}\"\n",
            name_of(ev.widget),
            name_of(ev.sound),
            script);
    });

    if(info->widget_type == blam::ui_element::widget_type_t::text_box)
    {
        auto const& tb = info->text_box;
        fmt::print(
            "  text_box: strings={} font={}\n",
            tb.string_list_index,
            name_of(tb.unicode_strings),
            name_of(tb.font));
        fmt::print("    color={}\n",
            tb.color);
        fmt::print("    ");
        print_enum("justification", tb.justification);
        fmt::print("flags={} ({}) ", flags_to_string(tb.flags), static_cast<u32>(tb.flags));
        fmt::print(
            "string_index={} offset=({},{})\n",
            tb.string_list_index,
            tb.horizontal_offset,
            tb.vertical_offset);
    }

    if(info->widget_type == blam::ui_element::widget_type_t::spinner_list)
    {
        fmt::print("  spinner_box:\n");
        fmt::print("    header_bitm={}\n", name_of(info->spinner_list.list_header_bitmap));
        fmt::print("    footer_bitm={}\n", name_of(info->spinner_list.list_footer_bitmap));
        fmt::print("    header_bounds=({},{},{},{})\n",
            info->spinner_list.header_bounds.x,
            info->spinner_list.header_bounds.y,
            info->spinner_list.header_bounds.z,
            info->spinner_list.header_bounds.w);
        fmt::print("    footer_bounds=({},{},{},{})\n",
            info->spinner_list.footer_bounds.x,
            info->spinner_list.footer_bounds.y,
            info->spinner_list.footer_bounds.z,
            info->spinner_list.footer_bounds.w);
    }

    if(info->widget_type == blam::ui_element::widget_type_t::column_list)
    {
        fmt::print("  column_list:\n");
        fmt::print("    extended_description=[{}] {}\n",
            info->column_list.extended_description_widget.tag_class_name(),
            name_of(info->column_list.extended_description_widget));
    }

    fmt::print(
        "  conditional_widgets={}\n",
        count_of(g_magic, info->conditional_widgets));
    each(g_magic, info->conditional_widgets, [](auto const& cw) {
        fmt::print(
            "    tag=[{}] {}\n",
            cw.widget_tag.tag_class_name(),
            name_of(cw.widget_tag));
    });

    fmt::print("  child_widgets={}\n", count_of(g_magic, info->child_widgets));
    each(g_magic, info->child_widgets, [](auto const& ch) {
        auto name = ch.name.str();
        fmt::print("    name=\"{}\"\n", name);
        fmt::print("      widget={}\n", name_of(ch.widget));
        fmt::print(
            "      offset=({},{})\n", ch.horizontal_offset, ch.vertical_offset);
        fmt::print("      flags={}\n", flags_to_string(ch.flags));
        fmt::print(
            "      custom_controller_index={}\n", ch.custom_controller_index);
    });
}

void dump_ustr(blam::ui::unicode_string_list const* info)
{
    fmt::print("  strings={}\n", count_of(g_magic, info->data));
    each(g_magic, info->data, [](auto const& ustr) {
        fmt::print("    \"{}\"\n", ustr.u8_str(g_magic));
    });
}

void dump_hmt(blam::hud_message_text const* info)
{
    auto text = info->text(g_magic);
    fmt::print(
        "  text_chars={} elements={} messages={}\n",
        text.has_value() ? text.value().size() : 0,
        count_of(g_magic, info->elements),
        count_of(g_magic, info->messages));
    auto elements = info->elements.data(g_magic);
    each(g_magic, info->messages, [&](auto const& m) {
        fmt::print(
            "    \"{}\" text_start={} elements={}+{}:", m.name.str(), m.text_start, m.element_start, m.element_count);
        size_t at = static_cast<size_t>(std::max<libc_types::i16>(m.text_start, 0));
        for(libc_types::i32 i = 0; elements.has_value() && i < m.element_count; i++)
        {
            size_t const e = static_cast<size_t>(m.element_start) + i;
            if(e >= elements.value().size())
                break;
            auto const& el = elements.value()[e];
            if(el.type == blam::hud_message_text::element_t::type_t::text)
            {
                std::string run;
                for(libc_types::i32 c = 0; c < el.data && text.has_value() && at + c < text.value().size(); c++)
                    run += static_cast<char>(text.value()[at + c] & 0x7f);
                fmt::print(" text({})\"{}\"", libc_types::i32(el.data), run);
                at += static_cast<size_t>(std::max<libc_types::i8>(el.data, 0));
            } else
                fmt::print(" icon({})", libc_types::i32(el.data));
        }
        fmt::print("\n");
    });
}

void dump_soul(blam::ui_item_collection const* info)
{
    each(g_magic, info->widget_definitions, [](auto const& dela) {
        fmt::print("  widget=[{}] {}\n",
            dela.definition.tag_class_name(),
            name_of(dela.definition));
    });
}

void dump_vcky(blam::virtual_keyboard const* info)
{
    fmt::print("  background={} font={} special keys={}\n",
        name_of(info->background),
        name_of(info->display_font),
        name_of(info->special_key_labels_string_list));
    fmt::print("  virtual keys[{}]: <lower> <shift> <symbols> <caps> <shift caps> <shift symbol>\n", info->virtual_keys.count);
    each(g_magic, info->virtual_keys, [](blam::virtual_keyboard::virtual_key_t const& key) {
        fmt::print("    key=[{}]           \"{}\"     \"{}\"     \"{}\"        \"{}\"    \"{}\"          \"{}\"\n",
            key.key,
            std::string_view(reinterpret_cast<const char*>(&key.lowercase_character), 1),
            std::string_view(reinterpret_cast<const char*>(&key.shift_character), 1),
            std::string_view(reinterpret_cast<const char*>(&key.symbols_character), 1),
            std::string_view(reinterpret_cast<const char*>(&key.caps_character), 1),
            std::string_view(reinterpret_cast<const char*>(&key.shift_caps_character), 1),
            std::string_view(reinterpret_cast<const char*>(&key.shift_symbols_character), 1));
    });
}

void dump_smet(blam::shader::shader_meter const* info)
{
    fmt::print("  flags", flags_to_string(info->flags));
    fmt::print("\n");
    fmt::print("  map={}\n", name_of(info->map));
    auto const& c = info->colors;
    fmt::print(
        "  gradient_min={:g} gradient_max={:g}\n",
        c.gradient_min,
        c.gradient_max);
    fmt::print(
        "  background={:g} flash={:g} tint={:g}\n",
        c.background,
        c.flash,
        c.tint);
    fmt::print(
        "  transparency={:g} background_transparency={:g}\n",
        c.transparency,
        c.background_transparency);
    auto const& f = info->ext_func_src;
    fmt::print(
        "  sources: brightness={} flash={} value={} gradient={}\n",
        enum_name(f.brightness),
        enum_name(f.flash),
        enum_name(f.value),
        enum_name(f.gradient));
}

void dump_font(blam::font const* font, std::string_view name)
{
    fmt::print(
        "  ascend={} descend={} leadin={}x{}\n",
        font->ascend_height,
        font->descend_height,
        font->leadin_width,
        font->leadin_height);

    fmt::print("  characters={}\n", count_of(g_magic, font->characters));
    /* Runs of consecutive code points, to see which scripts it covers */
    if(auto chars = font->characters.data(g_magic); chars.has_value() && !chars.value().empty())
    {
        std::vector<u16> codes;
        for(auto const& ch : chars.value())
            codes.push_back(static_cast<u16>(ch.character));
        std::sort(codes.begin(), codes.end());
        std::string runs;
        for(size_t i = 0; i < codes.size();)
        {
            size_t j = i;
            while(j + 1 < codes.size() && codes[j + 1] == codes[j] + 1)
                j++;
            runs += i == j ? fmt::format(" {:04x}", codes[i]) : fmt::format(" {:04x}-{:04x}", codes[i], codes[j]);
            i = j + 1;
        }
        fmt::print("  codes:{}\n", runs);
    }

    if(font->bold.valid())
        fmt::print("    bold: {}\n", name_of(font->bold));
    if(font->italic.valid())
        fmt::print("    italic: {}\n", name_of(font->italic));
    if(font->condense.valid())
        fmt::print("    condense: {}\n", name_of(font->condense));
    if(font->underline.valid())
        fmt::print("    underline: {}\n", name_of(font->underline));

    if(!g_dump_png_prefix.empty())
        dump_font_png(font, name);
}

void print_anim(char const* label, blam::shader::texture_property_anim const& a)
{
    fmt::print(
        "      {:<4} src={:<6} fn={:<16} period={:g} phase={:g} scale={:g}\n",
        label,
        enum_name(a.source),
        enum_name(a.function),
        a.period,
        a.phase,
        a.scale);
}

void print_anim(
    char const* label, blam::shader::simple_tex_property_anim const& a)
{
    fmt::print(
        "      {:<4} src={:<6} fn={:<16} period={:g} scale={:g}\n",
        label,
        enum_name(a.source),
        enum_name(a.function),
        a.period,
        a.scale);
}

void print_bitm_ref(blam::shader::bitm_reference_t const& map)
{
    fmt::print(
        "      bitmap={} uv_scale={:g} uv_offset={:g} rot={:g} "
        "mip_bias={:g}\n",
        name_of(map.map),
        map.uv_scale,
        map.uv_offset,
        map.rotation,
        map.mip_bias);
}

void print_detail_map(char const* label, blam::shader::detail_map const& map)
{
    fmt::print(
        "    {:<10} scale={:g} bitmap={}\n",
        label,
        map.scale,
        name_of(map.map));
}

/* ---- shader_transparent (sotr) ---- */

void dump_sotr(blam::shader::shader_transparent const* info)
{
    using namespace blam::shader;

    fmt::print("  transparent: ");
    print_enum("blend", info->transparent.blend_function);
    print_enum("fade_mode", info->transparent.fade_mode);
    print_enum("fade_src", info->transparent.fade_src);
    print_enum("first_map_type", info->transparent.first_map_type);
    print_enum("flags", info->transparent.flags);
    fmt::print("\n");
    fmt::print(
        "  lens_flare={} layers={}\n",
        name_of(info->lens_flares.lens_flare),
        info->layers.size());

    each(g_magic, info->layers, [](auto const& layer) {
        fmt::print("    layer: {}\n", name_of(layer));
    });

    fmt::print("  maps={}\n", count_of(g_magic, info->maps));
    each(g_magic, info->maps, [](size_t i, auto const& map) {
        fmt::print("    map {}: ", i);
        print_enum("flags", map.flags);
        fmt::print("\n");
        print_bitm_ref(map.map);
        print_anim("u", map.animation.u);
        print_anim("v", map.animation.v);
        print_anim("rot", map.animation.rot);
        fmt::print("      rot_center={:g}\n", map.animation.rotation_center);
    });

    fmt::print("  stages={}\n", count_of(g_magic, info->stages));

    auto cmap = [](shader_transparent::input_t   in,
                   shader_transparent::mapping_t m) {
        fmt::print("{}/{} ", enum_name(in), enum_name(m));
    };
    auto amap = [](color_input in, shader_transparent::mapping_t m) {
        fmt::print("{}/{} ", enum_name(in), enum_name(m));
    };

    each(g_magic, info->stages, [&](size_t i, auto const& s) {
        fmt::print("    stage {}: ", i);
        print_enum("flags", s.flags);
        print_enum("color0_src", s.color0_source);
        print_enum("color0_fn", s.color0_func);
        fmt::print("period={:g}\n", s.color0_period);
        fmt::print(
            "      color0_lower={:g} color0_upper={:g}\n",
            s.color0_lower,
            s.color0_upper);
        fmt::print("      color1={:g}\n", s.color1);
        fmt::print("      color in:  ");
        cmap(s.color.a_input, s.color.a_mapping);
        cmap(s.color.b_input, s.color.b_mapping);
        cmap(s.color.c_input, s.color.c_mapping);
        cmap(s.color.d_input, s.color.d_mapping);
        fmt::print("\n      color out: ");
        print_enum("ab", s.color.ab_output);
        print_enum("ab_fn", s.color.ab_out_func);
        print_enum("cd", s.color.cd_output);
        print_enum("cd_fn", s.color.cd_out_func);
        print_enum("sum", s.color.ab_cd_mux_sum);
        print_enum("map", s.color.output_map);
        fmt::print("\n      alpha in:  ");
        amap(s.alpha.a_input, s.alpha.a_mapping);
        amap(s.alpha.b_input, s.alpha.b_mapping);
        amap(s.alpha.c_input, s.alpha.c_mapping);
        amap(s.alpha.d_input, s.alpha.d_mapping);
        fmt::print("\n      alpha out: ");
        print_enum("ab", s.alpha.ab_output);
        print_enum("cd", s.alpha.cd_output);
        print_enum("sum", s.alpha.ab_cd_mux_sum);
        print_enum("map", s.alpha.output_map);
        fmt::print("\n");
    });
}

/* ---- chicago (schi / scex) ---- */

void dump_chicago_maps(blam::shader::chicago::map_t const& map, u32 idx)
{
    fmt::print("    map {}: ", idx);
    print_enum("flags", map.flags);
    print_enum("color_func", map.color_func);
    print_enum("alpha_func", map.alpha_func);
    fmt::print("\n");
    print_bitm_ref(map.map);
    print_anim("u", map.anim_2d.u);
    print_anim("v", map.anim_2d.v);
    print_anim("rot", map.anim_2d.rot);
}

template<typename T>
void dump_chicago_base(T const* info)
{
    fmt::print("  transparent: ");
    print_enum("blend", info->transparent.blend_function);
    print_enum("fade_mode", info->transparent.fade_mode);
    print_enum("fade_src", info->transparent.fade_src);
    print_enum("first_map_type", info->transparent.first_map_type);
    fmt::print(" numeric_limit={}", info->transparent.numeric_counter_limit);
    print_enum("flags", info->transparent.flags);
    fmt::print("\n");
}

/* ---- shader_env (senv) ---- */

void dump_senv(blam::shader::shader_env const* info)
{
    print_enum("  flags", info->flags);
    print_enum("type", info->shader_type);
    fmt::print("\n");
    fmt::print("    base       bitmap={} ", name_of(info->diffuse.base));
    print_enum("diffuse_flags", info->diffuse.flags);
    fmt::print("\n");
    print_enum("    detail_function", info->diffuse.detail_function);
    fmt::print("\n");
    print_detail_map("primary", info->diffuse.primary);
    print_detail_map("secondary", info->diffuse.secondary);
    print_enum("    micro_function", info->diffuse.micro_function);
    fmt::print("\n");
    print_detail_map("micro", info->diffuse.micro);
    fmt::print("    material_color={:g}\n", info->diffuse.material_color);
    print_detail_map("bump", info->bump);
    fmt::print("    scrolling:\n");
    print_anim("u", info->scrolling.u);
    print_anim("v", info->scrolling.v);
    print_enum("    self_illum flags", info->self_illum.flags);
    fmt::print("map={}\n", name_of(info->self_illum.map.map));
    auto illum = [](char const*                                         label,
                    blam::shader::shader_env::illumination_props const& p) {
        fmt::print(
            "      {:<10} on={:g} off={:g}\n", label, p.color_on, p.color_off);
        print_anim("anim", p.anim);
    };
    illum("primary", info->self_illum.primary);
    illum("secondary", info->self_illum.secondary);
    illum("plasma", info->self_illum.plasma);
    print_enum("    reflection flags", info->reflection.flags);
    fmt::print(
        "type={} perp={:g} parallel={:g} lightmap={:g} cube={}\n",
        magic_enum::enum_name(info->reflection.type),
        info->reflection.perpendicular_brightness,
        info->reflection.parallel_brightness,
        info->reflection.lightmap_brightness,
        name_of(info->reflection.reflection));
}

/* ---- shader_model (soso) ---- */

/* The multipurpose map's channels carry four separate masks. The field comment
 * on shader_model::maps_t::multipurpose is the authority on which is which:
 * R = base color, G = illumination, B = change color, A = reflection. */
void dump_soso(blam::shader::shader_model const* info)
{
    print_enum("  flags", info->flags);
    fmt::print(" translucency={:g}", info->translucency);
    print_enum(" change_color_src", info->change_color_src);
    fmt::print("\n");
    fmt::print("    maps scale={:g}\n", info->maps.scale);
    fmt::print("      base         = {}\n", name_of(info->maps.base));
    fmt::print("      multipurpose = {}\n", name_of(info->maps.multipurpose));
    fmt::print(
        "        (R=base_color G=illumination B=change_color A=reflection)\n");
    print_enum("      detail function", info->maps.detail.function);
    print_enum(" mask", info->maps.detail.mask);
    fmt::print(
        " scale={:g} v_scale={:g} map={}\n",
        info->maps.detail.scale,
        info->maps.detail.v_scale,
        name_of(info->maps.detail.map));
    fmt::print(
        "    reflection falloff={:g} cutoff={:g}\n",
        info->reflection.falloff_distance,
        info->reflection.cutoff_distance);
    fmt::print(
        "      perpendicular brightness={:g} tint={:g}\n",
        info->reflection.perpendicular_brightness,
        info->reflection.perpendicular_tint);
    fmt::print(
        "      parallel      brightness={:g} tint={:g}\n",
        info->reflection.parallel_brightness,
        info->reflection.parallel_tint);
    fmt::print(
        "      cube         = {}\n", name_of(info->reflection.reflection));
}

/* ---- obje / unit ---- */

/* Bind pose of a model's bone tree, in the convention caching.cpp builds
 * inv_bind with: world = parent_world * translate(t) * mat4_cast(conj(q)).
 * The stored quaternion is the conjugate of what GLM's forward kinematics
 * wants, so it is conjugated here too and both are printed.
 *
 * "axes" are the bone's local X/Y/Z expressed in model space. That is what a
 * retargeting mapping has to be written against: a source rotation in model
 * space becomes bone-local as conj(world) * q * world. */
template<typename Ver>
void dump_bones(blam::mod2::header<Ver> const* header)
{
    auto bones_opt = header->bones.data(g_magic);
    if(!bones_opt.has_value())
    {
        fmt::print("  (no bone data)\n");
        return;
    }
    auto bones = bones_opt.value();
    u32  n     = static_cast<u32>(bones.size());
    fmt::print("  bones={}\n", n);

    std::vector<Quatf> world_rot(n, Quatf(1.f, 0.f, 0.f, 0.f));
    std::vector<Vecf3> world_pos(n, Vecf3(0.f));

    for(u32 i = 0; i < n; i++)
    {
        auto const& b   = bones[i];
        Quatf       br  = glm::conjugate(b.rotation);
        u16         par = b.parent;
        if(par != blam::mod2::bone::invalid_bone && par < i)
        {
            world_rot[i] = world_rot[par] * br;
            world_pos[i] = world_pos[par] + world_rot[par] * b.translation;
        } else
        {
            world_rot[i] = br;
            world_pos[i] = b.translation;
        }

        auto const& w    = world_rot[i];
        auto        axes = glm::mat3_cast(w);
        auto        name = b.name.str();
        auto        idx  = [](u16 v) {
            return v == blam::mod2::bone::invalid_bone ? -1
                                                               : static_cast<i32>(v);
        };

        fmt::print(
            "  [{:3}] {:<26} parent={:<4} next={:<4} child={}\n",
            i,
            name,
            idx(par),
            idx(b.next_bone),
            idx(b.next_child));
        fmt::print(
            "        local t={:8.4f} q={:7.4f}\n", b.translation, b.rotation);
        fmt::print("        world t={:8.4f} q={:7.4f}\n", world_pos[i], w);
        fmt::print(
            "        axes  X={:6.3f} Y={:6.3f} Z={:6.3f}\n",
            axes[0],
            axes[1],
            axes[2]);
    }
}

/* Flag words print as their set names (where reflection is available) and
 * as hex, so an unnamed bit is still visible. */
template<typename E>
void print_flags(char const* label, E flags)
{
    /* flags_to_string() needs these with reflection; check without it too */
    static_assert(
        requires(E a) { a & a; }, "flag enums need C_FLAGS(...) declared");
    fmt::print(
        "{}={} (0x{:x}) ",
        label,
        flags_to_string(flags),
        static_cast<u32>(flags));
}

/* Prints a block's element count, then each element through fn */
template<typename T, typename F>
void dump_block(char const* label, blam::reference<T> const& block, F&& fn)
{
    if(block.data(g_magic).has_error())
    {
        fmt::print("    {}: <unreadable>\n", label);
        return;
    }
    fmt::print("    {}: {}\n", label, count_of(g_magic, block));
    each(g_magic, block, [&](size_t i, T const& element) {
        fmt::print("      [{}] ", i);
        fn(element);
    });
}

template<typename E, size_t N>
void print_inputs(char const* label, E const (&inputs)[N])
{
    fmt::print("    {}:", label);
    for(auto const& input : inputs)
        fmt::print(" {}", enum_name(input));
    fmt::print("\n");
}

/* Each tag type prints its own fields under its own heading, after those of
 * the type it extends: [obje], then [item] or [unit], then [bipd] or [vehi]. */
void dump_object(blam::scn::object const* obj)
{
    fmt::print("  [obje]\n    ");
    print_enum("type", obj->type);
    print_flags("flags", obj->flags);
    fmt::print(
        "bound_radius={:g} render_bound={:g} accel_scale={:g}\n",
        obj->bound_radius,
        obj->render_bound_radius,
        obj->acceleration_scale);
    fmt::print(
        "    bound_offset={:g} origin_offset={:g}\n",
        obj->bound_offset,
        obj->origin_offset);
    fmt::print("    model      ={}\n", name_of(obj->model));
    fmt::print("    anim_graph ={}\n", name_of(obj->anim_graph));
    fmt::print("    collider   ={}\n", name_of(obj->collider));
    fmt::print("    physics    ={}\n", name_of(obj->physics));
    fmt::print("    shader     ={}\n", name_of(obj->shader));
    fmt::print("    effect     ={}\n", name_of(obj->creation_effect));
    print_inputs("inputs", obj->export_.inputs);
    fmt::print(
        "    hud_msg={} shader_perm={}\n",
        obj->export_.hud_msg.index,
        obj->export_.shader_perm.index);

    using object = blam::scn::object;
    dump_block(
        "attachments", obj->attachments, [](object::attachment_t const& a) {
            fmt::print("{} marker={} ", name_of(a.type), a.marker.str());
            print_enum("primary", a.primary_scale);
            print_enum("secondary", a.secondary_scale);
            print_enum("change_color", a.change_color);
            fmt::print("\n");
        });
    dump_block("widgets", obj->widgets, [](object::widget_t const& w) {
        fmt::print("{}\n", name_of(w.widget));
    });
    dump_block("functions", obj->functions, [](object::function_t const& f) {
        fmt::print("usage={} ", f.usage.str());
        print_flags("flags", f.flags);
        fmt::print("period={:g} ", f.period);
        print_enum("function", f.function);
        print_enum("map_to", f.map_to);
        print_enum("bounds_mode", f.bounds_mode);
        print_enum("scale_period_by", f.scale_period_by);
        print_enum("scale_function_by", f.scale_function_by);
        print_enum("add", f.add);
        print_enum("scale_result_by", f.scale_result_by);
        fmt::print(
            "turn_off_with={} bounds={:g} scale_by={:g}\n",
            f.turn_off_with,
            f.bounds,
            f.scale_by);
    });

    dump_block("change_colors", obj->change_colors, [](auto const& c) {
        print_enum("darken_by", c.darken_by);
        print_enum("scale_by", c.scale_by);
        print_enum("flags", c.scale_flags);
        fmt::print("\n");
        fmt::print(
            "          lower={:g} upper={:g}\n", c.lower_bound, c.upper_bound);
        each(g_magic, c.permutations, [](auto const& p) {
            fmt::print(
                "          perm weight={:g} lower={:g} upper={:g}\n",
                p.weight,
                p.lower_bound,
                p.upper_bound);
        });
    });

    fmt::print(
        "    predicted_resources: {}\n",
        count_of(g_magic, obj->predicted_resources));
}

void dump_item(blam::scn::item const* item)
{
    dump_object(item);

    fmt::print("  [item]\n    ");
    print_flags("flags", item->item_flags);
    fmt::print(
        "message_index={} sort_order={} scale={:g} "
        "hud_message_value_scale={}\n",
        item->message_index.index,
        item->sort_order,
        item->scale,
        item->hud_message_value_scale);
    print_inputs("inputs", item->item_inputs);
    fmt::print("    material_effect  ={}\n", name_of(item->material_effect));
    fmt::print("    collision_sound  ={}\n", name_of(item->collision_sound));
    fmt::print("    detonation_delay ={:g}\n", item->detonation_delay);
    fmt::print("    detonating_effect={}\n", name_of(item->detonating_effect));
    fmt::print("    detonated_effect ={}\n", name_of(item->detonated_effect));
}

void dump_weapon(blam::scn::weapon const* weapon)
{
    dump_item(weapon);

    using weapon_t = blam::scn::weapon;
    fmt::print("  [weap]\n    label={} ", weapon->label.str());
    print_flags("flags", weapon->weapon_flags);
    print_enum("type", weapon->weapon_type);
    print_enum("secondary_trigger", weapon->secondary_trigger_mode);
    fmt::print("alternate_shots={}\n", weapon->maximum_alternate_shots_loaded);
    print_inputs("inputs", weapon->weapon_inputs);
    fmt::print(
        "    ready time={:g} effect={}\n",
        weapon->ready_time,
        name_of(weapon->ready_effect));
    fmt::print(
        "    heat recovery={:g} overheated={:g} detonation={:g}/{:g} "
        "loss_rate={:g} illumination={:g}\n",
        weapon->heat_recovery_threshold,
        weapon->overheated_threshold,
        weapon->heat_detonation_threshold,
        weapon->heat_detonation_fraction,
        weapon->heat_loss_rate,
        weapon->heat_illumination);
    fmt::print(
        "    overheated={} overheat_detonation={}\n",
        name_of(weapon->overheated),
        name_of(weapon->overheat_detonation));
    fmt::print(
        "    melee damage={} response={}\n",
        name_of(weapon->player_melee_damage),
        name_of(weapon->player_melee_response));
    fmt::print(
        "    actor_firing_parameters={}\n",
        name_of(weapon->actor_firing_parameters));
    fmt::print(
        "    reticle near={:g} far={:g} intersection={:g} zoom levels={} "
        "magnification={:g}\n",
        weapon->near_reticle_range,
        weapon->far_reticle_range,
        weapon->intersection_reticle_range,
        weapon->zoom_levels,
        weapon->zoom_magnification_range);
    fmt::print(
        "    autoaim angle={:g} range={:g} magnetism angle={:g} range={:g} "
        "deviation={:g}\n",
        weapon->autoaim_angle,
        weapon->autoaim_range,
        weapon->magnetism_angle,
        weapon->magnetism_range,
        weapon->deviation_angle);
    fmt::print("    ");
    print_enum("movement_penalized", weapon->movement_penalized);
    fmt::print(
        "forward={:g} sideways={:g} min_target_range={:g} "
        "looking_time={:g}\n",
        weapon->forward_movement_penalty,
        weapon->sideways_movement_penalty,
        weapon->minimum_target_range,
        weapon->looking_time_modifier);
    fmt::print(
        "    light on={:g} {} off={:g} {}\n",
        weapon->light_power_on_time,
        name_of(weapon->light_power_on_effect),
        weapon->light_power_off_time,
        name_of(weapon->light_power_off_effect));
    fmt::print(
        "    age heat_recovery={:g} rate_of_fire={:g} misfire start={:g} "
        "chance={:g}\n",
        weapon->age_heat_recovery_penalty,
        weapon->age_rate_of_fire_penalty,
        weapon->age_misfire_start,
        weapon->age_misfire_chance);
    fmt::print(
        "    first_person model={} animations={}\n",
        name_of(weapon->first_person_model),
        name_of(weapon->first_person_animations));
    fmt::print("    hud_interface={}\n", name_of(weapon->hud_interface));
    fmt::print(
        "    sounds pickup={} zoom_in={} zoom_out={}\n",
        name_of(weapon->pickup_sound),
        name_of(weapon->zoom_in_sound),
        name_of(weapon->zoom_out_sound));
    fmt::print(
        "    active_camo ding={:g} regrowth={:g}\n",
        weapon->active_camo_ding,
        weapon->active_camo_regrowth_rate);

    dump_block(
        "magazines", weapon->magazines, [](weapon_t::magazine_t const& m) {
            print_flags("flags", m.flags);
            fmt::print(
                "rounds recharged={} initial={} reserved={} loaded={} "
                "reloaded={}\n",
                m.rounds_recharged,
                m.rounds_total_initial,
                m.rounds_reserved_maximum,
                m.rounds_loaded_maximum,
                m.rounds_reloaded);
            fmt::print(
                "          reload={:g} {} chamber={:g} {}\n",
                m.reload_time,
                name_of(m.reloading_effect),
                m.chamber_time,
                name_of(m.chambering_effect));
            each(g_magic, m.magazine_objects, [](auto const& o) {
                fmt::print(
                    "          object rounds={} equipment={}\n",
                    o.rounds,
                    name_of(o.equipment));
            });
        });
    dump_block("triggers", weapon->triggers, [](weapon_t::trigger_t const& t) {
        print_flags("flags", t.flags);
        fmt::print(
            "rate_of_fire={:g} accel={:g} decel={:g} blurred={:g} magazine={} "
            "rounds_per_shot={} min_loaded={}\n",
            t.maximum_rate_of_fire,
            t.acceleration_time,
            t.deceleration_time,
            t.blurred_rate_of_fire,
            t.magazine,
            t.rounds_per_shot,
            t.minimum_rounds_loaded);
        fmt::print("          ");
        print_enum("prediction", t.prediction_type);
        print_enum("noise", t.firing_noise);
        print_enum("overcharged", t.overcharged_action);
        print_enum("distribution", t.distribution_function);
        fmt::print(
            "\n          projectile={} per_shot={} error={:g} "
            "error_angle={:g}\n",
            name_of(t.projectile),
            t.projectiles_per_shot,
            t.error,
            t.error_angle);
        fmt::print(
            "          charging={:g} charged={:g} spew={:g} {} "
            "first_person_offset={:g}\n",
            t.charging_time,
            t.charged_time,
            t.spew_time,
            name_of(t.charging_effect),
            t.first_person_offset);
        each(g_magic, t.firing_effects, [](auto const& e) {
            fmt::print(
                "          firing_effect shots={}..{} effect={} "
                "damage={}\n            misfire={} damage={} empty={} "
                "damage={}\n",
                e.shot_count[0],
                e.shot_count[1],
                name_of(e.firing_effect),
                name_of(e.firing_damage),
                name_of(e.misfire_effect),
                name_of(e.misfire_damage),
                name_of(e.empty_effect),
                name_of(e.empty_damage));
        });
    });
}

void dump_projectile(blam::scn::projectile const* proj)
{
    dump_object(proj);

    fmt::print("  [proj]\n    ");
    print_flags("flags", proj->projectile_flags);
    print_enum("timer_starts", proj->detonation_timer_starts);
    fmt::print("\n    timer={} arming={} collision_radius={}\n", proj->timer, proj->arming_time, proj->collision_radius);
    fmt::print(
        "    velocity initial={} final={} min={} range={} air_gravity={} water_gravity={} guided={}\n",
        proj->initial_velocity,
        proj->final_velocity,
        proj->minimum_velocity,
        proj->maximum_range,
        proj->air_gravity_scale,
        proj->water_gravity_scale,
        proj->guided_angular_velocity);
    fmt::print("    detonation_effect ={}\n", name_of(proj->detonation_effect));
    fmt::print("    detonation_started={}\n", name_of(proj->detonation_started));
    fmt::print("    super_detonation  ={}\n", name_of(proj->super_detonation));
    fmt::print("    flyby_sound       ={}\n", name_of(proj->flyby_sound));
    fmt::print("    impact_damage     ={}\n", name_of(proj->impact_damage));
    dump_block("material_responses", proj->material_responses, [](auto const& r) {
        print_enum("default", r.default_response);
        print_enum("potential", r.potential_response);
        fmt::print(
            "flags={:#x} potential_flags={:#x} skip={} between={}..{} and={}..{} ",
            r.flags,
            r.potential_flags,
            r.potential_skip_fraction,
            r.potential_between.x,
            r.potential_between.y,
            r.potential_and.x,
            r.potential_and.y);
        fmt::print(
            "effect={} detonation={} potential_effect={}\n",
            name_of(r.default_effect),
            name_of(r.detonation_effect),
            name_of(r.potential_effect));
    });
}

void dump_particle_shader(blam::scn::particle_shader_t const& s)
{
    fmt::print("    shader: ");
    print_flags("flags", s.flags);
    print_enum("blend", s.blend_function);
    print_enum("fade", s.fade_mode);
    print_enum("anchor", s.anchor);
    fmt::print("secondary={}\n", name_of(s.secondary_bitmap));
}

void dump_effect(blam::scn::effect const* effect)
{
    fmt::print("  [effe]\n    ");
    print_flags("flags", effect->flags);
    fmt::print(
        "loop_start={} loop_stop={} damage_radius={}\n",
        effect->loop_start_event,
        effect->loop_stop_event,
        effect->maximum_damage_radius);
    dump_block("locations", effect->locations, [](auto const& l) {
        fmt::print("{}\n", l.marker_name.str());
    });
    dump_block("events", effect->events, [](auto const& ev) {
        fmt::print(
            "skip={} delay={} duration={}\n",
            ev.skip_fraction,
            ev.delay_bounds,
            ev.duration_bounds);
        each(g_magic, ev.parts, [](auto const& part) {
            fmt::print("        part ");
            print_enum("create_in", part.create_in);
            fmt::print(
                "location={} type={} velocity={} cone={} radius={}\n",
                part.location,
                name_of(part.type),
                part.velocity_bounds,
                part.velocity_cone_angle,
                part.radius_modifier_bounds);
        });
        each(g_magic, ev.particles, [](auto const& p) {
            fmt::print("        particle ");
            print_enum("create_in", p.create_in);
            print_enum("create", p.create);
            print_enum("distribution", p.distribution_function);
            print_flags("flags", p.flags);
            fmt::print(
                "location={} type={} count={} radius={} velocity={} cone={} "
                "dist_radius={} dir={} offset={} tint={}..{}\n",
                p.location,
                name_of(p.particle_type),
                p.count,
                p.radius,
                p.velocity,
                p.velocity_cone_angle,
                p.distribution_radius,
                p.relative_direction,
                p.relative_offset,
                p.tint_lower_bound,
                p.tint_upper_bound);
        });
    });
}

void dump_particle(blam::scn::particle const* part)
{
    fmt::print("  [part]\n    ");
    print_flags("flags", part->flags);
    print_enum("orientation", part->orientation);
    fmt::print(
        "\n    bitmap={} physics={}\n    lifespan={} fade_in={} fade_out={} "
        "radius_anim={} anim_rate={} sprite_size={}\n    sequences first={} "
        "initial={} looping={} final={}\n    collision={} death={}\n",
        name_of(part->bitmap),
        name_of(part->physics),
        part->lifespan,
        part->fade_in_time,
        part->fade_out_time,
        part->radius_animation,
        part->animation_rate,
        part->sprite_size,
        part->first_sequence_index,
        part->initial_sequence_count,
        part->looping_sequence_count,
        part->final_sequence_count,
        name_of(part->collision_effect),
        name_of(part->death_effect));
    dump_particle_shader(part->shader);
}

void dump_particle_system(blam::scn::particle_system const* pctl)
{
    fmt::print(
        "  [pctl]\n    physics={} update={}\n",
        name_of(pctl->point_physics),
        pctl->system_update_physics);
    dump_block("types", pctl->particle_types, [](auto const& t) {
        print_flags("flags", t.flags);
        print_enum("creation", t.particle_creation_physics);
        fmt::print(
            "name={} initial_count={} radius={}\n",
            t.name.str(),
            t.initial_particle_count,
            t.radius);
        each(g_magic, t.states, [](auto const& s) {
            fmt::print(
                "        state {} duration={} transition={} scale={} "
                "min_count={} rate={} color={}\n",
                s.name.str(),
                s.duration_bounds,
                s.transition_time_bounds,
                s.scale_multiplier,
                s.minimum_particle_count,
                s.particle_creation_rate,
                s.color_multiplier);
        });
        each(g_magic, t.particle_states, [](auto const& s) {
            fmt::print(
                "        particle_state {} duration={} bitmap={} seq={} "
                "scale={} anim_rate={} rot_rate={} colors={}..{} physics={}\n",
                s.name.str(),
                s.duration_bounds,
                name_of(s.bitmaps),
                s.sequence_index,
                s.scale,
                s.animation_rate,
                s.rotation_rate,
                s.color_1,
                s.color_2,
                name_of(s.point_physics));
            fmt::print("    ");
            dump_particle_shader(s.shader);
        });
    });
}

void dump_contrail(blam::scn::contrail const* cont)
{
    fmt::print("  [cont]\n    ");
    print_flags("flags", cont->flags);
    print_enum("render", cont->render_type);
    fmt::print(
        "\n    rate={} velocity={} cone={} inherit={} repeats=({}, {}) "
        "anim=({}, {}) bitmap={} seq={}+{}\n",
        cont->point_generation_rate,
        cont->point_velocity,
        cont->point_velocity_cone_angle,
        cont->inherited_velocity_fraction,
        cont->texture_repeats_u,
        cont->texture_repeats_v,
        cont->texture_animation_u,
        cont->texture_animation_v,
        name_of(cont->bitmap),
        cont->first_sequence_index,
        cont->sequence_count);
    dump_particle_shader(cont->shader);
    dump_block("point_states", cont->point_states, [](auto const& s) {
        fmt::print(
            "duration={} transition={} width={} color={}..{} physics={}\n",
            s.duration,
            s.transition_duration,
            s.width,
            s.color_lower_bound,
            s.color_upper_bound,
            name_of(s.physics));
    });
}

void dump_light(blam::scn::light const* light)
{
    fmt::print("  [ligh]\n    ");
    print_flags("flags", light->flags);
    fmt::print(
        "\n    radius={} modifier={} color={}..{} intensity={} rgb={} "
        "duration={} falloff={}\n    lens_flare={} cube={}\n",
        light->radius,
        light->radius_modifier,
        light->color_lower_bound,
        light->color_upper_bound,
        light->intensity,
        light->color,
        light->duration,
        enum_name(light->falloff_function),
        name_of(light->lens_flare),
        name_of(light->primary_cube_map));
}

void dump_light_volume(blam::scn::light_volume const* mgs2)
{
    fmt::print(
        "  [mgs2]\n    marker={} fade=({}, {}) brightness=({}, {}) map={} "
        "seq={} count={}\n",
        mgs2->attachment_marker.str(),
        mgs2->near_fade_distance,
        mgs2->far_fade_distance,
        mgs2->perpendicular_brightness_scale,
        mgs2->parallel_brightness_scale,
        name_of(mgs2->map),
        mgs2->sequence_index,
        mgs2->count);
    dump_block("frames", mgs2->frames, [](auto const& f) {
        fmt::print(
            "offset={} length={} radius=({}, {}) tint={}..{} exp=({}, {})\n",
            f.offset_from_marker,
            f.length,
            f.radius_hither,
            f.radius_yon,
            f.tint_color_hither,
            f.tint_color_yon,
            f.tint_color_exponent,
            f.brightness_exponent);
    });
}

void dump_lens_flare(blam::scn::lens_flare const* lens)
{
    fmt::print("  [lens]\n    ");
    print_flags("flags", lens->flags);
    fmt::print(
        "\n    falloff={} cutoff={} occlusion_radius={} fade=({}, {}) "
        "bitmap={} scale=({}, {})\n",
        lens->falloff_angle,
        lens->cutoff_angle,
        lens->occlusion_radius,
        lens->near_fade_distance,
        lens->far_fade_distance,
        name_of(lens->bitmap),
        lens->horizontal_scale,
        lens->vertical_scale);
    dump_block("reflections", lens->reflections, [](auto const& r) {
        print_flags("flags", r.flags);
        fmt::print(
            "bitmap={} position={} radius={} brightness={} tint={} color={}..{}\n",
            r.bitmap_index,
            r.position,
            r.radius,
            r.brightness,
            r.tint_color,
            r.color_lower_bound,
            r.color_upper_bound);
    });
}

void dump_point_physics(blam::scn::point_physics const* pphy)
{
    fmt::print("  [pphy]\n    ");
    print_flags("flags", pphy->flags);
    fmt::print(
        "\n    mass_scale={} gravity air={} water={} density={} friction "
        "air={} water={} surface={} elasticity={}\n",
        pphy->mass_scale,
        pphy->air_gravity_scale,
        pphy->water_gravity_scale,
        pphy->density,
        pphy->air_friction,
        pphy->water_friction,
        pphy->surface_friction,
        pphy->elasticity);
}

void dump_weather(blam::scn::weather_particle_system const* rain)
{
    fmt::print("  [rain]\n");
    dump_block("particle_types", rain->particle_types, [](auto const& t) {
        print_enum("render", t.render_mode);
        fmt::print(
            "name={} count={} radius={} fade_dist=({}, {})..({}, {}) "
            "fade_height=({}, {})..({}, {}) accel={} color={}..{} bitmap={} "
            "physics={}\n",
            t.name.str(),
            t.particle_count,
            t.particle_radius,
            t.fade_in_start_distance,
            t.fade_in_end_distance,
            t.fade_out_start_distance,
            t.fade_out_end_distance,
            t.fade_in_start_height,
            t.fade_in_end_height,
            t.fade_out_start_height,
            t.fade_out_end_height,
            t.acceleration_magnitude,
            t.color_lower_bound,
            t.color_upper_bound,
            name_of(t.sprite_bitmap),
            name_of(t.physics));
        fmt::print("    ");
        dump_particle_shader(t.shader);
    });
}

void dump_equipment(blam::scn::equipment const* equipment)
{
    dump_item(equipment);

    fmt::print("  [eqip]\n    ");
    print_enum("powerup", equipment->powerup_type);
    print_enum("grenade", equipment->grenade_type);
    fmt::print(
        "powerup_time={:g} pickup_sound={}\n",
        equipment->powerup_time,
        name_of(equipment->pickup_sound));
}

void dump_material_effects(blam::scn::material_effects const* effects)
{
    using blam::scn::material_effects;
    fmt::print("  [foot]\n");
    dump_block(
        "effects", effects->effects, [](material_effects::effect_t const& e) {
            fmt::print("materials: {}\n", count_of(g_magic, e.materials));
            each(g_magic, e.materials, [](size_t i, auto const& m) {
                if(!m.effect.valid() && !m.sound.valid())
                    return;
                fmt::print(
                    "          {:<22} effect={} sound={}\n",
                    enum_name(static_cast<blam::scn::material_type_t>(i)),
                    name_of(m.effect),
                    name_of(m.sound));
            });
        });
}

void dump_camera_track(blam::scn::camera_track const* track)
{
    fmt::print("  [trak]\n");
    dump_block(
        "control_points",
        track->control_points,
        [](blam::scn::camera_track::control_point_t const& c) {
            fmt::print(
                "position={:g} orientation={:g}\n", c.position, c.orientation);
        });
}

void dump_damage_effect(blam::scn::damage_effect const* damage)
{
    fmt::print(
        "  [jpt!]\n    radius={:g} cutoff_scale={:g} ",
        damage->radius,
        damage->cutoff_scale);
    print_flags("flags", damage->flags);
    fmt::print("\n    ");
    print_enum("side_effect", damage->side_effect);
    print_enum("category", damage->category);
    print_flags("damage_flags", damage->damage_flags);
    fmt::print(
        "\n    damage aoe_core={:g} lower={:g} upper={:g} "
        "vehicle_passthrough={:g} camo={:g}\n",
        damage->aoe_core_radius,
        damage->lower_bound,
        damage->upper_bound,
        damage->vehicle_passthrough_penalty,
        damage->active_camouflage_damage);
    fmt::print(
        "    stun={:g} max={:g} time={:g} acceleration={:g}\n",
        damage->stun,
        damage->maximum_stun,
        damage->stun_time,
        damage->instantaneous_acceleration);
    fmt::print("    screen_flash ");
    print_enum("type", damage->screen_flash.type);
    print_enum("priority", damage->screen_flash.priority);
    fmt::print(
        "duration={:g} intensity={:g} color={:g}\n",
        damage->screen_flash.duration,
        damage->screen_flash.maximum_intensity,
        damage->screen_flash.color);
    fmt::print(
        "    vibrate low={:g}/{:g} high={:g}/{:g}\n",
        damage->low_frequency_vibrate.frequency,
        damage->low_frequency_vibrate.duration,
        damage->high_frequency_vibrate.frequency,
        damage->high_frequency_vibrate.duration);
    fmt::print(
        "    camera impulse duration={:g} rotation={:g} pushback={:g} "
        "jitter={:g} permanent={:g}\n",
        damage->temporary_camera_impulse.duration,
        damage->temporary_camera_impulse.rotation,
        damage->temporary_camera_impulse.pushback,
        damage->temporary_camera_impulse.jitter,
        damage->permanent_camera_impulse_angle);
    fmt::print(
        "    camera shaking duration={:g} translation={:g} rotation={:g} ",
        damage->camera_shaking.duration,
        damage->camera_shaking.random_translation,
        damage->camera_shaking.random_rotation);
    print_enum("wobble", damage->camera_shaking.wobble_function);
    fmt::print("\n    sound={}\n", name_of(damage->sound));
    fmt::print(
        "    breaking forward={:g}/{:g}/{:g} outward={:g}/{:g}/{:g}\n",
        damage->breaking_effect_forward.velocity,
        damage->breaking_effect_forward.radius,
        damage->breaking_effect_forward.exponent,
        damage->breaking_effect_outward.velocity,
        damage->breaking_effect_outward.radius,
        damage->breaking_effect_outward.exponent);
    fmt::print("    material modifiers:");
    for(u32 i = 0; i < blam::scn::material_type_count; ++i)
        fmt::print(
            "{}{}={:g}",
            i % 6 == 0 ? "\n      " : " ",
            enum_name(static_cast<blam::scn::material_type_t>(i)),
            damage->material_modifiers[i]);
    fmt::print("\n");
}

std::string argb(blam::argb8_t const& c)
{
    return fmt::format("#{:02x}{:02x}{:02x}{:02x}", c.a, c.r, c.g, c.b);
}

void print_hud_placement(
    blam::unit_hud_interface::background_base_t const& placement)
{
    fmt::print(
        "offset=({},{}) scale={:g}x{:g} ",
        placement.anchor_offset.x,
        placement.anchor_offset.y,
        placement.width_scale,
        placement.height_scale);
    print_flags("scaling", placement.scaling_flags);
}

void dump_hud_background(
    char const* label, blam::unit_hud_interface::background_t const& background)
{
    fmt::print("    {}: {} ", label, name_of(background.interface_bitmap));
    print_hud_placement(background);
    fmt::print(
        "\n      colors default={} flashing={} disabled={} flash period={} delay={} count={} length={} flags={:#x} "
        "sequence={} overlays={}\n",
        argb(background.colors.default_color),
        argb(background.colors.flashing_color),
        argb(background.colors.disabled_color),
        background.colors.flash_period,
        background.colors.flash_delay,
        background.colors.num_flashes,
        background.colors.flash_length,
        static_cast<u32>(background.colors.flash_flags),
        background.sequence_index,
        count_of(g_magic, background.overlays));
}

void dump_hud_meter(
    char const* label, blam::unit_hud_interface::meter_base_t const& meter)
{
    fmt::print("    {}: {} ", label, name_of(meter.meter_bitmap));
    print_hud_placement(meter);
    print_flags("flags", meter.flags);
    fmt::print(
        "\n      colors min={} max={} flash={} empty={} disabled={} "
        "opacity={:g} translucency={:g}\n",
        argb(meter.color_at_minimum),
        argb(meter.color_at_maximum),
        argb(meter.flash_color),
        argb(meter.empty_color),
        argb(meter.disabled_color),
        meter.opacity,
        meter.translucency);
    fmt::print(
        "      sequence={} min_value={} alpha_mult={} alpha_bias={} value_scale={}\n",
        meter.sequence_index,
        meter.minimum_meter_value,
        meter.alpha_multiplier,
        meter.alpha_bias,
        meter.value_scale);
}

void dump_weapon_hud(blam::weapon_hud_interface const* hud)
{
    using hud_t = blam::weapon_hud_interface;
    fmt::print("  [wphi]\n    child_hud={}\n    ", name_of(hud->child_hud));
    print_enum("anchor", hud->screen_alignment.anchor);
    fmt::print("\n");
    dump_block(
        "static_elements", hud->screen_alignment.static_elements, [](hud_t::static_element_t const& el) {
            fmt::print("state={} map={}\n", int(el.state_attached_to), int(el.can_use_on_map_type));
            dump_hud_background("  background", el.background);
        });
    dump_block("meter_elements", hud->meter_elements, [](hud_t::meter_element_t const& el) {
        fmt::print("state={} map={}\n", int(el.state_attached_to), int(el.can_use_on_map_type));
        dump_hud_meter("  meter", el.meter);
    });
    dump_block("number_elements", hud->number_elements, [](hud_t::number_element_t const& el) {
        fmt::print(
            "state={} map={} digits={} flags={:#x} weapon_flags={:#x} color={} ",
            int(el.state_attached_to),
            int(el.can_use_on_map_type),
            el.number.maximum_number_digits,
            u32(el.number.flags),
            u32(el.number.weapon_flags),
            argb(el.number.colors.default_color));
        print_hud_placement(el.number);
        fmt::print("\n");
    });
    dump_block("overlay_elements", hud->overlay_elements, [](hud_t::overlay_element_t const& el) {
        fmt::print(
            "state={} map={} bitmap={}\n",
            int(el.state_attached_to),
            int(el.can_use_on_map_type),
            name_of(el.overlay_bitmap));
        dump_block("  overlays", el.overlays, [](hud_t::overlay_t const& ov) {
            fmt::print(
                "type={:#x} flags={:#x} sequence={} rate={} color={} ",
                u32(ov.type),
                u32(ov.flags),
                ov.sequence_index,
                ov.frame_rate,
                argb(ov.colors.default_color));
            print_hud_placement(ov);
            fmt::print("\n");
        });
    });
    fmt::print(
        "    crosshairs={} screen_effects={}\n",
        count_of(g_magic, hud->crosshairs),
        count_of(g_magic, hud->screen_effects));
    each(g_magic, hud->crosshairs, [](size_t i, auto const& ch) {
        fmt::print(
            "      crosshair {}: type={} bitmap={} map_type={}\n",
            i,
            u32(ch.crosshair_type),
            name_of(ch.crosshair_bitmap),
            u32(ch.can_use_on_map_type));
        each(g_magic, ch.crosshair_overlays, [](size_t j, auto const& ov) {
            fmt::print(
                "        overlay {}: seq={} frame_rate={} flags=0x{:x} color={}",
                j,
                ov.sequence_index,
                ov.frame_rate,
                u32(ov.flags),
                argb(ov.colors.default_color));
            print_hud_placement(ov);
            fmt::print("\n");
        });
    });
    each(g_magic, hud->screen_effects, [](size_t i, auto const& fx) {
        fmt::print(
            "      screen_effect {}: mask flags=0x{:x} full={} split={} convolution flags=0x{:x} fov_in=({}, {}) radius_out=({}, {})\n",
            i,
            u32(fx.mask.flags),
            name_of(fx.mask.mask_fullscreen),
            name_of(fx.mask.mask_splitscreen),
            u32(fx.convolution.flags),
            fx.convolution.fov_in_bounds.x,
            fx.convolution.fov_in_bounds.y,
            fx.convolution.radius_out_bounds.x,
            fx.convolution.radius_out_bounds.y);
    });
}

void dump_grenade_hud(blam::grenade_hud_interface const* hud)
{
    fmt::print("  [grhi]\n    ");
    print_enum("anchor", hud->anchor);
    fmt::print("\n");
    dump_hud_background("background", hud->grenade_hud_background);
    dump_hud_background("total_background", hud->total_grenades_background);
    auto const& n = hud->total_grenades_numbers;
    fmt::print(
        "    numbers: digits={} flags={:#x} fractional={} flash_cutoff={} color={} ",
        n.maximum_number_digits,
        u32(n.flags),
        n.number_of_fractional_digits,
        n.flash_cutoff,
        argb(n.colors.default_color));
    print_hud_placement(n);
    fmt::print("\n    overlays: {} ", name_of(hud->total_grenades_overlays.overlay_bitmap));
    dump_block(
        "", hud->total_grenades_overlays.overlays, [](blam::grenade_hud_interface::overlay_t const& ov) {
            fmt::print("type={:#x} sequence={} color={} ", u32(ov.type), ov.sequence_index, argb(ov.colors.default_color));
            print_hud_placement(ov);
            fmt::print("\n");
        });
    fmt::print("    warning_sounds={}\n", count_of(g_magic, hud->warning_sounds));
}

void dump_hud_number(blam::hud_number const* n)
{
    fmt::print(
        "  [hud#] digits={} bitmap_digit_width={} screen_digit_width={} offset=({},{}) "
        "decimal_point_width={} colon_width={}\n",
        name_of(n->digits_bitmap),
        n->bitmap_digit_width,
        n->screen_digit_width,
        n->x_offset,
        n->y_offset,
        n->decimal_point_width,
        n->colon_width);
}

void dump_unit_hud(blam::unit_hud_interface const* hud)
{
    using hud_t = blam::unit_hud_interface;
    fmt::print("  [unhi]\n    ");
    print_enum("anchor", hud->anchor);
    fmt::print("\n");
    dump_hud_background("background", hud->unit_hud_background);
    dump_hud_background("shield_background", hud->shield_panel_background);
    dump_hud_meter("shield_meter", hud->shield_panel_meter);
    fmt::print(
        "    overcharge min={} max={} flash={} empty={}\n",
        argb(hud->overcharge_minimum_color),
        argb(hud->overcharge_maximum_color),
        argb(hud->overcharge_flash_color),
        argb(hud->overcharge_empty_color));
    dump_hud_background("health_background", hud->health_panel_background);
    dump_hud_meter("health_meter", hud->health_panel_meter);
    fmt::print(
        "    medium_health_left={} health_cutoff max={:g} min={:g}\n",
        argb(hud->medium_health_left_color),
        hud->max_color_health_fraction_cutoff,
        hud->min_color_health_fraction_cutoff);
    dump_hud_background(
        "motion_sensor_background", hud->motion_sensor_background);
    dump_hud_background(
        "motion_sensor_foreground", hud->motion_sensor_foreground);
    fmt::print("    motion_sensor_center: ");
    print_hud_placement(hud->motion_sensor_center);
    fmt::print("\n    aux_overlays ");
    print_enum("anchor", hud->aux_overlays.anchor);
    fmt::print("\n");
    dump_block(
        "overlays", hud->aux_overlays.overlays, [](hud_t::overlay_t const& o) {
            print_enum("type", o.type);
            print_flags("flags", o.flags);
            fmt::print("\n");
            dump_hud_background("  overlay", o);
        });
    dump_block(
        "warning_sounds", hud->hud_warning_sounds, [](hud_t::sound_t const& w) {
            fmt::print("{} ", name_of(w.sound));
            print_flags("latched_to", w.latched_to);
            fmt::print("scale={:g}\n", w.scale);
        });
    dump_block(
        "auxiliary_meters",
        hud->auxiliary_hud_meters,
        [](hud_t::aux_hud_meter_t const& m) {
            print_enum("type", m.type);
            print_flags("flags", m.flags);
            fmt::print("cutoff={:g}\n", m.minimum_fraction_cutoff);
            dump_hud_background("  background", m.background);
            dump_hud_meter("  meter", m.meter);
        });
}

void dump_actor_variant(blam::scn::actor_variant const* actor)
{
    using actor_t = blam::scn::actor_variant;
    fmt::print("  [actv]\n    ");
    print_flags("flags", actor->flags);
    print_enum("movement", actor->movement_type);
    fmt::print("\n    actor={}\n", name_of(actor->actor_definition));
    fmt::print("    unit={}\n", name_of(actor->unit));
    fmt::print("    major_variant={}\n", name_of(actor->major_variant));
    fmt::print("    weapon={}\n", name_of(actor->weapon));
    fmt::print("    equipment={}\n", name_of(actor->equipment));
    fmt::print(
        "    drops: no grenades {:.2f} loaded {} ammo {}..{}\n",
        actor->dont_drop_grenades_chance,
        actor->drop_weapon_loaded,
        actor->drop_weapon_ammo[0],
        actor->drop_weapon_ammo[1]);
    fmt::print(
        "    crouch chance={:g} time={:g} run_time={:g}\n",
        actor->initial_crouch_chance,
        actor->crouch_time,
        actor->run_time);
    fmt::print(
        "    firing distance={:g} rate={:g} error={:g} first_burst_delay={:g} "
        "combat_range={:g}\n",
        actor->maximum_firing_distance,
        actor->rate_of_fire,
        actor->projectile_error,
        actor->first_burst_delay_time,
        actor->desired_combat_range);
    fmt::print(
        "    gun_offset stand={:g} crouch={:g}\n",
        actor->custom_stand_gun_offset,
        actor->custom_crouch_gun_offset);
    fmt::print(
        "    target tracking={:g} leading={:g} damage_modifier={:g} "
        "dps={:g}\n",
        actor->target_tracking,
        actor->target_leading,
        actor->weapon_damage_modifier,
        actor->damage_per_second);
    fmt::print(
        "    burst duration={:g} separation={:g} origin_radius={:g} "
        "return_length={:g}\n",
        actor->burst_duration,
        actor->burst_separation,
        actor->burst_origin_radius,
        actor->burst_return_length);
    auto pattern = [](char const* label, actor_t::fire_pattern_t const& f) {
        fmt::print(
            "    {} burst={:g}/{:g} rate={:g} error={:g}\n",
            label,
            f.burst_duration,
            f.burst_separation,
            f.rate_of_fire,
            f.projectile_error);
    };
    pattern("new_target", actor->new_target);
    pattern("moving", actor->moving);
    pattern("berserk", actor->berserk);
    fmt::print("    special ");
    print_enum("mode", actor->special_fire_mode);
    print_enum("situation", actor->special_fire_situation);
    fmt::print(
        "chance={:g} delay={:g}\n",
        actor->special_fire_chance,
        actor->special_fire_delay);
    fmt::print(
        "    melee range={:g} abort={:g} berserk firing={:g} melee={:g}\n",
        actor->melee_range,
        actor->melee_abort_range,
        actor->berserk_firing_ranges,
        actor->berserk_melee_range);
    fmt::print("    grenades ");
    print_enum("type", actor->grenade_type);
    print_enum("trajectory", actor->trajectory_type);
    print_enum("stimulus", actor->grenade_stimulus);
    fmt::print(
        "velocity={:g} ranges={:g} chance={:g} count={}..{}\n",
        actor->grenade_velocity,
        actor->grenade_ranges,
        actor->grenade_chance,
        actor->grenade_count[0],
        actor->grenade_count[1]);
    fmt::print(
        "    vitality body={:g} shield={:g} sapping_radius={:g} "
        "shader_permutation={}\n",
        actor->body_vitality,
        actor->shield_vitality,
        actor->shield_sapping_radius,
        actor->forced_shader_permutation);
    dump_block(
        "change_colors",
        actor->change_colors,
        [](actor_t::change_color_t const& c) {
            fmt::print("lower={:g} upper={:g}\n", c.lower_bound, c.upper_bound);
        });
}

void dump_unit(blam::scn::unit const* unit)
{
    dump_object(unit);

    using unit_t = blam::scn::unit;
    fmt::print("  [unit]\n    ");
    print_flags("flags", unit->unit_flags);
    print_enum("team", unit->default_team);
    print_enum("sound_volume", unit->constant_sound_volume);
    fmt::print("rider_damage={:g}\n", unit->rider_damage_fraction);
    fmt::print(
        "    integrated_light_toggle={}\n",
        name_of(unit->integrated_light_toggle_effect));
    print_inputs("inputs", unit->unit_inputs);
    fmt::print(
        "    camera fov={:g} stiffness={:g} marker={} submerged={}\n",
        unit->camera_field_of_view,
        unit->camera_stiffness,
        unit->camera_marker_name.str(),
        unit->camera_submerged_marker_name.str());
    fmt::print(
        "    pitch auto_level={:g} range={:g} seat_accel_scale={:g}\n",
        unit->pitch_auto_level,
        unit->pitch_range,
        unit->seat_acceleration_scale);
    fmt::print(
        "    ping soft={:g}/{:g} hard={:g}/{:g} hard_death={:g}\n",
        unit->soft_ping_threshold,
        unit->soft_ping_interrupt_time,
        unit->hard_ping_threshold,
        unit->hard_ping_interrupt_time,
        unit->hard_death_threshold);
    fmt::print(
        "    feign_death threshold={:g} time={:g} chance={:g} repeat={:g}\n",
        unit->feign_death_threshold,
        unit->feign_death_time,
        unit->feign_death_chance,
        unit->feign_repeat_chance);
    fmt::print(
        "    evade_anim={:g} dive_anim={:g} stunned_movement={:g}\n",
        unit->distance_of_evade_anim,
        unit->distance_of_dive_anim,
        unit->stunned_movement_threshold);
    fmt::print(
        "    spawned_actor={} count={}..{} velocity={:g}\n",
        name_of(unit->spawned_actor),
        unit->spawned_actor_count[0],
        unit->spawned_actor_count[1],
        unit->spawned_velocity);
    fmt::print(
        "    aiming velocity={:g} accel={:g} casual={:g} "
        "looking velocity={:g} accel={:g}\n",
        unit->aiming_velocity_maximum,
        unit->aiming_acceleration_maximum,
        unit->casual_aiming_modifier,
        unit->looking_velocity_maximum,
        unit->looking_acceleration_maximum);
    fmt::print(
        "    ai vehicle_radius={:g} danger_radius={:g} melee_damage={}\n",
        unit->ai_vehicle_radius,
        unit->ai_danger_radius,
        name_of(unit->melee_damage));
    fmt::print("    ");
    print_enum("blip_size", unit->motion_sensor_blip_size);
    fmt::print("\n    grenades velocity={:g} ", unit->grenade_velocity);
    print_enum("type", unit->grenade_type);
    fmt::print("count={}\n", unit->grenade_count);

    dump_block(
        "camera_tracks",
        unit->camera_tracks,
        [](unit_t::camera_track_t const& t) {
            fmt::print("{}\n", name_of(t.track));
        });
    dump_block(
        "hud_interfaces",
        unit->hud_interfaces,
        [](unit_t::hud_interface_t const& h) {
            fmt::print("{}\n", name_of(h.hud));
        });
    dump_block(
        "dialogue_variants",
        unit->dialogue_variants,
        [](unit_t::dialogue_variant_t const& d) {
            fmt::print(
                "variant={} dialogue={}\n",
                d.variant_number,
                name_of(d.dialogue));
        });
    dump_block(
        "powered_seats",
        unit->powered_seats,
        [](unit_t::powered_seat_t const& s) {
            fmt::print(
                "powerup={:g} powerdown={:g}\n",
                s.driver_powerup_time,
                s.driver_powerdown_time);
        });
    dump_block("weapons", unit->weapons, [](unit_t::weapon_t const& w) {
        fmt::print("{}\n", name_of(w.weapon));
    });
    dump_block("seats", unit->seats, [](unit_t::seat_t const& s) {
        fmt::print("label={} marker={} ", s.label.str(), s.marker_name.str());
        print_flags("flags", s.flags);
        fmt::print(
            "\n          camera marker={} submerged={} pitch_range={:g} "
            "yaw={:g}..{:g}\n",
            s.camera_marker_name.str(),
            s.camera_submerged_marker_name.str(),
            s.pitch_range,
            s.yaw_minimum,
            s.yaw_maximum);
        fmt::print(
            "          accel_scale={:g} yaw_rate={:g} pitch_rate={:g} "
            "built_in_gunner={}\n",
            s.acceleration_scale,
            s.yaw_rate,
            s.pitch_rate,
            name_of(s.built_in_gunner));
        fmt::print(
            "          camera_tracks={} hud_interfaces={} "
            "hud_text_message_index={}\n",
            count_of(g_magic, s.camera_tracks),
            count_of(g_magic, s.hud_interfaces),
            s.hud_text_message_index);
    });
}

void dump_biped(blam::scn::biped const* biped)
{
    dump_unit(biped);

    fmt::print("  [bipd]\n    ");
    print_flags("flags", biped->biped_flags);
    fmt::print(
        "turning moving={:g} stationary={:g}\n",
        biped->moving_turning_speed,
        biped->stationary_turning_threshold);
    print_inputs("inputs", biped->biped_inputs);
    fmt::print(
        "    bank angle={:g} apply={:g} decay={:g} pitch_ratio={:g}\n",
        biped->bank_angle,
        biped->bank_apply_time,
        biped->bank_decay_time,
        biped->pitch_ratio);
    fmt::print(
        "    velocity max={:g} sidestep={:g} accel={:g} decel={:g} "
        "crouch_modifier={:g}\n",
        biped->max_velocity,
        biped->max_sidestep_velocity,
        biped->acceleration,
        biped->deceleration,
        biped->crouch_velocity_modifier);
    fmt::print(
        "    angular velocity={:g} accel={:g}\n",
        biped->angular_velocity_maximum,
        biped->angular_acceleration_maximum);
    fmt::print(
        "    slope max={:g} downhill falloff={:g} cutoff={:g} scale={:g} "
        "uphill falloff={:g} cutoff={:g} scale={:g}\n",
        biped->maximum_slope_angle,
        biped->downhill_falloff_angle,
        biped->downhill_cutoff_angle,
        biped->downhill_velocity_scale,
        biped->uphill_falloff_angle,
        biped->uphill_cutoff_angle,
        biped->uphill_velocity_scale);
    fmt::print(
        "    footsteps={} jump_velocity={:g}\n",
        name_of(biped->footsteps),
        biped->jump_velocity);
    fmt::print(
        "    landing soft_time={:g} hard_time={:g} soft_velocity={:g} "
        "hard_velocity={:g}..{:g} death={:g}\n",
        biped->maximum_soft_landing_time,
        biped->maximum_hard_landing_time,
        biped->minimum_soft_landing_velocity,
        biped->minimum_hard_landing_velocity,
        biped->maximum_hard_landing_velocity,
        biped->death_hard_landing_velocity);
    fmt::print(
        "    camera_height standing={:g} crouching={:g} transition={:g}\n",
        biped->standing_camera_height,
        biped->crouching_camera_height,
        biped->crouch_transition_time);
    fmt::print(
        "    collision standing={:g} crouching={:g} radius={:g} "
        "autoaim_width={:g}\n",
        biped->standing_collision_height,
        biped->crouching_collision_height,
        biped->collision_radius,
        biped->autoaim_width);
    fmt::print(
        "    pelvis_node={} head_node={}\n",
        biped->pelvis_node_index,
        biped->head_node_index);
    dump_block(
        "contact_points",
        biped->contact_points,
        [](blam::scn::biped::contact_point_t const& c) {
            fmt::print("{}\n", c.marker_name.str());
        });
}

void dump_collision(blam::coll::header const* coll)
{
    fmt::print(
        "  [coll]\n    flags=0x{:x} body={:g} shield={:g} pathfinding x={:g}..{:g} "
        "y={:g}..{:g} z={:g}..{:g}\n",
        coll->flags,
        coll->maximum_body_vitality,
        coll->maximum_shield_vitality,
        coll->x_min, coll->x_max,
        coll->y_min, coll->y_max,
        coll->z_min, coll->z_max);
    dump_block("materials", coll->materials, [](blam::coll::material const& m) {
        fmt::print(
            "{} flags=0x{:x} shield x{:g} body x{:g}\n",
            m.name.str(),
            static_cast<u32>(m.flags),
            m.shield_damage_multiplier,
            m.body_damage_multiplier);
    });
    fmt::print(
        "    shield material={} failure fn={} threshold={:g} failing_leak={:g} "
        "min_stun={:g} stun={:g}s recharge={:g}s damaged_threshold={:g}\n",
        coll->shield_material_type,
        coll->shield_failure_function,
        coll->shield_failure_threshold,
        coll->failing_shield_leak_fraction,
        coll->minimum_stun_damage,
        coll->stun_time,
        coll->recharge_time,
        coll->shield_damaged_threshold);
    fmt::print(
        "    body effects: damaged={} (at {}) depleted={} destroyed={} (at {})\n",
        name_of(coll->body_damaged_effect),
        coll->body_damaged_threshold,
        name_of(coll->body_depleted_effect),
        name_of(coll->body_destroyed_effect),
        coll->body_destroyed_threshold);
    fmt::print(
        "    shield effects: damaged={} depleted={} recharging={}\n",
        name_of(coll->shield_damaged_effect),
        name_of(coll->shield_depleted_effect),
        name_of(coll->shield_recharging_effect));
    dump_block("regions", coll->regions, [](blam::coll::region const& r) {
        fmt::print(
            "{} flags={:#x} damage_threshold={:g} destroyed={}\n",
            r.name.str(),
            r.flags,
            r.damage_threshold,
            name_of(r.destroyed_effect));
    });
    /* Vertices are in node space; bounds help tell which node is what */
    dump_block("nodes", coll->nodes, [](blam::coll::node const& n) {
        u32   verts = 0;
        Vecf3 lo(std::numeric_limits<f32>::max());
        Vecf3 hi(-std::numeric_limits<f32>::max());
        each(g_magic, n.bsps, [&](auto const& bsp) {
            each(g_magic, bsp.vertices, [&](auto const& vert) {
                verts++;
                lo = glm::min(lo, vert.point);
                hi = glm::max(hi, vert.point);
            });
        });
        fmt::print(
            "{} region={} parent={} bsps={} verts={}",
            n.name.str(),
            static_cast<i16>(n.region),
            n.parent,
            count_of(g_magic, n.bsps),
            verts);
        if(verts)
            fmt::print(
                " node-space ({:g}, {:g}, {:g})..({:g}, {:g}, {:g})",
                lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
        fmt::print("\n");
    });
}

void dump_physics(blam::phys::header const* phys)
{
    fmt::print(
        "  [phys]\n    radius={:g} moment_scale={:g} mass={:g} "
        "center_of_mass=({:g}, {:g}, {:g}) density={:g} gravity_scale={:g}\n",
        phys->radius,
        phys->moment_scale,
        phys->mass,
        phys->center_of_mass.x,
        phys->center_of_mass.y,
        phys->center_of_mass.z,
        phys->density,
        phys->gravity_scale);
    fmt::print(
        "    ground friction={:g} depth={:g} damp_fraction={:g} "
        "normal k1={:g} k0={:g}\n",
        phys->ground_friction,
        phys->ground_depth,
        phys->ground_damp_fraction,
        phys->ground_normal_k1,
        phys->ground_normal_k0);
    fmt::print(
        "    water friction={:g} depth={:g} density={:g} air_friction={:g}\n",
        phys->water_friction,
        phys->water_depth,
        phys->water_density,
        phys->air_friction);
    fmt::print(
        "    moments xx={:g} yy={:g} zz={:g}\n",
        phys->moments.x,
        phys->moments.y,
        phys->moments.z);
    dump_block(
        "inertial_matrix_and_inverse",
        phys->inertial_matrix_and_inverse,
        [](blam::phys::inertial_matrix const& m) {
            fmt::print(
                "[{:g} {:g} {:g}] [{:g} {:g} {:g}] [{:g} {:g} {:g}]\n",
                m.m[0][0], m.m[0][1], m.m[0][2],
                m.m[1][0], m.m[1][1], m.m[1][2],
                m.m[2][0], m.m[2][1], m.m[2][2]);
        });
    dump_block(
        "powered_mass_points",
        phys->powered_mass_points,
        [](blam::phys::powered_mass_point const& p) {
            fmt::print("{} ", p.name.str());
            print_flags("flags", p.flags);
            fmt::print(
                "\n          antigrav strength={:g} offset={:g} height={:g} "
                "damp_fraction={:g} normal k1={:g} k0={:g}\n",
                p.antigrav_strength,
                p.antigrav_offset,
                p.antigrav_height,
                p.antigrav_damp_fraction,
                p.antigrav_normal_k1,
                p.antigrav_normal_k0);
        });
    f32 total = 0.f;
    dump_block(
        "mass_points",
        phys->mass_points,
        [&total](blam::phys::mass_point const& m) {
            total += m.mass;
            fmt::print(
                "{} powered={} node={} ", m.name.str(), m.powered_mass_point,
                m.model_node);
            print_flags("flags", m.flags);
            print_enum("friction", m.friction_type);
            fmt::print(
                "\n          position=({:g}, {:g}, {:g}) forward=({:g}, {:g}, "
                "{:g}) up=({:g}, {:g}, {:g}) radius={:g}\n"
                "          mass={:g} (relative {:g}) density={:g} (relative "
                "{:g}) friction parallel={:g} perpendicular={:g}\n",
                m.position.x, m.position.y, m.position.z,
                m.forward.x, m.forward.y, m.forward.z,
                m.up.x, m.up.y, m.up.z,
                m.radius,
                m.mass, m.relative_mass,
                m.density, m.relative_density,
                m.friction_parallel_scale,
                m.friction_perpendicular_scale);
        });
    fmt::print("    mass point total={:g} (body {:g})\n", total, phys->mass);
}

void dump_vehicle(blam::scn::vehicle const* vehicle)
{
    dump_unit(vehicle);

    fmt::print("  [vehi]\n    ");
    print_flags("flags", vehicle->vehicle_flags);
    print_enum("type", vehicle->vehicle_type);
    fmt::print("\n");
    print_inputs("inputs", vehicle->vehicle_inputs);
    fmt::print(
        "    speed forward={:g} reverse={:g} accel={:g} decel={:g}\n",
        vehicle->maximum_forward_speed,
        vehicle->maximum_reverse_speed,
        vehicle->speed_acceleration,
        vehicle->speed_deceleration);
    fmt::print(
        "    turn left={:g} right={:g} rate={:g} wheel_circumference={:g} "
        "blur_speed={:g}\n",
        vehicle->maximum_left_turn,
        vehicle->maximum_right_turn,
        vehicle->turn_rate,
        vehicle->wheel_circumference,
        vehicle->blur_speed);
    fmt::print(
        "    slide left={:g} right={:g} accel={:g} decel={:g}\n",
        vehicle->maximum_left_slide,
        vehicle->maximum_right_slide,
        vehicle->slide_acceleration,
        vehicle->slide_deceleration);
    fmt::print(
        "    flipping angular_velocity={:g}..{:g} fixed_gun yaw={:g} "
        "pitch={:g}\n",
        vehicle->minimum_flipping_angular_velocity,
        vehicle->maximum_flipping_angular_velocity,
        vehicle->fixed_gun_yaw,
        vehicle->fixed_gun_pitch);
    fmt::print(
        "    ai sideslip={:g} destination_radius={:g} avoidance={:g} "
        "pathfinding_radius={:g}\n",
        vehicle->ai_sideslip_distance,
        vehicle->ai_destination_radius,
        vehicle->ai_avoidance_distance,
        vehicle->ai_pathfinding_radius);
    fmt::print(
        "    ai charge_repeat={:g} strafing_abort={:g} oversteering={:g} "
        "steering_max={:g} throttle_max={:g} move_position_time={:g}\n",
        vehicle->ai_charge_repeat_timeout,
        vehicle->ai_strafing_abort_range,
        vehicle->ai_oversteering_bounds,
        vehicle->ai_steering_maximum,
        vehicle->ai_throttle_maximum,
        vehicle->ai_move_position_time);
    fmt::print("    suspension_sound={}\n", name_of(vehicle->suspension_sound));
    fmt::print("    crash_sound     ={}\n", name_of(vehicle->crash_sound));
    fmt::print("    material_effects={}\n", name_of(vehicle->material_effects));
    fmt::print("    effect          ={}\n", name_of(vehicle->effect));
}

/* ---- bitm ---- */

template<typename V>
void dump_bitm(blam::bitm::header_t const* header, std::string_view name)
{
    print_enum("  type", header->type);
    print_enum("format", header->format);
    print_enum("usage", header->usage);
    print_enum("sprite_usage", header->sprite_usage);
    print_enum("budget", header->budget);
    fmt::print(
        "sprite_spacing={} mipmaps={} import={}x{}\n",
        header->sprite_spacing,
        header->mipmap_count,
        header->import_width,
        header->import_height);

    fmt::print("  sequences={}\n", count_of(g_magic, header->sequences));
    each(g_magic, header->sequences, [](size_t i, auto const& seq) {
        fmt::print(
            "    seq {}: \"{}\" first={} count={} sprites={}\n",
            i,
            seq.name.str(),
            seq.first_bitmap,
            seq.bitmap_count,
            count_of(g_magic, seq.sprites));
        each(g_magic, seq.sprites, [](auto const& spr) {
            fmt::print(
                "      sprite: bitmap={} l={:g} r={:g} t={:g} b={:g} "
                "reg={:g}\n",
                spr.bitmap_index,
                spr.left,
                spr.right,
                spr.top,
                spr.bottom,
                spr.registration_point);
        });
    });

    auto images = header->images.data(g_magic);
    fmt::print(
        "  images={}\n", images.has_value() ? images.value().size() : 0u);
    if(!images.has_value())
        return;
    if(g_channel_stats)
        for(auto const& img : images.value())
        {
            if(img.format != blam::bitm::format_t::ARGB8 &&
               img.format != blam::bitm::format_t::XRGB8)
                continue;
            /* image_t::data() is what the engine itself uses; a hand-rolled
             * read of img.offset does not land in the same place. */
            auto data = img.data(g_raw_magic, 0);
            fmt::print(
                "    data(): {} bytes (expected {})\n",
                data.size(),
                img.isize.x * img.isize.y * 4u);
            /* Byte order is what is in question, so report per byte position;
             * Morton swizzling permutes pixels, never channels, so these are
             * exact whether or not the image is swizzled. */
            u32             lo[4] = {255, 255, 255, 255}, hi[4] = {0, 0, 0, 0};
            libc_types::u64 sum[4] = {0, 0, 0, 0};
            size_t          px     = data.size() / 4;
            for(size_t i = 0; i < px; i++)
                for(u32 c = 0; c < 4; c++)
                {
                    u32 v = data[i * 4 + c];
                    lo[c] = std::min(lo[c], v);
                    hi[c] = std::max(hi[c], v);
                    sum[c] += v;
                }
            if(!g_dump_prefix.empty())
            {
                /* Xbox stores these Morton-swizzled; linearise first or the
                 * plane images are unreadable. */
                std::vector<libc_types::u8> linear(data.size());
                auto                        view = data;
                if(static_cast<u16>(img.flags) &
                   static_cast<u16>(blam::bitm::flags_t::swizzled))
                    if(blam::swizzle::deswizzle_bytes(
                           data,
                           semantic::Span<libc_types::u8>(
                               linear.data(), linear.size()),
                           static_cast<u32>(img.isize.x),
                           static_cast<u32>(img.isize.y),
                           4u))
                        view = semantic::Span<const libc_types::u8>(
                            linear.data(), linear.size());
                auto short_name =
                    std::string(name.substr(name.find_last_of('\\') + 1));
                for(auto& ch : short_name)
                    if(ch == ' ')
                        ch = '_';
                dump_planes(
                    short_name,
                    view,
                    static_cast<u32>(img.isize.x),
                    static_cast<u32>(img.isize.y));
            }
            fmt::print("    byte stats over {} px:\n", px);
            for(u32 c = 0; c < 4; c++)
                fmt::print(
                    "      byte {}: min={:3} max={:3} mean={:6.1f}\n",
                    c,
                    lo[c],
                    hi[c],
                    px ? static_cast<double>(sum[c]) / px : 0.0);
        }
    each(g_magic, header->images, [](size_t i, auto const& img) {
        fmt::print(
            "    image {}: {}x{}x{} ", i, img.isize.x, img.isize.y, img.depth);
        print_enum("type", img.type);
        print_enum("format", img.format);
        print_enum("flags", img.flags);
        fmt::print("mips={} offset=0x{:x}\n", img.mipmaps, img.offset);
    });

    if(g_dump_png_prefix.empty())
        return;

    auto base = flatten_name(name);
    each(g_magic, header->images, [&](size_t i, auto const& img) {
        u32 const w = static_cast<u32>(img.isize.x);
        u32 const h = static_cast<u32>(img.isize.y);
        auto      label =
            images.value().size() > 1 ? fmt::format("{}_{}", base, i) : base;

        /* Cube faces are laid out differently on Xbox and PC, so go through
         * cube_face<V> rather than slicing data() by hand. */
        if(img.type == blam::bitm::type_t::tex_cube)
        {
            for(u32 face = 0; face < 6; face++)
                dump_image_png(
                    img,
                    img.template cube_face<V>(pixel_magic(img), face, 0),
                    fmt::format("{}_face{}", label, face),
                    w,
                    h);
            return;
        }
        if(img.type == blam::bitm::type_t::tex_3d)
        {
            fmt::print("      {}: 3D textures are not dumped\n", label);
            return;
        }
        dump_image_png(img, img.data(pixel_magic(img), 0), label, w, h);
    });
}

/* Each animated node's rotation (axis*angle, degrees), translation and scale per
 * frame. Overlay frames are deltas, so an aim/look grid's centre is zero */
void dump_overlay_frames(blam::antr::animation const& anim)
{
    auto frames = anim.frame_data.data(g_magic);
    if(anim.is_compressed() || !frames.has_value() || anim.frame_size <= 0)
        return;
    auto const nodes = static_cast<u32>(anim.node_count);
    std::vector<std::vector<Quatf>> rot(std::max<i32>(anim.frame_count, 0));
    std::vector<std::vector<Vecf3>> trans(rot.size());
    std::vector<std::vector<f32>>   scale(rot.size());
    for(size_t frame = 0; frame < rot.size(); frame++)
        blam::antr::sample_uncompressed(
            anim, {}, frames.value(), static_cast<u32>(frame), nodes, rot[frame], trans[frame], &scale[frame]);
    for(u32 node = 0; node < nodes; node++)
    {
        if(!anim.has_rotation(node))
            continue;
        fmt::print("      node {}:", node);
        for(i32 frame = 0; frame < anim.frame_count; frame++)
        {
            Quatf const d     = rot[frame][node];
            f32 const   angle = glm::degrees(glm::angle(d));
            Vecf3 const axis  = angle > .5f ? glm::axis(d) * angle : Vecf3(0);
            fmt::print(" [{:.0f} {:.0f} {:.0f}]", axis.x, axis.y, axis.z);
        }
        fmt::print("\n");
    }
    for(u32 node = 0; node < nodes; node++)
    {
        if(!anim.has_translation(node))
            continue;
        fmt::print("      node {} translation:", node);
        for(i32 frame = 0; frame < anim.frame_count; frame++)
        {
            auto const& t = trans[frame][node];
            fmt::print(" [{:.3f} {:.3f} {:.3f}]", t.x, t.y, t.z);
        }
        fmt::print("\n");
    }
    for(u32 node = 0; node < nodes; node++)
    {
        if(!anim.has_scale(node))
            continue;
        fmt::print("      node {} scale:", node);
        for(i32 frame = 0; frame < anim.frame_count; frame++)
            fmt::print(" {:.3f}", scale[frame][node]);
        fmt::print("\n");
    }
}

void dump_antr(blam::antr::header const* animation)
{
    fmt::print("  objects={}\n", animation->objects.count);
    fmt::print("  units={}\n", animation->units.count);
    fmt::print("  sounds={}\n", count_of(g_magic, animation->sound_refs));
    each(g_magic, animation->sound_refs, [](size_t i, auto const& ref) {
        fmt::print("    sound {}: {}\n", i, name_of(ref.sound));
    });
    auto print_bounds = [](char const* what, blam::antr::screen_bounds const& b) {
        fmt::print(
            "      {}: yaw/frame R={:.4f} L={:.4f} frames R={} L={} pitch/frame "
            "D={:.4f} U={:.4f} frames D={} U={}\n",
            what,
            b.right_yaw_per_frame,
            b.left_yaw_per_frame,
            b.right_frame_count,
            b.left_frame_count,
            b.down_pitch_per_frame,
            b.up_pitch_per_frame,
            b.down_pitch_frame_count,
            b.up_pitch_frame_count);
    };
    auto print_slots = [](auto const& refs) {
        if(refs.data(g_magic).has_error())
            return;
        fmt::print("        slots:");
        each(g_magic, refs, [](size_t i, auto const& ref) {
            if(ref.animation >= 0)
                fmt::print(" {}={}", i, ref.animation);
        });
        fmt::print("\n");
    };
    each(g_magic, animation->units, [&](size_t i, auto const& unit) {
        fmt::print("    unit {}: label={}\n", i, unit.label.str());
        print_bounds("looking", unit.looking_bounds);
        print_slots(unit.animations);
        each(g_magic, unit.weapons, [&](size_t j, auto const& weapon) {
            fmt::print("      weapon {}: name={}\n", j, weapon.name.str());
            print_bounds("aiming", weapon.aiming_bounds);
            print_slots(weapon.animations);
        });
    });
    fmt::print("  weapons={}\n", animation->weapons.count);
    fmt::print("  vehicles={}\n", animation->vehicles.count);
    each(g_magic, animation->vehicles, [&](auto const& vehicle) {
        print_bounds("steering", vehicle.steering_bounds);
        print_slots(vehicle.animations);
        each(g_magic, vehicle.suspension_animations, [](auto const& s) {
            fmt::print(
                "        suspension mass_point={} animation={} "
                "extension={:.3f} compression={:.3f}\n",
                s.mass_point_index,
                s.animation.animation,
                s.full_extension_ground_depth,
                s.full_compression_ground_depth);
        });
    });
    fmt::print(
        "  first_person_weapons={}\n", animation->first_person_weapons.count);
    each(g_magic, animation->first_person_weapons, [&](auto const& weapon) {
        print_slots(weapon.animations);
    });
    fmt::print("  devices={}\n", animation->devices.count);
    fmt::print("  unit_damages={}\n", animation->unit_damages.count);
    {
        auto clips = animation->animations.data(g_magic);
        each(g_magic, animation->unit_damages, [&](size_t i, auto const& index) {
            std::string_view name = "-";
            if(clips.has_value() && index >= 0 && static_cast<size_t>(index) < clips.value().size())
                name = clips.value()[static_cast<size_t>(index)].name.str();
            fmt::print("    unit_damage {}: animation={} {}\n", i, index, name);
        });
    }
    fmt::print("  nodes={}\n", animation->nodes.count);
    each(g_magic, animation->nodes, [](size_t i, auto const& node) {
        auto joint = magic_enum::enum_name(node.joint_flags);
        fmt::print(
            "    node {}: name={} parent={} joint={}\n",
            i,
            node.name.str(),
            node.parent,
            joint);
    });
    fmt::print("  animations={}\n", animation->animations.count);
    /* Function-driven overlays on plain objects (projectiles, scenery) */
    if(auto objects = animation->objects.data(g_magic); objects.has_value())
        for(auto const& [i, o] : stl_types::enumerate(objects.value()))
            fmt::print(
                "  object[{}] animation={} function={} controls={}\n",
                i,
                o.animation.animation,
                static_cast<u16>(o.function),
                static_cast<u16>(o.function_controls));
    each(g_magic, animation->animations, [](size_t i, auto const& anim) {
        auto anim_type = magic_enum::enum_name(anim.type);
        fmt::print(
            "    animation {}: name={} type={} frames={} loop={} key={},{} "
            "sound={}@{} feet L@{} R@{} next={} nodes={} checksum={:#010x}{}{}"
            " rot={:#x},{:#x} trans={:#x},{:#x} size={}\n",
            i,
            anim.name.str(),
            anim_type,
            anim.frame_count,
            anim.loop_frame,
            anim.key_frame,
            anim.second_key_frame,
            anim.sound_index,
            anim.sound_frame_index,
            anim.left_foot_frame_index,
            anim.right_foot_frame_index,
            anim.next_animation,
            anim.node_count,
            static_cast<u32>(anim.node_list_checksum),
            anim.is_compressed() ? " compressed" : "",
            anim.is_world_relative() ? " world-relative" : "",
            static_cast<u32>(anim.node_rot_flags[0]),
            static_cast<u32>(anim.node_rot_flags[1]),
            static_cast<u32>(anim.node_trans_flags[0]),
            static_cast<u32>(anim.node_trans_flags[1]),
            anim.frame_size);
        if(g_dump_overlay_frames)
            dump_overlay_frames(anim);
    });
}

template<typename Ver>
void dump_mode(blam::mod2::header<Ver> const* info)
{
    fmt::print("  node_list_checksum={:#010x}\n", info->node_list_checksum);
    fmt::print("  markers={}\n", count_of(g_magic, info->markers));
    each(g_magic, info->markers, [](size_t i, auto const& marker) {
        fmt::print("    marker {}: name={}\n", i, marker.name.str());
        each(g_magic, marker.instances, [](auto const& inst) {
            fmt::print(
                "      region={} permutation={} node={} pos={:g} rot={:g}\n",
                inst.region_idx,
                inst.permutation_idx,
                inst.node_idx,
                inst.position,
                inst.rotation);
        });
    });
    fmt::print("  regions={}\n", count_of(g_magic, info->regions));
    each(g_magic, info->regions, [](size_t i, auto const& region) {
        fmt::print("    region {}: name={}\n", i, region.name.str());
        each(g_magic, region.permutations, [](size_t j, auto const& perm) {
            fmt::print(
                "      permutation {}: name={} flags={:#x} lods={},{},{},{},{}\n",
                j,
                perm.name.str(),
                static_cast<u16>(perm.flags),
                perm.meshindex_lod[0],
                perm.meshindex_lod[1],
                perm.meshindex_lod[2],
                perm.meshindex_lod[3],
                perm.meshindex_lod[4]);
        });
    });
    /* shader_idx on a part indexes this list, so it is what names the shader
     * a piece of the model actually draws with. */
    fmt::print("  shaders={}\n", count_of(g_magic, info->shaders));
    each(g_magic, info->shaders, [](size_t i, auto const& shader) {
        /* tag_class_t holds a fourcc, which magic_enum cannot name. */
        u32 const  cls       = static_cast<u32>(shader.ref.class_id());
        char const fourcc[5] = {
            static_cast<char>((cls >> 24) & 0xFF),
            static_cast<char>((cls >> 16) & 0xFF),
            static_cast<char>((cls >> 8) & 0xFF),
            static_cast<char>(cls & 0xFF),
            0};
        fmt::print("    shader {}: {} [{}]\n", i, name_of(shader.ref), fourcc);
    });
    /* Per-part vertex_type: model_at() silently drops any part that is not
     * mod2_uncompressed(4) or mod2_compressed(5), so a part listed here with
     * another type is geometry the renderer never sees. */
    fmt::print("  geometries={}\n", count_of(g_magic, info->geometries));
    each(g_magic, info->geometries, [uvscale = info->uvscale](size_t gi, auto const& geom) {
        auto parts = geom.meshes(g_magic);
        fmt::print("    geometry {}: parts={}\n", gi, parts.size());
        for(auto [pi, part] : stl_types::enumerate(parts))
        {
            auto vt = blam::from_le(part.data.vertex_type);
            fmt::print(
                "      part {}: vertex_type={}{} shader_idx={}\n",
                pi,
                static_cast<unsigned>(vt),
                (vt == blam::vert::vertex_type_t::mod2_compressed_vertex ||
                 vt == blam::vert::vertex_type_t::mod2_uncompressed_vertex)
                    ? ""
                    : "  <-- DROPPED by model_at",
                static_cast<unsigned>(blam::from_le(part.data.shader_idx)));
            /* The texcoord range tells a numeric counter's digit parts apart */
            if constexpr(std::is_same_v<Ver, blam::xbox_version_t>)
            {
                auto const* tags = static_cast<blam::tag_index_t<Ver> const*>(g_tags);
                auto verts = part.data.vertex_segment(*tags, g_magic).data(g_vertex_magic);
                if(tags && verts.has_value() && !verts.value().empty())
                {
                    Vecf2 lo{1e9f, 1e9f}, hi{-1e9f, -1e9f};
                    for(auto const& v : verts.value())
                    {
                        Vecf2 const uv(v.texcoord.x / 32767.f, v.texcoord.y / 32767.f);
                        lo = glm::min(lo, uv);
                        hi = glm::max(hi, uv);
                    }
                    fmt::print("        uv u={:.3f}..{:.3f} v={:.3f}..{:.3f} verts={}\n", lo.x, hi.x, lo.y, hi.y, verts.value().size());
                    if(g_dump_meshes)
                        for(auto const& v : verts.value())
                            fmt::print(
                                "        v {:.6f} {:.6f} {:.6f} {:.6f} {:.6f}\n",
                                v.position.x,
                                v.position.y,
                                v.position.z,
                                v.texcoord.x / 32767.f * uvscale.x,
                                v.texcoord.y / 32767.f * uvscale.y);
                }
                /* One triangle strip */
                if(auto strip = part.data.index_segment(*tags).data(g_vertex_magic); g_dump_meshes && strip.has_value())
                {
                    fmt::print("        strip");
                    for(auto const& index : strip.value())
                        fmt::print(" {}", blam::from_le(index));
                    fmt::print("\n");
                }
            }
        }
    });
}

/* ---- dispatch ---- */

/* A placement may point at no palette entry at all (index -1, one such scenery
 * in b40), so every palette lookup goes through here rather than indexing. */
template<typename P>
std::string palette_entry(
    P const&                                              palette_block,
    blam::block_index<std::array<blam::tagref_t, 3>> const& index,
    blam::map_ptr const&                                  magic)
{
    auto        palette = palette_block.data(magic);
    auto const* entry   = palette.has_error() ? nullptr : index.resolve(palette.value());
    if(!entry)
        return fmt::format("[{}]", index.value());
    auto const& ref = (*entry)[0];
    return fmt::format(
        "[{}] \"{}\"", ref.tag_class_name(), ref.name.to_string(magic));
}

/* Raw view of a spawn block: the same bytes decoded three ways so a field can
 * be located by what it looks like rather than by where a struct says it is. */
void hex_words(blam::u8 const* p, size_t size, size_t stride_note = 0)
{
    (void)stride_note;
    for(size_t off = 0; off + 4 <= size; off += 4)
    {
        u8 b[4];
        std::memcpy(b, p + off, 4);
        i16 s0, s1;
        f32 f;
        u32 u;
        std::memcpy(&s0, p + off, 2);
        std::memcpy(&s1, p + off + 2, 2);
        std::memcpy(&f, p + off, 4);
        std::memcpy(&u, p + off, 4);
        fmt::print(
            "    0x{:02x}: {:02x} {:02x} {:02x} {:02x} | u32={:<11} i16={:>6},"
            "{:>6} | f32={: .6g}\n",
            off, b[0], b[1], b[2], b[3], u, s0, s1, f);
    }
}

template<typename T>
void hex_instances(
    std::string_view label, blam::reference<T> const& ref, u32 limit)
{
    if(ref.data(g_magic).has_error())
    {
        fmt::print("{}: <no data>\n", label);
        return;
    }
    fmt::print(
        "\n== {} == count={} sizeof={}\n",
        label,
        count_of(g_magic, ref),
        sizeof(T));
    each(g_magic, ref, [&](size_t i, T const& item) {
        if(i >= limit)
            return;
        fmt::print("  [{}]\n", i);
        hex_words(reinterpret_cast<blam::u8 const*>(&item), sizeof(T));
    });
}

template<typename Ver>
void dump_spawn_hex(blam::map_container<Ver> const& map)
{
    auto scn = map.scenario();
    if(!scn.has_value())
    {
        fmt::print("no scenario tag\n");
        return;
    }
    auto const* s = scn.value();
    auto const& o = s->objects;

    u32 const n = g_spawn_hex_limit;
    hex_instances("scenery", o.scenery.instances, n);
    hex_instances("bipeds", o.bipeds.instances, n);
    hex_instances("vehicles", o.vehicles.instances, n);
    hex_instances("equips", o.equips.instances, n);
    hex_instances("weapon_spawns", o.weapon_spawns.instances, n);
    hex_instances("device_groups", o.device_groups, n);
    hex_instances("machines", o.machines.instances, n);
    hex_instances("controls", o.controls.instances, n);
    hex_instances("light_fixtures", o.light_fixtures.instances, n);
    hex_instances("sound_scenery", o.sound_scenery.instances, n);
    hex_instances("player_start.locations", s->player_start.locations, n);
    hex_instances("netgame.flags", s->netgame.flags, n);
    hex_instances("netgame.equipment", s->netgame.equipment, n);
    hex_instances("trigger_volumes", s->trigger_volumes, n);
    hex_instances("editor_comments", s->editor.comments, n);
    hex_instances("cutscene_flags", s->cutscene.flags, n);
    hex_instances("cutscene_titles", s->cutscene.titles, n);
    hex_instances("cutscene_cameras", s->cutscene.camera_points, n);
}

/* The scenario never names the globals tag; it supplies where a player spawns
 * and with what, while globals supplies the unit itself. Printed together so
 * the split is visible. */
/* The AI's encounters: their squads, what each is made of and where it starts */
template<typename Ver = blam::xbox_version_t>
void dump_encounters(blam::map_container<Ver> const& map)
{
    auto scn = map.scenario();
    if(!scn.has_value())
    {
        fmt::print("no scenario tag\n");
        return;
    }
    auto const* s       = scn.value();
    auto        palette = s->ai.actor_palette.data(map.magic);
    auto const  variant = [&](i16 i) -> std::string {
        if(!palette.has_value() || i < 0 || static_cast<size_t>(i) >= palette.value().size())
            return "-";
        return std::string(name_of(palette.value()[static_cast<size_t>(i)]));
    };
    fmt::print("encounters: {}\n", s->ai.encounters.count);
    each(map.magic, s->ai.encounters, [&](u32 e, blam::scn::ai::encounter const& enc) {
        fmt::print(
            "  [{}] {} team={} flags={:#x} squads={} firing_positions={}\n",
            e,
            enc.name.str(),
            static_cast<u32>(enc.team_index),
            static_cast<u32>(enc.flags),
            enc.squads.count,
            enc.firing_positions.count);
        each(map.magic, enc.firing_positions, [&](u32 q, blam::scn::ai::firing_position const& fp) {
            fmt::print(
                "    firing position [{}] group={} at {:.1f} {:.1f} {:.1f}\n",
                q,
                static_cast<char>('A' + fp.group),
                fp.position.x,
                fp.position.y,
                fp.position.z);
        });
        each(map.magic, enc.platoons, [&](u32 q, blam::scn::ai::platoon const& pl) {
            fmt::print(
                "    platoon [{}] {} flags={:#x} attack/defend when {} of {} maneuver when {} of {}\n",
                q,
                pl.name.str(),
                static_cast<u32>(pl.flags),
                static_cast<u32>(pl.change_attacking_defending.event),
                pl.change_attacking_defending.target,
                static_cast<u32>(pl.maneuver_when.event),
                pl.maneuver_when.target);
        });
        each(map.magic, enc.squads, [&](u32 q, blam::scn::ai::squad const& squad) {
            fmt::print(
                "    squad [{}] {} actor={} count={}/{} platoon={}\n",
                q,
                squad.name.str(),
                variant(squad.actor_type),
                squad.normal_diff_count,
                squad.insane_diff_count,
                squad.platoon);
            fmt::print(
                "      states initial={} return={} flags={:#x} leader={} delay={} maneuver_to={} unk1=[{:08x}] groups atk={:x}/{:x}/{:x} def={:x}/{:x}/{:x} pursue={:x}\n",
                static_cast<int>(squad.initial_state),
                static_cast<int>(squad.return_state),
                static_cast<u32>(squad.flags),
                static_cast<u16>(squad.unique_leader),
                squad.delay_time,
                squad.maneuver_to_squad,
                fmt::join(squad.unk1, " "),
                squad.attacking,
                squad.attacking_search,
                squad.attacking_guard,
                squad.defending,
                squad.defending_search,
                squad.defending_guard,
                squad.pursuing);
            each(map.magic, squad.start_locations, [&](blam::scn::ai::squad_location const& loc) {
                fmt::print(
                    "      at {:.1f} {:.1f} {:.1f} facing={:.2f}{}\n",
                    loc.position.x,
                    loc.position.y,
                    loc.position.z,
                    loc.facing,
                    loc.actor_type >= 0 ? " actor=" + variant(loc.actor_type) : "");
            });
        });
    });
    fmt::print("command lists: {}\n", s->ai.command_lists.count);
    each(map.magic, s->ai.command_lists, [&](u32 c, blam::scn::ai::command_list const& list) {
        fmt::print("  [{}] {} flags={:#x} commands={}\n", c, list.name.str(), static_cast<u32>(list.flags), list.commands.count);
        each(map.magic, list.commands, [&](u32 i, blam::scn::ai::command_list_command const& cmd) {
            fmt::print(
                "    {} atom={} mod={} p={} {} pt={} {}\n",
                i,
                static_cast<u32>(cmd.atom_type),
                cmd.atom_modifier,
                cmd.param1,
                cmd.param2,
                cmd.point_1,
                cmd.point_2);
        });
    });
}

template<typename Ver = blam::xbox_version_t>
void dump_scenario(blam::map_container<Ver> const& map)
{
    auto scn = map.scenario();
    if(!scn.has_value())
    {
        fmt::print("no scenario tag\n");
        return;
    }
    auto const* s = scn.value();

    print_enum("scenario type", s->info.type);
    print_enum("flags", s->info.flags);
    fmt::print("\n");

    fmt::print("skyboxes: {}\n", s->info.skyboxes.count);
    each(map.magic, s->info.skyboxes, [&](blam::scn::skybox_ref const& skybox) {
        fmt::print(
            "  [{}] {}\n",
            skybox.tag_class_name(),
            skybox.name.to_string(map.magic));
    });

    // Guerilla calls this child scenarios too
    // They're marked with scnr but the tags point to globals\\globals on a lot of maps??
    // Obviously a misnomer of some sort
    fmt::print("child scenarios: {}\n", s->info.child_scenarios.count);
    each(
        map.magic,
        s->info.child_scenarios,
        [&](blam::tagref_t const& scenario) {
            fmt::print(
                "  [{}] {}\n",
                scenario.tag_class_name(),
                scenario.name.to_string(map.magic));
        });

    fmt::print("local north: {}\n", s->info.local_north);

    fmt::print("predicted resource: {}\n", s->info.predicted_resource.count);

    fmt::print("functions: {}\n", s->info.functions.count);

    fmt::print("editor comments: {}\n", s->editor.comments.count);
    // TODO: Incorrect data here
    // each(map.magic, s->editor.comments, [](blam::scn::editor_comment const&
    // comment) {
    //     fmt::print("  comment: pos={} \"{}\"\n", comment.position,
    //     comment.comment.str());
    // });

    fmt::print("object names: {}\n", s->objects.object_names.count);
    std::map<u16, std::string_view> obj_names;
    obj_names[-1] = "[undefined]";
    each(map.magic, s->objects.object_names, [&](size_t i, auto const& name) {
        fmt::print("  object_name: \"{}\"\n", name.name.str());
        obj_names[i] = name.name.str();
    });
    fmt::print("scenery: {}\n", s->objects.scenery.instances.count);
    each(
        map.magic,
        s->objects.scenery.instances,
        [&](blam::scn::scenery_spawn const& obj) {
            fmt::print("  scenery_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.scenery.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags));
        });
    fmt::print("bipeds: {}\n", s->objects.bipeds.instances.count);
    each(
        map.magic,
        s->objects.bipeds.instances,
        [&](blam::scn::biped_spawn const& biped) {
            fmt::print("  biped_spawn: obj_name={}\n", obj_names[biped.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.bipeds.palette, biped.ref, map.magic),
                biped.desired_permutation);
            fmt::print("    pos={} rot={}\n", biped.pos, biped.rot);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} biped flags={}\n",
                static_cast<u16>(biped.bsp_flags),
                flags_to_string(biped.flags),
                flags_to_string(biped.biped_flags));
        });
    fmt::print("vehicles: {}\n", s->objects.vehicles.instances.count);
    each(
        map.magic,
        s->objects.vehicles.instances,
        [&](blam::scn::vehicle_spawn const& obj) {
            fmt::print("  vehicle_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.vehicles.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    vitality={} team={} multiplayer={}\n",
                obj.vitality,
                obj.team_index,
                flags_to_string(obj.spawn_flags));
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} unit_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.biped_flags));
        });
    fmt::print("equips: {}\n", s->objects.equips.instances.count);
    each(
        map.magic,
        s->objects.equips.instances,
        [&](blam::scn::equip_spawn const& obj) {
            fmt::print("  equip_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.equips.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} equip_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.equip_flags));
        });
    fmt::print("weapon spawns: {}\n", s->objects.weapon_spawns.instances.count);
    each(
        map.magic,
        s->objects.weapon_spawns.instances,
        [&](blam::scn::weapon_spawn const& obj) {
            fmt::print("  weapon_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(
                    s->objects.weapon_spawns.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    rounds_left={} rounds_loaded={}\n",
                obj.rounds_left,
                obj.rounds_loaded);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} weapon_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.weapon_flags));
        });
    fmt::print("device groups: {}\n", s->objects.device_groups.count);
    each(
        map.magic,
        s->objects.device_groups,
        [](blam::scn::device_group const&) {
            fmt::print("  device_group: \n");
        });
    fmt::print("machines: {}\n", s->objects.machines.instances.count);
    each(
        map.magic,
        s->objects.machines.instances,
        [&](blam::scn::machine_spawn const& obj) {
            fmt::print("  machine_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.machines.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    power_group={} position_group={}\n",
                obj.power_group.index,
                obj.position_group.index);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} device_flags={} "
                "machine_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.device_flags),
                flags_to_string(obj.machine_flags));
        });
    fmt::print("controls: {}\n", s->objects.controls.instances.count);
    each(
        map.magic,
        s->objects.controls.instances,
        [&](blam::scn::control const& obj) {
            fmt::print("  control_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(s->objects.controls.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    power_group={} position_group={}\n",
                obj.power_group.index,
                obj.position_group.index);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} device_flags={} "
                "control_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.device_flags),
                flags_to_string(obj.control_flags));
        });
    fmt::print("light fixtures: {}\n", s->objects.light_fixtures.instances.count);
    each(
        map.magic,
        s->objects.light_fixtures.instances,
        [&](blam::scn::light_fixture_spawn const& obj) {
            fmt::print(
                "  light_fixture_spawn: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(
                    s->objects.light_fixtures.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    power_group={} position_group={}\n",
                obj.power_group.index,
                obj.position_group.index);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={} device_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags),
                flags_to_string(obj.device_flags));
            fmt::print(
                "    color={} intensity={} falloff_angle={} cutoff_angle={}\n",
                obj.color,
                obj.intensity,
                obj.falloff_angle,
                obj.cutoff_angle);
        });
    fmt::print("sound scenery: {}\n", s->objects.sound_scenery.instances.count);
    each(
        map.magic,
        s->objects.sound_scenery.instances,
        [&](blam::scn::sound_scenery const& obj) {
            fmt::print("  sound_scenery: obj_name={}\n", obj_names[obj.name]);
            fmt::print(
                "    palette={} permutation={}\n",
                palette_entry(
                    s->objects.sound_scenery.palette, obj.ref, map.magic),
                obj.desired_permutation);
            fmt::print("    pos={} rot={}\n", obj.pos, obj.rot);
            fmt::print(
                "    bsp_flags={:#x} spawn_flags={}\n",
                static_cast<u16>(obj.bsp_flags),
                flags_to_string(obj.flags));
        });

    fmt::print(
        "player_starting_profiles: {}\n",
        count_of(g_magic, s->player_start.profiles));
    each(g_magic, s->player_start.profiles, [](auto const& prof) {
        fmt::print(
            "  {:<16} health={:g} shield={:g}  {} ({}) / {} ({})  nades "
            "f={} "
            "p={}\n",
            prof.name.str(),
            prof.health_modifier,
            prof.shield_modifier,
            name_of(prof.primary_weapon),
            prof.rounds1_total,
            name_of(prof.secondary_weapon),
            prof.rounds2_total,
            prof.frag_grenades,
            prof.plasma_nades);
    });

    fmt::print("trigger_volumes: {}\n", count_of(g_magic, s->trigger_volumes));
    each(g_magic, s->trigger_volumes, [](size_t, auto const& volume) {
        fmt::print(
            "  {} pos={:.2f} extents={:.2f}\n", volume.name.str(), volume.position, volume.extents);
    });

    /* 380076 = 19001 nodes (PC, Xbox, CE); 655396 = 32767 nodes (MCC) */
    fmt::print(
        "script bytecode size: {} strings={} scripts={} globals={} references={} unk1={} unk2={} unk3={}\n",
        s->script.script_bytecode_size,
        s->script.script_string_segment.count,
        s->script.scripts.count,
        s->script.globals.count,
        s->script.references.count,
        s->script.unknown1.count,
        s->script.unknown2.count,
        s->script.unknown3.count);

    fmt::print(
        "player_starting_locations: {}\n",
        count_of(g_magic, s->player_start.locations));
    each(g_magic, s->player_start.locations, [](size_t i, auto const& loc) {
        if(i == 4)
            fmt::print("  ...\n");
        if(i >= 4)
            return;
        fmt::print(
            "  pos={:.2f} rot={:.2f} team={} bsp={} modes=",
            loc.pos,
            loc.rot,
            loc.team_index,
            loc.bsp_index);
        for(auto const& t : loc.types)
            fmt::print("{} ", enum_name(t));
        fmt::print("\n");
    });

    fmt::print("trigger volumes: {}\n", s->trigger_volumes.count);
    each(
        map.magic,
        s->trigger_volumes,
        [](blam::scn::trigger_volume const& vol) {
            fmt::print(
                "  trigger volume \"{:<32}\"\n    pos={} extents={}\n",
                vol.name.str(),
                vol.position,
                vol.extents);
        });

    fmt::print("recorded animations: {}\n", s->recorded_animations.count);
    each(
        map.magic,
        s->recorded_animations,
        [](blam::scn::recorded_animation const& rec) {
            fmt::print(
                "  recorded \"{:<32}\" version={}\n",
                rec.name.str(),
                rec.unit_control_data_version);
        });

    fmt::print("netgame flags: {}\n", count_of(g_magic, s->netgame.flags));
    each(
        g_magic, s->netgame.flags, [](blam::scn::multiplayer_flag const& flag) {
            fmt::print(
                "  flag type={} team={} pos={}\n",
                magic_enum::enum_name(flag.type),
                flag.team_index,
                flag.pos);
        });
    fmt::print(
        "netgame equipment: {}\n", count_of(g_magic, s->netgame.equipment));
    each(
        g_magic,
        s->netgame.equipment,
        [&](blam::scn::multiplayer_equipment const& eq) {
            fmt::print(
                "  equipment [{}] \"{}\" team={} pos={} spawn_time={} "
                "flags={}\n",
                eq.item.tag_class_name(),
                eq.item.name.to_string(map.magic),
                eq.team_idx,
                eq.pos,
                eq.spawn_time,
                flags_to_string(eq.flags));
        });

    fmt::print(
        "starting_equipment: {}\n", count_of(g_magic, s->starting_equipment));
}

/* Recorded animations store per-tick control input rather than keyframes, so
 * what is printed is the input the unit is handed, tick by tick. The tick
 * total doubles as a check on the decode: it has to come back as
 * length_of_animation. */
template<typename Ver>
void dump_recorded_animations(blam::map_container<Ver> const& map)
{
    namespace rec = blam::scn::recorded;

    auto scn = map.scenario();
    if(!scn.has_value())
    {
        fmt::print("no scenario tag\n");
        return;
    }

    auto anims = scn.value()->recorded_animations.data(g_magic);
    if(anims.has_error())
    {
        fmt::print("recorded_animations: {}\n", anims.error());
        return;
    }

    constexpr f32 to_degrees = 57.2957795f;

    fmt::print("recorded_animations: {}\n", anims.value().size());
    for(auto const& anim : anims.value())
    {
        auto name = anim.name.str();
        fmt::print(
            "\n  {:<34} codec={} ucd={} raw={} ticks={} stream={} bytes\n",
            name,
            anim.version,
            anim.unit_control_data_version,
            anim.raw_animation_data,
            anim.length_of_animation,
            anim.event_stream.size());

        auto stream = anim.stream(g_magic);
        if(stream.has_error())
        {
            fmt::print("    {}\n", stream.error());
            continue;
        }

        /* The decoded angles are checked against the direction vectors the
         * header stores beside them; they agree to a rounding unit. */
        auto const& control = stream.value().control();
        auto const  facing  = stream.value().initial_state().facing();
        auto const  dir     = facing.direction();
        fmt::print(
            "    facing={:.3f} from_angles={:.3f} "
            "yaw={:.1f}deg pitch={:.1f}deg\n",
            control.facing,
            dir,
            facing.yaw_radians() * to_degrees,
            facing.pitch_radians() * to_degrees);

        /* Summarising the input says more about a recording than a byte dump
         * would: a dropship steers constantly and never presses anything. */
        rec::playback play(stream.value());
        u32           moving   = 0;
        u16           buttons  = 0;
        u32           crouched = 0, jumped = 0;
        i32           turned   = 0;
        i16           prev_yaw = play.state().facing().yaw;
        do
        {
            auto const& in = play.state();
            if(in.movement.x != 0.f || in.movement.y != 0.f)
                moving++;
            /* Yaw wraps, so accumulate the short way round rather than
             * subtracting across the seam. */
            constexpr i32 turn = 2000;
            i32           step =
                (in.facing().yaw - prev_yaw + turn * 3 / 2) % turn - turn / 2;
            turned += step < 0 ? -step : step;
            prev_yaw = in.facing().yaw;
            buttons |= in.buttons;
            crouched += (in.buttons & rec::control_crouch) != 0;
            jumped += (in.buttons & rec::control_jump) != 0;
        } while(play.advance());

        fmt::print("    ticks decoded={}", play.tick());
        if(play.tick() != static_cast<u32>(anim.length_of_animation))
            fmt::print(" (MISMATCH, header says {})", anim.length_of_animation);
        fmt::print(
            " moving={} crouched={} jumped={} turned={:.0f}deg buttons={:#06x}",
            moving,
            crouched,
            jumped,
            turned * 360.f / rec::control_vector::units_per_turn,
            buttons);
        /* Named by hand: the flag values run past magic_enum's default
         * reflection range, so it would print nothing for most of them. */
        static constexpr std::pair<rec::control_flags_t, char const*> flags[] =
            {
                {rec::control_crouch, "crouch"},
                {rec::control_jump, "jump"},
                {rec::control_user1, "user1"},
                {rec::control_user2, "user2"},
                {rec::control_light, "light"},
                {rec::control_exact_facing, "exact_facing"},
                {rec::control_action, "action"},
                {rec::control_melee, "melee"},
                {rec::control_look_dont_turn, "look_dont_turn"},
                {rec::control_force_alert, "force_alert"},
                {rec::control_reload, "reload"},
                {rec::control_primary_trigger, "primary_trigger"},
                {rec::control_secondary_trigger, "secondary_trigger"},
                {rec::control_grenade, "grenade"},
                {rec::control_swap_weapon, "swap_weapon"},
            };
        for(auto const& [flag, name] : flags)
            if(buttons & flag)
                fmt::print(" {}", name);
        fmt::print("\n");
    }
}

/* Resolves the player's spawn unit the way the engine would: globals -> the
 * multiplayer or singleplayer information block -> a bipd tag -> its model. */
template<typename Ver>
void dump_player_biped(
    blam::map_container<Ver> const& map, blam::tag_index_view<Ver> const& index)
{
    for(blam::tag_t const& tag : index)
    {
        if(!tag.valid() || !tag.matches(blam::tag_class_t::matg))
            continue;

        auto glob = tag.template data<blam::globals::globals>(g_magic);
        if(!glob.has_value())
        {
            fmt::print("globals tag has no data\n");
            return;
        }

        auto report = [&](char const* label, blam::tagref_t const& unit) {
            auto uname = unit.to_name().to_string(g_magic);
            fmt::print(
                "{} unit: {} [{}]\n",
                label,
                uname,
                std::string_view(
                    reinterpret_cast<const char*>(&unit.tag_class), 4));

            auto it = index.find(unit);
            if(it == index.end())
            {
                fmt::print("  (biped tag not in index)\n");
                return;
            }
            auto biped = it->template data<blam::scn::biped>(g_magic);
            if(!biped.has_value())
            {
                fmt::print("  (biped tag has no data)\n");
                return;
            }
            dump_biped(biped.value());
        };

        if(auto mp = glob.value()->multiplayer.data(g_magic);
           mp.has_value() && !mp.value().empty())
            report("multiplayer", mp.value()[0].unit);
        else
            fmt::print("multiplayer unit: <none>\n");

        if(auto sp = glob.value()->player.data(g_magic);
           sp.has_value() && !sp.value().empty())
            report("singleplayer", sp.value()[0].unit);
        else
            fmt::print("singleplayer unit: <none>\n");

        if(auto fp = glob.value()->first_person.data(g_magic);
           fp.has_value() && !fp.value().empty())
            fmt::print(
                "first-person hands: {}\n",
                fp.value()[0].hands.to_name().to_string(g_magic));
        else
            fmt::print("first-person hands: <none>\n");
        return;
    }
    fmt::print("no globals tag\n");
}

/* Tags by id, for resolving raw tag ids and validating scanned tagrefs.
 * Looked up against a prebuilt map because find() throws on a malformed
 * tagref. */
template<typename Ver>
std::map<blam::tag_index<>, blam::tag_t const*> const& tags_by_id(
    blam::tag_index_view<Ver> const& index)
{
    static std::map<blam::tag_index<>, blam::tag_t const*> by_id;
    if(by_id.empty())
        for(blam::tag_t const& t : index)
            if(t.valid())
                by_id.emplace(t.tag_id, &t);
    return by_id;
}

/* Walks a tag's bytes looking for embedded tagrefs, for tags whose layout is
 * not described anywhere. A hit must carry a tag id present in the index whose
 * class agrees with the reference -- strong enough that false positives are
 * rare. */
template<typename Ver>
void scan_tagrefs(
    blam::tag_index_view<Ver> const& index, blam::tag_t const& tag)
{
    auto const& by_id = tags_by_id(index);

    auto data = tag.template data<u8>(g_magic);
    if(!data.has_value())
    {
        fmt::print("  (no data)\n");
        return;
    }
    auto const* base = data.value();

    /* Reflexives first: a tagref found by the scan usually lives inside one of
     * these blocks, and the block's position in the tag header is what names
     * the field it came from. */
    for(size_t off = 0; off + 12 <= g_scan_window; off += 4)
    {
        const u32 count =
            blam::from_le(*reinterpret_cast<const u32*>(base + off));
        const u32 ptr =
            blam::from_le(*reinterpret_cast<const u32*>(base + off + 4));
        if(count == 0 || count > 256 || ptr <= g_magic.virtual_base)
            continue;
        const size_t rel = ptr - g_magic.virtual_base;
        if(rel >= g_magic.max_size)
            continue;
        auto const* target =
            reinterpret_cast<const u8*>(g_magic.base) + rel;
        const ptrdiff_t delta = target - base;
        if(delta < 0 || delta > 0x20000)
            continue;
        fmt::print(
            "  REFLEX +0x{:03x}  count={:<3} -> +0x{:04x}\n",
            off,
            count,
            delta);
    }

    for(size_t off = 0; off + 16 <= g_scan_window; off += 4)
    {
        auto const* r = reinterpret_cast<blam::tagref_t const*>(base + off);
        if(!r->valid())
            continue;
        auto it = by_id.find(r->tag_id);
        if(it == by_id.end() || it->second->tag_class() != r->tag_class)
            continue;
        auto n = it->second->to_name().to_string(g_magic);
        if(n.empty())
            continue;
        fmt::print(
            "  +0x{:03x}  {}  {}\n",
            off,
            std::string_view(reinterpret_cast<const char*>(&r->tag_class), 4),
            n);
    }
}

/* Hex dumps of a whole struct, sized by the struct itself */
template<typename T>
void hex_dump_struct(T const* data, std::string_view label)
{
    fmt::print("= {} bytes={}\n", label, sizeof(T));
    hex_dump(gsl::span<libc_types::u8 const>(
        reinterpret_cast<libc_types::u8 const*>(data), sizeof(T)));
}

/* Dumps every element of a reflexive, then lets `children` descend into it */
template<typename T, typename Children>
void hex_dump_block(
    blam::reference<T> const& block, std::string_view label, Children&& children)
{
    if(block.data(g_magic).has_error())
    {
        fmt::print("= {} <invalid reflexive>\n", label);
        return;
    }
    each(g_magic, block, [&](size_t i, T const& element) {
        auto element_label = fmt::format("{}[{}]", label, i);
        hex_dump_struct(&element, element_label);
        children(element, element_label);
    });
}

template<typename T>
void hex_dump_block(blam::reference<T> const& block, std::string_view label)
{
    hex_dump_block(block, label, [](T const&, std::string_view) {});
}

void hex_dump_hud_background(
    blam::unit_hud_interface::background_t const& background,
    std::string_view                              label)
{
    using blam::unit_hud_interface;
    hex_dump_block(
        background.overlays,
        fmt::format("{}.overlays", label),
        [](unit_hud_interface::multitex_overlay_t const& overlay,
           std::string_view                              overlay_label) {
            hex_dump_block(
                overlay.effectors, fmt::format("{}.effectors", overlay_label));
        });
}

template<typename Ver>
void dump_tag_data(blam::tag_index_view<Ver> const& index, blam::tag_t const& tag)
{
    auto name  = tag.to_name().to_string(g_magic);
    auto klass = tag.tagclass[0].str();
    fmt::print(
        "=== [{}] {} id=0x{:x}{}\n",
        klass,
        name,
        tag.tag_id,
        tag.storage == blam::tag_storage_t::external ? " (indexed: resource map)" : "");

    auto data = tag.data<libc_types::u8 const>(g_magic);

    if(!data.has_value())
    {
        fmt::print("<no data>\n");
        return;
    }

    switch(tag.tag_class())
    {
    case blam::tag_class_t::DeLa:
    {
        fmt::print("= bytes={}\n", sizeof(blam::ui_element));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::ui_element)));
        break;
    }
    case blam::tag_class_t::Soul:
    {
        fmt::print("= bytes={}\n", sizeof(blam::ui_item_collection));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::ui_item_collection)));
        break;
    }
    case blam::tag_class_t::bipd:
    {
        fmt::print("= bytes={}\n", sizeof(blam::scn::biped));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::scn::biped)));
        break;
    }
    case blam::tag_class_t::vehi:
    {
        fmt::print("= bytes={}\n", sizeof(blam::scn::vehicle));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::scn::vehicle)));
        break;
    }
    case blam::tag_class_t::scen:
    {
        fmt::print("= bytes={}\n", sizeof(blam::scn::scenery));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::scn::scenery)));
        break;
    }
    case blam::tag_class_t::weap:
    {
        fmt::print("= bytes={}\n", sizeof(blam::scn::weapon));
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), sizeof(blam::scn::weapon)));
        break;
    }
    case blam::tag_class_t::ustr:
    {
        fmt::print("= bytes={}\n", 32);
        hex_dump(gsl::span<libc_types::u8 const>(
            data.value(), 32));
        break;
    }
    case blam::tag_class_t::vcky:
    {
        auto const* info =
            reinterpret_cast<blam::virtual_keyboard const*>(data.value());
        hex_dump_struct(info, "virtual_keyboard");
        hex_dump_block(info->virtual_keys, "virtual_keys");
        break;
    }
    case blam::tag_class_t::unhi:
    {
        using blam::unit_hud_interface;
        auto const* info =
            reinterpret_cast<unit_hud_interface const*>(data.value());
        hex_dump_struct(info, "unit_hud_interface");
        hex_dump_hud_background(info->unit_hud_background, "unit_hud_background");
        hex_dump_hud_background(
            info->shield_panel_background, "shield_panel_background");
        hex_dump_hud_background(
            info->health_panel_background, "health_panel_background");
        hex_dump_hud_background(
            info->motion_sensor_background, "motion_sensor_background");
        hex_dump_hud_background(
            info->motion_sensor_foreground, "motion_sensor_foreground");
        hex_dump_block(
            info->aux_overlays.overlays,
            "aux_overlays",
            [](unit_hud_interface::overlay_t const& overlay,
               std::string_view                     label) {
                hex_dump_hud_background(overlay, label);
            });
        hex_dump_block(info->hud_warning_sounds, "hud_warning_sounds");
        hex_dump_block(
            info->auxiliary_hud_meters,
            "auxiliary_hud_meters",
            [](unit_hud_interface::aux_hud_meter_t const& meter,
               std::string_view                           label) {
                hex_dump_hud_background(
                    meter.background, fmt::format("{}.background", label));
            });
        break;
    }
    case blam::tag_class_t::grhi:
    {
        auto const* info =
            reinterpret_cast<blam::grenade_hud_interface const*>(data.value());
        hex_dump_struct(info, "grenade_hud_interface");
        hex_dump_hud_background(
            info->grenade_hud_background, "grenade_hud_background");
        hex_dump_hud_background(
            info->total_grenades_background, "total_grenades_background");
        hex_dump_block(
            info->total_grenades_overlays.overlays, "total_grenades_overlays");
        hex_dump_block(info->warning_sounds, "warning_sounds");
        break;
    }
    case blam::tag_class_t::wphi:
    {
        using blam::weapon_hud_interface;
        auto const* info =
            reinterpret_cast<weapon_hud_interface const*>(data.value());
        hex_dump_struct(info, "weapon_hud_interface");
        hex_dump_block(
            info->screen_alignment.static_elements,
            "static_elements",
            [](weapon_hud_interface::static_element_t const& element,
               std::string_view                              label) {
                hex_dump_hud_background(
                    element.background, fmt::format("{}.background", label));
            });
        hex_dump_block(info->meter_elements, "meter_elements");
        hex_dump_block(info->number_elements, "number_elements");
        hex_dump_block(
            info->crosshairs,
            "crosshairs",
            [](weapon_hud_interface::crosshair_t const& crosshair,
               std::string_view                         label) {
                hex_dump_block(
                    crosshair.crosshair_overlays,
                    fmt::format("{}.crosshair_overlays", label));
            });
        hex_dump_block(
            info->overlay_elements,
            "overlay_elements",
            [](weapon_hud_interface::overlay_element_t const& element,
               std::string_view                               label) {
                hex_dump_block(
                    element.overlays, fmt::format("{}.overlays", label));
            });
        hex_dump_block(info->screen_effects, "screen_effects");
        break;
    }
    default:
        /* Undecoded: the first 2 KiB, enough to find a layout */
        hex_dump(gsl::span<libc_types::u8 const>(data.value(), 2048));
        break;
    }
}

template<typename Ver>
std::string describe_tag_id(
    blam::tag_index_view<Ver> const& index, blam::tag_index<> id)
{
    auto const& by_id = tags_by_id(index);
    auto        it    = by_id.find(id);
    if(it == by_id.end())
        return fmt::format("<unknown 0x{:x}>", id);
    return fmt::format(
        "[{}] {}",
        it->second->tagclass[0].str(),
        it->second->to_name().to_string(g_magic));
}

/* Every 4-byte-aligned tagref in [base, base+size) that resolves to a real
 * tag of the class it claims */
template<typename Ver>
void scan_region_tagrefs(
    blam::tag_index_view<Ver> const& index, u8 const* base, size_t size)
{
    auto const& by_id = tags_by_id(index);
    for(size_t off = 0; off + 16 <= size; off += 4)
    {
        auto const* r = reinterpret_cast<blam::tagref_t const*>(base + off);
        if(!r->valid())
            continue;
        auto it = by_id.find(r->tag_id);
        if(it == by_id.end() || it->second->tag_class() != r->tag_class)
            continue;
        fmt::print(
            "    +0x{:06x}  {}\n", off, describe_tag_id(index, r->tag_id));
    }
}

/* Prints the words of a padding run that are not zero */
template<size_t N>
void print_nonzero(char const* label, u32 const (&words)[N])
{
    bool any = false;
    for(size_t i = 0; i < N; i++)
    {
        u32 const w = blam::from_le(words[i]);
        if(w == 0)
            continue;
        if(!any)
            fmt::print("    {}:", label);
        any = true;
        f32 f;
        memcpy(&f, &w, sizeof(f));
        fmt::print(" [{}]=0x{:08x}({:g})", i, w, f);
    }
    if(any)
        fmt::print("\n");
}

/* A snd!'s pitch ranges and their permutation chains. Permutations below
 * actual_permutation_count are the ones playback may start on; each follows
 * next_permutation_idx until -1. Anything not reachable from a start is
 * listed separately so it stands out. */
template<typename Ver>
void dump_snd(blam::tag_index_view<Ver> const& index, blam::tagref_t const& ref)
{
    using namespace blam::sound;
    auto res = index.template resource<sound>(ref);
    if(!res.has_value())
    {
        fmt::print("    <sound data unavailable (sounds.map missing?)>\n");
        return;
    }
    auto const& [tag, snd, heap] = res.value();
    fmt::print("    ");
    print_enum("type", snd->type);
    print_enum("codec", snd->codec);
    print_enum("channels", snd->channels);
    print_enum("rate", snd->sample_rate);
    print_enum("flags", snd->flags);
    fmt::print(
        "gain={} distance=[{}, {}] max_play_time={}\n",
        snd->gain_modifier,
        snd->min_distance,
        snd->max_distance,
        snd->maximum_play_time);
    if(snd->promotion_sound.valid())
        fmt::print(
            "    promotion={} count={}\n",
            describe_tag_id(index, snd->promotion_sound.tag_id),
            snd->promotion_count);

    auto ranges = index.deref(*tag, snd->pitch_ranges_);
    if(!ranges.has_value())
    {
        fmt::print("    pitch ranges unreadable\n");
        return;
    }
    for(auto [ri, range] : stl_types::enumerate(ranges.value()))
    {
        auto perms = index.deref(*tag, range.permutations_);
        u32  n     = perms.has_value() ? perms.value().size() : 0;
        fmt::print(
            "    pitch_range[{}] '{}' natural={} bend=[{}, {}] "
            "actual_permutation_count={} permutations={}\n",
            ri,
            range.name.str(),
            range.natural_pitch,
            range.bend_bounds[0],
            range.bend_bounds[1],
            range.actual_permutation_count,
            n);
        if(n == 0)
            continue;
        auto const& p = perms.value();
        for(auto [pi, perm] : stl_types::enumerate(p))
            fmt::print(
                "      perm[{:>3}] '{}' next={:>3} gain={} skip={} "
                "buffer_size={} sample_size={} sample_offset={:#x} decoded={} mouth={} subtitles={}\n",
                pi,
                perm.name.str(),
                perm.next_permutation_idx,
                perm.gain,
                perm.skip_fraction,
                perm.buffer_size,
                perm.sample_size,
                perm.sample_offset,
                perm.decoded_size,
                perm.mouth_size,
                perm.subtitle_size);

        std::vector<bool> reached(n, false);
        u32 const starts = std::min<u32>(
            n, static_cast<u32>(std::max<i16>(range.actual_permutation_count, 0)));
        for(u32 s = 0; s < starts; s++)
        {
            fmt::print("      chain from {}:", s);
            i32 cur = static_cast<i32>(s);
            u32 hops = 0;
            while(cur >= 0 && static_cast<u32>(cur) < n && hops++ <= n)
            {
                fmt::print(" {}", cur);
                reached[cur] = true;
                cur = p[cur].next_permutation_idx;
            }
            if(cur == -1)
                fmt::print(" -> end\n");
            else
                fmt::print(" -> {} (bad)\n", cur);
        }
        std::string orphans;
        for(u32 i = 0; i < n; i++)
            if(!reached[i])
                orphans += fmt::format(" {}", i);
        if(!orphans.empty())
            fmt::print("      not reachable from a start:{}\n", orphans);
    }
}

template<typename Ver>
void dump_lsnd(blam::tag_index_view<Ver> const& index, blam::tag_t const& tag)
{
    using namespace blam::sound;
    auto lsnd = tag.template data<looping_sound>(g_magic);
    if(!lsnd.has_value())
        return;
    auto const* l = lsnd.value();
    fmt::print("  ");
    print_enum("flags", l->flags);
    fmt::print("zero_detail_period={}\n", l->zero_detail_sound_period);

    auto print_ref = [&](char const* role, blam::tagref_t const& ref) {
        if(!ref.valid())
            return;
        fmt::print("   {}: {}\n", role, ref.to_name().to_string(g_magic));
        dump_snd(index, ref);
    };
    if(auto tracks = index.deref(l->tracks); tracks.has_value())
        for(auto [ti, t] : stl_types::enumerate(tracks.value()))
        {
            fmt::print("  track[{}] ", ti);
            print_enum("flags", t.flags);
            fmt::print(
                "gain={} fade_in={} fade_out={}\n",
                t.gain,
                t.fade_in_duration,
                t.fade_out_duration);
            print_ref("start", t.start);
            print_ref("loop", t.loop);
            print_ref("end", t.end);
            print_ref("alternate_loop", t.alternate_loop);
            print_ref("alternate_end", t.alternate_end);
        }
    if(auto details = index.deref(l->detail_sounds); details.has_value())
        for(auto [di, d] : stl_types::enumerate(details.value()))
        {
            fmt::print(
                "  detail[{}] period=[{}, {}] gain={}\n",
                di,
                d.random_period_bounds[0],
                d.random_period_bounds[1],
                d.gain);
            print_ref("sound", d.sound);
        }
}

/* sbsp tag data is not behind the tag index entry; it is a separate region
 * that the scenario's bsp_info block points at, with its own magic. */
void dump_fog(blam::scn::fog const* fog)
{
    fmt::print(
        "    flags={:#x} max_density={} opaque_distance={} opaque_depth={} "
        "water_plane={} color={}\n",
        static_cast<u32>(fog->flags),
        fog->maximum_density,
        fog->opaque_distance,
        fog->opaque_depth,
        fog->distance_to_water_plane,
        fog->color);
    auto const& s = fog->screen;
    fmt::print(
        "    screen flags={:#x} layers={} distance={}..{} density={}..{} "
        "start={} map={} scale={} period={}\n",
        s.flags,
        s.layer_count,
        s.distance_gradient.x,
        s.distance_gradient.y,
        s.density_gradient.x,
        s.density_gradient.y,
        s.start_distance_from_plane,
        name_of(s.map),
        s.map_scale,
        s.animation_period);
    fmt::print(
        "    background_sound={} sound_environment={}\n",
        name_of(fog->background_sound),
        name_of(fog->sound_environment));
}

template<typename Ver>
void dump_sbsp(blam::tag_index_view<Ver> const& index, blam::tag_t const& tag)
{
    using namespace blam::bsp;

    auto scn = index.scenario();
    if(!scn.has_value())
    {
        fmt::print("  no scenario tag\n");
        return;
    }
    auto infos = scn.value()->bsp_info.data(index.magic());
    if(infos.has_error())
    {
        fmt::print("  scenario bsp_info unreadable\n");
        return;
    }

    for(info const& bsp : infos.value())
    {
        if(bsp.tag.tag_id != tag.tag_id)
            continue;
        auto const magic   = bsp.bsp_magic(index.magic());
        auto       maybe_h = bsp.to_header(index.magic());
        fmt::print(
            "  section file_offset=0x{:x} size=0x{:x} magic=0x{:x}\n",
            blam::from_le(bsp.offset),
            blam::from_le(bsp.size),
            blam::from_le(bsp.magic));
        if(!maybe_h.has_value())
        {
            fmt::print("  header unreadable\n");
            return;
        }
        header const& h = *maybe_h.value();

        fmt::print(
            "  lightmaps={} vehicle floor={} ceiling={}\n",
            h.lightmap_.valid() ? h.lightmap_.to_name().to_string(g_magic)
                                : sv("<none>"),
            h.vehicle_floor,
            h.vehicle_ceiling);
        print_nonzero("unknown1", h.unknown1);
        {
            auto [lo, hi] = h.world_bounds.points();
            fmt::print(
                "  world_bounds ({:g}, {:g}, {:g})..({:g}, {:g}, {:g})\n",
                lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
        }

        auto count = [](char const* label, auto const& ref) {
            fmt::print(
                "    {:<22} {}\n", label, blam::from_le(ref.count));
        };
        fmt::print("  blocks:\n");
        count("collision_materials", h.collision_materials);
        each(magic, h.collision_materials, [](auto const& material) {
            fmt::print("      {}\n", name_of(material.shader));
        });
        count("collision_header", h.collision_header);
        count("nodes", h.nodes);
        count("leaves", h.leaves);
        count("leaf_surfaces", h.leaf_surfaces);
        count("surfaces", h.surfaces);
        count("lightmaps", h.lightmaps);
        count("lens_flares", h.lens_flares);
        count("lens_flare_markers", h.lens_flare_markers);
        count("clusters", h.clusters);
        count("cluster_portals", h.cluster_portals);
        count("breakable_surfaces", h.breakables_surfaces);
        count("fog_planes", h.fog_planes);
        count("fog_regions", h.fog_regions);
        count("weather_palettes", h.weather_palettes);
        count("weather_polyhedras", h.weather_polyhedras);
        count("pathfinding_surfaces", h.pathfinding_surfaces);
        count("pathfinding_edges", h.pathfinding_edges);
        count("background_sound", h.background_sound);
        count("sound_env", h.sound_env);
        count("markers", h.markers);
        count("detail_objects", h.detail_objects);
        count("runtime_decals", h.runtime_decals);
        count("leaf_map_leaves", h.leaf_map_leaves);
        count("leaf_map_portals", h.leaf_map_portals);
        fmt::print("    cluster_data_size      {}\n", h.cluster_data_size);
        fmt::print("    sound_pas_data_size    {}\n", h.sound_pas_data_size);
        print_nonzero("padding0", h.padding0);
        print_nonzero("padding1", h.padding1);
        print_nonzero("padding2", h.padding2);
        print_nonzero("padding3", h.padding3);
        print_nonzero("padding4", h.padding4);
        print_nonzero("padding5", h.padding5);
        print_nonzero("unknown4", h.unkown4);

        auto name_of = [](blam::tagref_t const& ref) {
            return ref.valid() ? ref.to_name().to_string(g_magic)
                               : sv("<none>");
        };

        each(magic, h.lens_flares, [&](size_t i, auto const& flare) {
            fmt::print("  lens_flare[{}] {}\n", i, name_of(flare));
        });

        each(magic, h.fog_palettes, [&](size_t i, auto const& p) {
            fmt::print(
                "  fog_palette[{}] '{}' fog={} scale_function='{}'\n",
                i,
                p.name.str(),
                name_of(p.fog),
                p.fog_scale_function.str());
        });
        each(magic, h.fog_regions, [&](size_t i, auto const& r) {
            fmt::print(
                "  fog_region[{}] fog_palette={} weather_palette={}\n",
                i,
                r.fog_palette,
                r.weather_palette);
            print_nonzero("padding", r.padding);
        });
        each(magic, h.fog_planes, [&](size_t i, auto const& p) {
            fmt::print(
                "  fog_plane[{}] front_region={} material={} normal={} offset={}\n",
                i,
                p.front_region,
                p.material_type,
                p.normal,
                p.offset);
            if(auto verts = p.vertices.data(magic); verts.has_value())
            {
                Vecf3 lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
                for(auto const& v : verts.value())
                    lo = glm::min(lo, v), hi = glm::max(hi, v);
                fmt::print("    vertices={} bounds={}..{}\n", verts.value().size(), lo, hi);
            }
        });

        each(magic, h.weather_palettes, [&](size_t i, auto const& w) {
            fmt::print(
                "  weather[{}] '{}' particles={} wind={}\n",
                i,
                w.name.str(),
                name_of(w.particle_system),
                name_of(w.wind));
        });

        /* A polyhedron's centre is inside it: which side its planes face */
        each(magic, h.weather_polyhedras, [&](size_t i, auto const& poly) {
            if(poly.planes.data(magic).has_error())
                return;
            f32 lo = std::numeric_limits<f32>::max(), hi = -lo;
            each(magic, poly.planes, [&](auto const& plane) {
                f32 const side =
                    glm::dot(plane.plane, poly.sphere.center) - plane.d;
                lo = std::min(lo, side);
                hi = std::max(hi, side);
            });
            fmt::print(
                "  weather_polyhedron[{}] centre={} radius={} planes={} "
                "centre side={}..{}\n",
                i,
                poly.sphere.center,
                poly.sphere.radius,
                count_of(magic, poly.planes),
                lo,
                hi);
        });

        each(magic, h.background_sound, [&](size_t i, auto const& s) {
            /* Guerilla: 4 bytes pad, then a 32-char scale function */
            std::string_view scale(
                reinterpret_cast<char const*>(&s.padding[1]),
                strnlen(reinterpret_cast<char const*>(&s.padding[1]), 32));
            fmt::print(
                "  background_sound[{}] '{}' sound={} scale_function='{}'\n",
                i,
                s.name.str(),
                name_of(s.bg_sound),
                scale);
            print_nonzero("padding", s.padding);
        });

        each(magic, h.sound_env, [&](size_t i, auto const& s) {
            fmt::print(
                "  sound_env[{}] '{}' environment={}\n",
                i,
                s.name.str(),
                name_of(s.environment));
        });

        each(magic, h.markers, [](size_t i, auto const& m) {
            fmt::print(
                "  marker[{}] '{}' pos={}\n", i, m.name.str(), m.position);
        });

        each(magic, h.clusters, [&](size_t i, auto const& c) {
            fmt::print(
                "  cluster[{}] sky={} fog={} bg_sound={} sound_env={} "
                "weather={} transition_bsp={} subclusters={} mirrors={} "
                "portals={} predicted={}\n",
                i,
                c.sky,
                c.fog,
                c.background_sound,
                c.sound_env,
                c.weather,
                c.transition_bsp,
                blam::from_le(c.sub_clusters.count),
                blam::from_le(c.mirrors.count),
                blam::from_le(c.portals.count),
                blam::from_le(c.predicted_resources.count));
            print_nonzero("unknown1", c.unknown1);
            /* The cluster's extent, to set against the fog planes */
            auto subs = c.sub_clusters.data(magic);
            if(subs.has_value() && !subs.value().empty())
            {
                auto lo = subs.value()[0].bounds, hi = lo;
                for(auto const& sc : subs.value())
                {
                    lo.x_min = std::min(lo.x_min, sc.bounds.x_min);
                    lo.y_min = std::min(lo.y_min, sc.bounds.y_min);
                    lo.z_min = std::min(lo.z_min, sc.bounds.z_min);
                    hi.x_max = std::max(hi.x_max, sc.bounds.x_max);
                    hi.y_max = std::max(hi.y_max, sc.bounds.y_max);
                    hi.z_max = std::max(hi.z_max, sc.bounds.z_max);
                }
                fmt::print(
                    "    bounds x={}..{} y={}..{} z={}..{}\n",
                    lo.x_min, hi.x_max, lo.y_min, hi.y_max, lo.z_min, hi.z_max);
            }
            each(
                magic, c.predicted_resources, [&](predicted_resource const& r) {
                    fmt::print(
                        "    predicted {}\n", describe_tag_id(index, r.tag_id));
                });
        });

        /* Anything the struct does not describe yet still shows up here */
        fmt::print("  tagrefs anywhere in the section:\n");
        scan_region_tagrefs(
            index,
            reinterpret_cast<u8 const*>(index.magic().base) +
                blam::from_le(bsp.offset),
            blam::from_le(bsp.size));
        return;
    }
    fmt::print("  not listed in the scenario's bsp_info\n");
}

/* Every place in the map file that holds this tag's id: full tagrefs,
 * predicted resources, script node data. Each hit is attributed to the tag
 * whose data starts closest before it, which is only a guess for data that
 * lives in a shared region. */
template<typename Ver>
void find_tag_id_refs(
    blam::tag_index_view<Ver> const& index, blam::tag_t const& target)
{
    auto const* file  = reinterpret_cast<u8 const*>(g_raw_magic.base);
    size_t const size = g_raw_magic.max_size;

    struct region
    {
        size_t              start;
        blam::tag_t const*  tag;
    };
    std::vector<region> regions;
    for(blam::tag_t const& t : index)
    {
        if(!t.valid() || t.tag_class() == blam::tag_class_t::sbsp)
            continue;
        if(t.storage == blam::tag_storage_t::external)
            continue;
        auto d = t.template data<u8>(g_magic);
        if(!d.has_value())
            continue;
        auto const* p = d.value();
        if(p < file || p >= file + size)
            continue;
        regions.push_back({static_cast<size_t>(p - file), &t});
    }
    if(auto scn = index.scenario(); scn.has_value())
        each(
            index.magic(),
            scn.value()->bsp_info,
            [&](blam::bsp::info const& bsp) {
                auto it = tags_by_id(index).find(bsp.tag.tag_id);
                if(it != tags_by_id(index).end())
                    regions.push_back({blam::from_le(bsp.offset), it->second});
            });
    std::sort(regions.begin(), regions.end(), [](auto const& a, auto const& b) {
        return a.start < b.start;
    });

    u32 const id   = target.tag_id.raw;
    u32       hits = 0;
    for(size_t off = 0; off + 4 <= size; off += 4)
    {
        u32 v;
        memcpy(&v, file + off, sizeof(v));
        if(v != id)
            continue;
        /* The index entry itself */
        if(file + off == reinterpret_cast<u8 const*>(&target.tag_id))
            continue;
        hits++;

        bool full_ref = false;
        if(off >= 12)
        {
            u32 cls;
            memcpy(&cls, file + off - 12, sizeof(cls));
            full_ref = cls == static_cast<u32>(target.tag_class());
        }

        auto it = std::upper_bound(
            regions.begin(), regions.end(), off, [](size_t o, region const& r) {
                return o < r.start;
            });
        if(it == regions.begin())
        {
            fmt::print(
                "  file+0x{:08x} {} (before any tag data)\n",
                off,
                full_ref ? "tagref" : "raw id");
            continue;
        }
        --it;
        fmt::print(
            "  file+0x{:08x} {}  in [{}] {} +0x{:x}\n",
            off,
            full_ref ? "tagref" : "raw id",
            it->tag->tagclass[0].str(),
            it->tag->to_name().to_string(g_magic),
            off - it->start);
    }
    if(hits == 0)
        fmt::print("  no references\n");
}

template<typename Ver>
void dump_tag(blam::tag_index_view<Ver> const& index, blam::tag_t const& tag)
{
    using namespace blam::shader;

    auto name  = tag.to_name().to_string(g_magic);
    auto klass = tag.tagclass[0].str();
    fmt::print(
        "=== [{}] {} id=0x{:x}{}\n",
        klass,
        name,
        tag.tag_id,
        tag.storage == blam::tag_storage_t::external ? " (indexed: resource map)" : "");

    auto header_of = [&](auto* type) {
        using T   = std::remove_const_t<std::remove_pointer_t<decltype(type)>>;
        auto data = tag.template data<T>(g_magic);
        return data.has_value() ? data.value() : nullptr;
    };

    if(g_find_refs)
    {
        find_tag_id_refs(index, tag);
        return;
    }

    if(g_scan_window > 0)
    {
        scan_tagrefs(index, tag);
        return;
    }

    switch(tag.tag_class())
    {
    case blam::tag_class_t::bipd:
        if(auto* info = header_of((blam::scn::biped*)nullptr))
            dump_biped(info);
        break;
    case blam::tag_class_t::vehi:
        if(auto* info = header_of((blam::scn::vehicle*)nullptr))
            dump_vehicle(info);
        break;
    case blam::tag_class_t::phys:
        if(auto* info = header_of((blam::phys::header*)nullptr))
            dump_physics(info);
        break;
    case blam::tag_class_t::coll:
        if(auto* info = header_of((blam::coll::header*)nullptr))
            dump_collision(info);
        break;
    case blam::tag_class_t::weap:
        if(auto* info = header_of((blam::scn::weapon*)nullptr))
            dump_weapon(info);
        break;
    case blam::tag_class_t::eqip:
        if(auto* info = header_of((blam::scn::equipment*)nullptr))
            dump_equipment(info);
        break;
    case blam::tag_class_t::garb:
        if(auto* info = header_of((blam::scn::item*)nullptr))
            dump_item(info);
        break;
    case blam::tag_class_t::foot:
        if(auto* info = header_of((blam::scn::material_effects*)nullptr))
            dump_material_effects(info);
        break;
    case blam::tag_class_t::trak:
        if(auto* info = header_of((blam::scn::camera_track*)nullptr))
            dump_camera_track(info);
        break;
    case blam::tag_class_t::jpt:
        if(auto* info = header_of((blam::scn::damage_effect*)nullptr))
            dump_damage_effect(info);
        break;
    case blam::tag_class_t::unhi:
        if(auto* info = header_of((blam::unit_hud_interface*)nullptr))
            dump_unit_hud(info);
        break;
    case blam::tag_class_t::wphi:
        if(auto* info = header_of((blam::weapon_hud_interface*)nullptr))
            dump_weapon_hud(info);
        break;
    case blam::tag_class_t::grhi:
        if(auto* info = header_of((blam::grenade_hud_interface*)nullptr))
            dump_grenade_hud(info);
        break;
    case blam::tag_class_t::hud:
        if(auto* info = header_of((blam::hud_number*)nullptr))
            dump_hud_number(info);
        break;
    case blam::tag_class_t::actv:
        if(auto* info = header_of((blam::scn::actor_variant*)nullptr))
            dump_actor_variant(info);
        break;
    case blam::tag_class_t::matg:
        if(auto* info = header_of((blam::globals::globals*)nullptr))
            each(g_magic, info->multiplayer, [&](u32, blam::globals::multiplayer_information const& mp) {
                fmt::print("  multiplayer ball={:x} sounds={}\n", mp.ball.tag_id, mp.sounds.count);
                each(g_magic, mp.sounds, [&](u32 i, auto const& ref) {
                    fmt::print("    sound [{}] {}\n", i, ref.valid() ? name_of(ref) : std::string("-"));
                });
            });
        if(auto* info = header_of((blam::globals::globals*)nullptr))
            each(g_magic, info->materials, [&](u32 i, blam::globals::material const& m) {
                fmt::print(
                    "  material [{:2}] {:<22} ground friction={} k1={} k0={} depth={} damp={}\n",
                    i,
                    magic_enum::enum_name(static_cast<blam::shader::radiosity_properties::physics_material>(i)),
                    m.ground_friction_scale,
                    m.ground_friction_normal_k1_scale,
                    m.ground_friction_normal_k0_scale,
                    m.ground_depth_scale,
                    m.ground_damp_fraction_scale);
            });
        break;
    case blam::tag_class_t::hudg:
        if(auto* info = header_of((blam::hud_globals*)nullptr))
        {
            fmt::print(
                "  waypoint offsets={} multiplayer hud scale={}\n",
                info->waypoint_offsets,
                info->multiplayer_hud_scale);
            each(g_magic, info->waypoint_arrows, [&](u32 i, blam::hud_globals::waypoint_arrow_t const& arrow) {
                fmt::print(
                    "  arrow [{}] {} color={:08x} opacity={} translucency={} sequences on={} off={} occluded={} flags={:#x}\n",
                    i,
                    arrow.name.str(),
                    std::bit_cast<u32>(arrow.color),
                    arrow.opacity,
                    arrow.translucency,
                    arrow.on_screen_sequence,
                    arrow.off_screen_sequence,
                    arrow.occluded_sequence,
                    static_cast<u32>(arrow.flags));
            });
        }
        break;
    case blam::tag_class_t::actr:
        if(auto* info = header_of((blam::scn::actor*)nullptr))
        {
            auto const& seen = info->perception;
            fmt::print(
                "  vision dist={} central={:.2f} max={:.2f} peripheral={:.2f}@{} hearing={} perception combat={} guard={} noncombat={}\n",
                seen.max_vision_dist,
                static_cast<float>(seen.central_vision),
                static_cast<float>(seen.max_vision),
                static_cast<float>(seen.peripheral_vision),
                seen.peripheral_dist,
                seen.hearing_dist,
                seen.combat_perception_time,
                seen.guard_perception_time,
                seen.noncombat_perception_time);
        }
        break;
    /* The rest of what derives from obje stops at the object header */
    case blam::tag_class_t::scen:
    case blam::tag_class_t::mach:
    case blam::tag_class_t::ctrl:
    case blam::tag_class_t::lifi:
    case blam::tag_class_t::ssce:
        if(auto* info = header_of((blam::scn::object*)nullptr))
            dump_object(info);
        break;
    case blam::tag_class_t::proj:
        if(auto* info = header_of((blam::scn::projectile*)nullptr))
            dump_projectile(info);
        break;
    case blam::tag_class_t::effe:
        if(auto* info = header_of((blam::scn::effect*)nullptr))
            dump_effect(info);
        break;
    case blam::tag_class_t::part:
        if(auto* info = header_of((blam::scn::particle*)nullptr))
            dump_particle(info);
        break;
    case blam::tag_class_t::pctl:
        if(auto* info = header_of((blam::scn::particle_system*)nullptr))
            dump_particle_system(info);
        break;
    case blam::tag_class_t::cont:
        if(auto* info = header_of((blam::scn::contrail*)nullptr))
            dump_contrail(info);
        break;
    case blam::tag_class_t::ligh:
        if(auto* info = header_of((blam::scn::light*)nullptr))
            dump_light(info);
        break;
    case blam::tag_class_t::mgs2:
        if(auto* info = header_of((blam::scn::light_volume*)nullptr))
            dump_light_volume(info);
        break;
    case blam::tag_class_t::lens:
        if(auto* info = header_of((blam::scn::lens_flare*)nullptr))
            dump_lens_flare(info);
        break;
    case blam::tag_class_t::rain:
        if(auto* info = header_of((blam::scn::weather_particle_system*)nullptr))
            dump_weather(info);
        break;
    case blam::tag_class_t::pphy:
        if(auto* info = header_of((blam::scn::point_physics*)nullptr))
            dump_point_physics(info);
        break;
    case blam::tag_class_t::sotr:
        if(auto* info = header_of((shader_transparent*)nullptr))
            dump_sotr(info);
        break;
    case blam::tag_class_t::senv:
        if(auto* info = header_of((shader_env*)nullptr))
            dump_senv(info);
        break;
    case blam::tag_class_t::soso:
        if(auto* info = header_of((shader_model*)nullptr))
            dump_soso(info);
        break;
    case blam::tag_class_t::schi:
        if(auto* info = header_of((shader_chicago<Ver>*)nullptr))
        {
            dump_chicago_base(info);
            fmt::print("  maps={}\n", count_of(g_magic, info->maps));
            each(g_magic, info->maps, [](size_t i, auto const& map) {
                dump_chicago_maps(map, i);
            });
        }
        break;
    case blam::tag_class_t::scex:
        if(auto* info = header_of((shader_chicago_extended<Ver>*)nullptr))
        {
            dump_chicago_base(info);
            fmt::print(
                "  maps_4stage={}\n", count_of(g_magic, info->maps_4stage));
            each(g_magic, info->maps_4stage, [](size_t i, auto const& map) {
                dump_chicago_maps(map, i);
            });
            fmt::print(
                "  maps_2stage={}\n", count_of(g_magic, info->maps_2stage));
            each(g_magic, info->maps_2stage, [](size_t i, auto const& map) {
                dump_chicago_maps(map, i);
            });
        }
        break;
    case blam::tag_class_t::mod2:
    case blam::tag_class_t::mode:
        if(auto* info = header_of((blam::mod2::header<Ver>*)nullptr))
        {
            dump_mode(info);
            if(g_dump_bones)
                dump_bones(info);
            else
                fmt::print("  (pass --dump-bones for the bone tree)\n");
        }
        break;
    case blam::tag_class_t::DeLa:
        if(auto* info = header_of((blam::ui_element*)nullptr))
            dump_dela(info);
        break;
    case blam::tag_class_t::Soul:
        if(auto* info = header_of((blam::ui_item_collection*)nullptr))
            dump_soul(info);
        break;
    case blam::tag_class_t::ustr:
        if(auto* info = header_of((blam::ui::unicode_string_list*)nullptr))
            dump_ustr(info);
        break;
    case blam::tag_class_t::hmt:
        if(auto* info = header_of((blam::hud_message_text*)nullptr))
            dump_hmt(info);
        break;
    case blam::tag_class_t::vcky:
        if(auto* info = header_of((blam::virtual_keyboard*)nullptr))
            dump_vcky(info);
        break;
    case blam::tag_class_t::smet:
        if(auto* info = header_of((blam::shader::shader_meter*)nullptr))
            dump_smet(info);
        break;
    case blam::tag_class_t::font:
        if(auto* info = header_of((blam::font*)nullptr))
            dump_font(info, name);
        break;
    case blam::tag_class_t::bitm:
        if(auto res = index.template resource<blam::bitm::header_t>(tag.tag_id);
           res.has_value())
        {
            auto [_, header, magic] = *res;
            auto saved              = g_magic;
            g_magic                 = magic;
            dump_bitm<Ver>(header, name);
            g_magic = saved;
        }
        break;
    case blam::tag_class_t::antr:
        if(auto* info = header_of((blam::antr::header*)nullptr))
        {
            dump_antr(info);
        }
        break;
    case blam::tag_class_t::sbsp:
        dump_sbsp(index, tag);
        break;
    case blam::tag_class_t::fog:
        if(auto* info = header_of((blam::scn::fog*)nullptr))
            dump_fog(info);
        break;
    case blam::tag_class_t::lsnd:
        dump_lsnd(index, tag);
        break;
    case blam::tag_class_t::snd:
        dump_snd(index, tag.as_ref());
        break;
    default:
        fmt::print("  (no decoder for this class)\n");
        break;
    }
    fmt::print("\n");
}

/* A mirror's shader is one of the shader tag classes; anything else at that
 * offset means the layout guess is wrong. */
inline bool is_shader_class(blam::tag_class_t cls)
{
    using c = blam::tag_class_t;
    switch(cls)
    {
    case c::senv:
    case c::soso:
    case c::schi:
    case c::scex:
    case c::sotr:
    case c::swat:
    case c::sgla:
    case c::smet:
    case c::spla:
    case c::shdr:
        return true;
    default:
        return false;
    }
}

/* The cluster mirror block's internal layout is unverified -- it may carry
 * padding between the plane and the shader reference. Score candidate
 * paddings on whether the shader resolves to a real tag, the vertex count is
 * sane, and the vertices actually lie on the mirror's own plane. */
template<typename Ver>
void dump_mirrors(
    blam::map_container<Ver> const& map, blam::tag_index_view<Ver> const& index)
{
    auto scn = map.scenario();
    if(!scn.has_value())
    {
        fmt::print("no scenario tag\n");
        return;
    }

    fmt::print(
        "sizeof(cluster)={} sizeof(mirror)={} (as declared)\n",
        sizeof(blam::bsp::cluster),
        sizeof(blam::bsp::mirror));

    if(scn.value()->bsp_info.data(map.magic).has_error())
    {
        fmt::print("no bsp_info\n");
        return;
    }

    static const int kPads[]  = {0, 4, 8, 12, 16, 20, 24, 28, 32};
    const size_t     kNPads   = sizeof(kPads) / sizeof(kPads[0]);
    int              pass[16] = {};
    int              total    = 0;

    each(
        map.magic,
        scn.value()->bsp_info,
        [&](size_t bsp_idx, blam::bsp::info const& bsp) {
            auto bsp_magic = bsp.bsp_magic(map.magic);
            auto sec       = bsp.to_bsp(bsp_magic).to_header().data(
                bsp_magic, blam::single_value);
            if(sec.has_error())
                return;
            auto const& section = *sec.value();

            each(
                bsp_magic,
                section.clusters,
                [&](size_t cluster_idx, blam::bsp::cluster const& cluster) {
                    u32 const count = blam::from_le(cluster.mirrors.count);
                    if(count == 0 || count > 64)
                    {
                        if(count > 64)
                            fmt::print(
                                "bsp {} cluster {}: implausible mirror count "
                                "{}\n",
                                bsp_idx,
                                cluster_idx,
                                count);
                        return;
                    }
                    u32 const   off = blam::from_le(cluster.mirrors.offset);
                    auto const* raw = reinterpret_cast<const u8*>(
                        bsp_magic.base + off - bsp_magic.virtual_base);

                    fmt::print(
                        "bsp {} cluster {}: {} mirror(s) @ 0x{:x}\n",
                        bsp_idx,
                        cluster_idx,
                        count,
                        off);
                    total += static_cast<int>(count);

                    for(size_t p = 0; p < kNPads; p++)
                    {
                        const int    pad    = kPads[p];
                        const size_t stride = 16 + pad + 16 + 12;
                        for(u32 m = 0; m < count; m++)
                        {
                            auto const* e = raw + m * stride;
                            f32         n[4];
                            memcpy(n, e, sizeof(n));
                            const f32 len = std::sqrt(
                                n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                            if(std::fabs(len - 1.f) > 1e-3f)
                                continue;

                            auto const* sh =
                                reinterpret_cast<blam::tagref_t const*>(
                                    e + 16 + pad);
                            if(!sh->valid() || !is_shader_class(sh->class_id()))
                                continue;

                            auto const* vr =
                                reinterpret_cast<blam::bsp_reference<
                                    typing::vector_types::Vecf3> const*>(
                                    e + 16 + pad + 16);
                            const u32 vcount = blam::from_le(vr->count);
                            if(vcount < 3 || vcount > 256)
                                continue;
                            auto verts = vr->data(bsp_magic);
                            if(verts.has_error())
                                continue;

                            f32 resid = 0.f;
                            for(auto const& v : verts.value())
                                resid = std::max(
                                    resid,
                                    std::fabs(
                                        n[0] * v[0] + n[1] * v[1] +
                                        n[2] * v[2] - n[3]));
                            if(resid >= 0.05f)
                                continue;
                            pass[p]++;

                            auto name = sh->to_name().to_string(map.magic);
                            fmt::print(
                                "    [pad={}] plane=({:.4f} {:.4f} {:.4f}) "
                                "d={:.4f} "
                                "verts={} resid={:.5f}\n      shader={} ({})\n",
                                pad,
                                n[0],
                                n[1],
                                n[2],
                                n[3],
                                vcount,
                                resid,
                                name,
                                std::string_view(
                                    reinterpret_cast<const char*>(
                                        &sh->tag_class),
                                    4));
                            typing::vector_types::Vecf3 lo(verts.value()[0]),
                                hi(verts.value()[0]);
                            for(auto const& v : verts.value())
                            {
                                lo = glm::min(
                                    lo, typing::vector_types::Vecf3(v));
                                hi = glm::max(
                                    hi, typing::vector_types::Vecf3(v));
                            }
                            fmt::print(
                                "      bounds=({:.2f} {:.2f} {:.2f})..({:.2f} "
                                "{:.2f} {:.2f})\n",
                                lo.x,
                                lo.y,
                                lo.z,
                                hi.x,
                                hi.y,
                                hi.z);
                        }
                    }
                });
        });

    fmt::print("\ntotal mirrors found: {}\n", total);
    if(total == 0)
        return;
    fmt::print("layout scan (mirrors passing all checks):\n");
    for(size_t p = 0; p < kNPads; p++)
        fmt::print(
            "  pad={:2} stride={:2}  passing={}/{}\n",
            kPads[p],
            static_cast<size_t>(44 + kPads[p]),
            pass[p],
            total);
}

/* Every index entry must resolve to itself by its own id */
template<typename Ver>
void check_lookup(
    blam::map_container<Ver> const& map, blam::tag_index_view<Ver> const& index)
{
    u32 total = 0, missed = 0;
    for(auto it = index.begin(); it != index.end(); ++it)
    {
        if(!it->valid())
            continue;
        total++;
        if(index.find(it->tag_id) == it)
            continue;
        missed++;
        fmt::print(
            "miss {:5} {} 0x{:08x} {}\n",
            std::distance(index.begin(), it),
            it->tagclass[0].str(),
            it->tag_id,
            it->to_name().to_string(g_magic));
    }
    fmt::print("lookup: {}/{} resolved\n", total - missed, total);

    /* The scenario is tag 0; read as a bitmap it is refused unless the map's
     * classes cannot be trusted */
    blam::tag_index<> const scnr{index.begin()->tag_id};
    bool const as_scenario = static_cast<bool>(blam::get<blam::scn::scenario<Ver>>(map, scnr));
    bool const as_bitmap   = static_cast<bool>(blam::get<blam::bitm::header_t>(map, scnr));
    fmt::print(
        "typed get: scenario {}, as bitmap {}\n",
        as_scenario ? "read" : "refused",
        as_bitmap ? "read" : "refused");
}

template<typename Ver>
void open_map(
    std::string const& path,
    std::string const& class_filter,
    std::string const& name_filter,
    bool               list_only)
{
    Coffee::Resource map_file(platform::url::constructors::MkUrl(path));
    if(!Coffee::FileMap(map_file))
    {
        cWarning("Could not open map file: {}", path);
        std::exit(1);
    }
    auto map_ = blam::map_container<Ver>::from_bytes(map_file, Ver());
    if(map_.has_error())
    {
        cWarning("Failed to open map: {}", magic_enum::enum_name(map_.error()));
        std::exit(1);
    }
    blam::map_container<Ver>  map = std::move(map_.value());
    blam::tag_index_view<Ver> index(map);
    g_magic = map.magic;
    g_vertex_magic = map.tags->vertex_magic(map.magic);
    g_tags         = map.tags;
    /* Exactly how BitmapCache builds bitm_magic for Xbox: the map's own magic
     * with the file offset zeroed. Building one from the file start instead
     * lands on unrelated bytes. */
    g_raw_magic             = map.magic;
    g_raw_magic.virtual_base = 0;
    g_bitm_magic            = g_raw_magic;

    /* PC and Custom Edition put bitmap pixels in bitmaps.map beside the map;
     * without it every shared image reads out of bounds. Xbox has no such
     * file and wants the map's own magic, which g_bitm_magic already is. */
    Coffee::Resource bitmaps_file(
        platform::url::constructors::MkUrl(
            path.substr(0, path.find_last_of('/') + 1) + "bitmaps.map"));
    if(!g_dump_png_prefix.empty() && Coffee::FileMap(bitmaps_file))
    {
        auto bitmaps_bytes = bitmaps_file.data();
        auto bitmaps_magic = blam::map_ptr(
            semantic::Span<const blam::u8>(
                reinterpret_cast<blam::u8 const*>(bitmaps_bytes.data()),
                bitmaps_bytes.size()));
        index.add_atlas(blam::atlas_type_t::bitmaps, bitmaps_magic);
        g_bitm_magic             = bitmaps_magic;
        g_bitm_magic.virtual_base = 0;
        g_have_bitmaps_file      = true;
    }

    /* PC and Custom Edition keep sound headers' pitch ranges and samples in
     * sounds.map; Xbox stores them in the map itself. */
    Coffee::Resource sounds_file(
        platform::url::constructors::MkUrl(
            path.substr(0, path.find_last_of('/') + 1) + "sounds.map"));
    if(map.map->version == blam::version_t::xbox)
        index.add_atlas(blam::atlas_type_t::sounds, map.magic);
    else if(Coffee::FileMap(sounds_file))
    {
        auto bytes = sounds_file.data();
        index.add_atlas(
            blam::atlas_type_t::sounds,
            blam::map_ptr(semantic::Span<const blam::u8>(
                reinterpret_cast<blam::u8 const*>(bytes.data()),
                bytes.size())));
    }

    if(g_check_lookup)
    {
        check_lookup<Ver>(map, index);
        return;
    }

    if(g_dump_mirrors)
    {
        dump_mirrors<Ver>(map, index);
        return;
    }

    if(g_dump_player)
    {
        dump_player_biped<Ver>(map, index);
        return;
    }

    if(g_spawn_hex)
        dump_spawn_hex<Ver>(map);
    if(g_dump_scenario)
    {
        dump_scenario<Ver>(map);
        return;
    }
    if(g_dump_encounters)
    {
        dump_encounters<Ver>(map);
        return;
    }

    if(g_dump_recanim)
    {
        dump_recorded_animations<Ver>(map);
        return;
    }

    u32 matched = 0;
    for(blam::tag_t const& tag : index)
    {
        if(!tag.valid())
            continue;
        auto klass = tag.tagclass[0].str();
        if(!class_filter.empty() && klass != class_filter)
            continue;
        auto name = tag.to_name().to_string(g_magic);
        if(!name_filter.empty() &&
           name.find(name_filter) == std::string_view::npos)
            continue;
        matched++;
        if(list_only)
        {
            fmt::print("{}  0x{:<8x}  {}\n", klass, tag.tag_id, name);
            continue;
        }
        if(g_dump_hex)
            dump_tag_data(index, tag);
        else
            dump_tag(index, tag);
    }
    if(matched == 0)
        fmt::print("no tags matched\n");
}

} // namespace

int inspect_main()
{
    cxxopts::Options options(
        "Halo 1 Map Info", "Dump decoded tag data from a Halo .map file");
    options.add_options("Help")("h,help", "Show this help info");
    options.positional_help("[map file]");

    options.add_options("Tag selection")
        //
        ("halo-version",
         "Version of Halo: pc xbox custom trial mcc",
         cxxopts::value<std::string>())
        //
        ("c,class",
         "Only tags of this class, e.g. sotr",
         cxxopts::value<std::string>())
        //
        ("n,name",
         "Only tags whose name contains this",
         cxxopts::value<std::string>())
        //
        ("l,list", "List matching tags instead of dumping them")
        //
        ("channel-stats",
         "For 32-bit bitmaps, report min/max/mean per byte position")
        //
        ("dump-hex",
         "Dump tag data as hex")
        //
        ("dump-planes",
         "Write each byte position of 32-bit bitmaps as a PGM with this path "
         "prefix",
         cxxopts::value<std::string>())
        //
        ("dump-bitmaps",
         "Write matching bitmaps (top mip) and font glyph sheets as PNGs with "
         "this path prefix",
         cxxopts::value<std::string>())
        //
        ("dump-mirrors", "Walk BSP clusters and report their mirror blocks")
        ("dump-overlay-frames",
         "For antr animations, print each frame's node values")
        //
        ("scan-tagrefs",
         "Scan this many bytes of each tag for embedded tag references",
         cxxopts::value<int>())
        //
        ("find-refs",
         "Find every occurrence of each matching tag's id in the map file")
        //
        ("dump-player-biped",
         "Resolve the player's spawn unit and its model from globals")
        //
        ("dump-scenario",
         "Print scenario type, starting profiles and spawn locations")
        //
        ("dump-encounters",
         "Print the AI encounters, their squads and start locations")
        //
        ("dump-spawn-hex",
         "Hexdump the first few instances of each scenario spawn block")
        //
        ("spawn-hex-count",
         "How many instances of each block to hexdump",
         cxxopts::value<int>())
        //
        ("dump-bones",
         "For model tags, print the bone tree with bind-pose axes in model "
         "space")
        //
        ("dump-meshes",
         "For models, print each part's vertices (position, texcoord) and its "
         "triangle strip")
        //
        ("dump-recorded-animations",
         "Decode the scenario's recorded animations and their event streams")
        //
        ("check-lookup", "Check that every tag resolves by its own id")
        //
        ;

    auto& args      = Coffee::GetInitArgs();
    auto  arguments = options.parse(args.size(), args.data());
    if(Coffee::BaseArgParser::PerformDefaults(options, args) >= 0)
        return 0;

    if(arguments.unmatched().empty())
    {
        cWarning("Needs a map file, check --help");
        std::quick_exit(1);
    }

    std::string version =
        arguments.as_optional<std::string>("halo-version").value_or("pc");
    std::string class_filter =
        arguments.as_optional<std::string>("class").value_or("");
    std::string name_filter =
        arguments.as_optional<std::string>("name").value_or("");
    bool list_only  = arguments.count("list") > 0;
    g_dump_hex      = arguments.count("dump-hex") > 0;
    g_dump_mirrors  = arguments.count("dump-mirrors") > 0;
    g_dump_overlay_frames = arguments.count("dump-overlay-frames") > 0;
    g_find_refs     = arguments.count("find-refs") > 0;
    g_dump_player   = arguments.count("dump-player-biped") > 0;
    g_dump_scenario = arguments.count("dump-scenario") > 0;
    g_dump_encounters = arguments.count("dump-encounters") > 0;
    g_spawn_hex     = arguments.count("dump-spawn-hex") > 0;
    g_spawn_hex_limit = static_cast<u32>(
        arguments.as_optional<int>("spawn-hex-count").value_or(3));
    g_dump_bones    = arguments.count("dump-bones") > 0;
    g_dump_meshes   = arguments.count("dump-meshes") > 0;
    g_dump_recanim  = arguments.count("dump-recorded-animations") > 0;
    g_check_lookup  = arguments.count("check-lookup") > 0;
    g_scan_window   = static_cast<size_t>(
        arguments.as_optional<int>("scan-tagrefs").value_or(0));
    g_channel_stats = arguments.count("channel-stats") > 0;
    g_dump_prefix =
        arguments.as_optional<std::string>("dump-planes").value_or("");
    g_dump_png_prefix =
        arguments.as_optional<std::string>("dump-bitmaps").value_or("");
    if(!g_dump_prefix.empty())
        g_channel_stats = true;

    auto const& path = arguments.unmatched().at(0);

    if(version == "pc")
        open_map<blam::pc_version_t>(
            path, class_filter, name_filter, list_only);
    else if(version == "xbox")
        open_map<blam::xbox_version_t>(
            path, class_filter, name_filter, list_only);
    else if(version == "custom")
        open_map<blam::custom_version_t>(
            path, class_filter, name_filter, list_only);
    else if(version == "trial")
        open_map<blam::trial_version_t>(
            path, class_filter, name_filter, list_only);
    else if(version == "mcc")
        open_map<blam::mcc_version_t>(
            path, class_filter, name_filter, list_only);
    else
    {
        cWarning("Unknown halo version: {}", version);
        std::quick_exit(1);
    }

    /* quick_exit skips stdio teardown, which would drop a short dump */
    fflush(stdout);
    std::quick_exit(0);
}

COFFEE_APPLICATION_MAIN_CUSTOM(inspect_main, 0x1 | 0x2)
