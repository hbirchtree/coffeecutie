#pragma once

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/stl/any_of.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <initializer_list>

namespace blam {

enum class mapping_function_flags_t : libc_types::u8
{
    none      = 0x0,
    has_range = 0x1, /*!< The range input picks between two curves */
    clamped   = 0x4,
    colors    = 0x30, /*!< Halo 2: either bit, between two colours, not bounds */
};
C_FLAGS(mapping_function_flags_t, libc_types::u8);

/*! Halo 2 and 3's function blob: a lower and an upper curve over an input,
 * blended by a range input, mapped into bounds or between colours. A 0x20
 * header (type, flags, output, bounds or colours), then the curves */
struct mapping_function
{
    using f32   = libc_types::f32;
    using u8    = libc_types::u8;
    using u32   = libc_types::u32;
    using Vecf4 = typing::vector_types::Vecf4;
    using flags_t = mapping_function_flags_t;

    enum class type_t : u8
    {
        identity,
        constant,
        transition,
        periodic,
        linear,
        linear_key,
        multi_linear_key,
        spline,
        multi_spline,
        exponent,
        spline2,
        keyed = 0x40, /*!< Halo 2's keyed curves, as points */
    };

    enum class shape_t : u8
    {
        linear,
        late,
        very_late,
        early,
        very_early,
        cosine,
        zero,
        one,
    };

    /*! Halo 2's types, by the keys their curves are stored with */
    enum class halo2_type_t : u8
    {
        identity     = 0,
        two_keys     = 4, /*!< Then slope and intercept */
        four_keys    = 5, /*!< Then ramps */
        spline_keys  = 6, /*!< Splines through four keys */
        spline_keys2 = 7,
    };

    static constexpr size_t header_size = 0x20;
    static constexpr size_t max_body    = 40; /*!< Floats kept past the header */

    type_t                  type{type_t::constant};
    flags_t                 flags{flags_t::none};
    u8                      colors{0}; /*!< 0: a scalar between bounds, 1-4: colours */
    f32                     lower{0.f}, upper{1.f};
    std::array<Vecf4, 4>    palette{};
    std::array<shape_t, 2>  shapes{}; /*!< Transition shapes, lower then upper */
    std::array<f32, max_body> body{};
    bool                    valid{false};

    /*! A multi-spline piece: up to `end`, a cubic in x (linear pieces have a, b zero) */
    struct segment_t
    {
        f32                end{0.f};
        std::array<f32, 4> c{}; /*!< x^3, x^2, x, 1 */
    };

    /*! Keyed curves, lower and upper: points joined straight */
    using Vecf2 = typing::vector_types::Vecf2;
    std::array<std::array<Vecf2, 4>, 2> keys{};
    std::array<u8, 2>                   key_count{};
    bool                                blend_range{false}; /*!< Halo 2 constants: the range input is the value */

    f32 keyed_curve(size_t which, f32 x) const
    {
        auto const& k = keys[which];
        auto const  n = key_count[which];
        if(n == 0)
            return 0.f;
        if(x <= k[0].x)
            return k[0].y;
        for(u8 i = 1; i < n; i++)
            if(x <= k[i].x)
            {
                f32 const span = k[i].x - k[i - 1].x;
                return span > 0.f ? k[i - 1].y + (k[i].y - k[i - 1].y) * (x - k[i - 1].x) / span : k[i].y;
            }
        return k[n - 1].y;
    }

    /*! Halo 2's blob: a 0x14 header (type, flags, bounds, colours at 4 and
     * 0x10), its types one below Halo 3's, then keys per curve */
    static mapping_function decode_halo2(semantic::Span<u8 const> data)
    {
        mapping_function out;
        if(data.size() < 0x14)
            return out;
        auto real = [&](size_t at) {
            if(at + 4 > data.size())
                return 0.f;
            std::array<u8, 4> raw;
            std::memcpy(raw.data(), data.data() + at, 4);
            if(std::endian::native != std::endian::little)
                std::reverse(raw.begin(), raw.end());
            return std::bit_cast<f32>(raw);
        };
        auto const kind  = static_cast<halo2_type_t>(data[0]);
        auto const flags = static_cast<flags_t>(data[1]);
        out.flags        = flags & flags_t::has_range;
        out.lower     = real(4);
        out.upper     = real(8);
        if((flags & flags_t::colors) != flags_t::none)
        {
            out.colors = 2;
            for(size_t i = 0; i < 2; i++)
            {
                size_t const at = i == 0 ? 4 : 16;
                out.palette[i]  = Vecf4(data[at + 2] / 255.f, data[at + 1] / 255.f, data[at] / 255.f, data[at + 3] / 255.f);
            }
        }
        out.valid = true;
        auto points = [&](size_t which, size_t at, u8 count) {
            for(u8 i = 0; i < count; i++)
                out.keys[which][i] = Vecf2(real(at + i * 8), real(at + i * 8 + 4));
            out.key_count[which] = count;
        };
        size_t const body = 0x14;
        switch(kind)
        {
        case halo2_type_t::identity:
            out.type = type_t::identity;
            break;
        case halo2_type_t::two_keys:
            out.type = type_t::keyed;
            points(0, body, 2);
            points(1, body + 6 * 4, 2);
            break;
        case halo2_type_t::four_keys:
            out.type = type_t::keyed;
            points(0, body, 4);
            points(1, body + 20 * 4, 4);
            break;
        case halo2_type_t::spline_keys:
        case halo2_type_t::spline_keys2: /* Joined straight */
            out.type = type_t::keyed;
            points(0, body, 4);
            points(1, body + 12 * 4, 4);
            break;
        default:
            /* Constants and the rest: the range input picks between the bounds */
            out.type        = type_t::constant;
            out.blend_range = true;
            break;
        }
        return out;
    }

    /*! Picked between `lo` and `hi` by the range input */
    static mapping_function between(f32 lo, f32 hi)
    {
        mapping_function out;
        out.valid       = true;
        out.blend_range = true;
        out.lower       = lo;
        out.upper       = hi;
        return out;
    }

    /*! Straight through up to four points over the input */
    static mapping_function through(std::initializer_list<Vecf2> points)
    {
        mapping_function out;
        out.valid = true;
        out.type  = type_t::keyed;
        for(auto const& point : points)
            if(out.key_count[0] < 4)
                out.keys[0][out.key_count[0]++] = point;
        return out;
    }

    /*! Picked between two colours by the range input */
    static mapping_function colors_between(Vecf4 const& a, Vecf4 const& b)
    {
        mapping_function out = between(0.f, 1.f);
        out.colors           = 2;
        out.palette[0]       = a;
        out.palette[1]       = b;
        return out;
    }

    static constexpr size_t   max_segments = 8;
    std::array<std::array<segment_t, max_segments>, 2> segments{};
    std::array<u8, 2>                                  segment_count{};

    f32 multi_spline(size_t which, f32 x) const
    {
        auto const& list  = segments[which];
        auto const  count = segment_count[which];
        if(count == 0)
            return .5f;
        size_t i = 0;
        while(i + 1 < count && x > list[i].end)
            i++;
        auto const& c = list[i].c;
        return ((c[0] * x + c[1]) * x + c[2]) * x + c[3];
    }

    /*! Decodes `data`, whose floats are `endian`; invalid when too short */
    static mapping_function decode(semantic::Span<u8 const> data, std::endian endian)
    {
        mapping_function out;
        if(data.size() < header_size)
            return out;
        auto real = [&](size_t at) {
            if(at + 4 > data.size())
                return 0.f;
            std::array<u8, 4> raw;
            std::memcpy(raw.data(), data.data() + at, 4);
            if(endian != std::endian::native)
                std::reverse(raw.begin(), raw.end());
            return std::bit_cast<f32>(raw);
        };
        out.type   = static_cast<type_t>(data[0]);
        out.flags  = static_cast<flags_t>(data[1]);
        out.colors = std::min<u8>(data[2], 4);
        out.lower  = real(4);
        out.upper  = real(8);
        /* Colours sit where the bounds would, as argb: the last at 0x10,
         * the others from 4 up */
        for(size_t i = 0; i < 4; i++)
        {
            size_t const at  = out.colors > 0 && i + 1 == out.colors ? (out.colors == 1 ? 4 : 16) : 4 + i * 4;
            auto const   pick = [&](size_t c) { return data[at + (endian == std::endian::big ? c : 3 - c)] / 255.f; };
            out.palette[i]    = Vecf4(pick(1), pick(2), pick(3), pick(0));
        }
        for(size_t i = 0; i < max_body && header_size + i * 4 + 4 <= data.size(); i++)
            out.body[i] = real(header_size + i * 4);
        if(out.type == type_t::multi_spline)
        {
            /* Per curve: a count, then pieces tagged linear, spline (cubic) or wider */
            size_t at = header_size;
            for(size_t which = 0; which < 2 && at + 4 <= data.size(); which++)
            {
                std::array<u8, 4> raw;
                std::memcpy(raw.data(), data.data() + at, 4);
                if(endian != std::endian::native)
                    std::reverse(raw.begin(), raw.end());
                u32 const count = std::bit_cast<u32>(raw);
                at += 4;
                for(u32 k = 0; k < count && at + 4 <= data.size(); k++)
                {
                    auto const   tag    = static_cast<type_t>(data[at]);
                    size_t const floats = tag == type_t::linear ? 3 : tag == type_t::spline ? 5 : 8;
                    if(k < max_segments)
                    {
                        auto& piece = out.segments[which][k];
                        piece.end   = real(at + 4);
                        if(tag == type_t::linear)
                            piece.c = {0.f, 0.f, real(at + 8), real(at + 12)};
                        else
                            piece.c = {real(at + 8), real(at + 12), real(at + 16), real(at + 20)};
                        out.segment_count[which] = static_cast<u8>(k + 1);
                    }
                    at += 4 + floats * 4;
                }
                if(!stl_types::any_flag_of(out.flags, flags_t::has_range))
                    break;
            }
        }
        if(data.size() > header_size)
            out.shapes[0] = static_cast<shape_t>(data[header_size]);
        if(data.size() > header_size + 12)
            out.shapes[1] = static_cast<shape_t>(data[header_size + 12]);
        out.valid = true;
        return out;
    }

    static f32 shape(shape_t s, f32 x)
    {
        x = std::clamp(x, 0.f, 1.f);
        switch(s)
        {
        case shape_t::late:
            return x * x;
        case shape_t::very_late:
            return x * x * x * x;
        case shape_t::early:
            return 1.f - (1.f - x) * (1.f - x);
        case shape_t::very_early:
            return 1.f - std::pow(1.f - x, 4.f);
        case shape_t::cosine:
            return .5f - .5f * std::cos(x * 3.14159265f);
        case shape_t::zero:
            return 0.f;
        case shape_t::one:
            return 1.f;
        default:
            return x;
        }
    }

    /*! One curve, 0 lower or 1 upper, at x; 0..1 for most */
    f32 curve(size_t which, f32 x) const
    {
        switch(type)
        {
        case type_t::identity:
            return x;
        case type_t::constant:
            return 0.f;
        case type_t::transition:
        {
            size_t const at = which * 3;
            return body[at + 1] + (body[at + 2] - body[at + 1]) * shape(shapes[which], x);
        }
        case type_t::linear:
        {
            size_t const at = which * 2;
            return body[at + 1] + body[at] * x;
        }
        case type_t::spline:
        {
            size_t const at = which * 4;
            return ((body[at] * x + body[at + 1]) * x + body[at + 2]) * x + body[at + 3];
        }
        case type_t::linear_key:
        {
            /* Three ramps (start, slope), each clamped, weighted onto a base */
            size_t const at  = which * 20;
            f32          out = body[at + 16];
            for(size_t k = 0; k < 3; k++)
                out += body[at + 17 + k] * std::clamp((x - body[at + 9 + k]) * body[at + 13 + k], 0.f, 1.f);
            return out;
        }
        case type_t::multi_spline:
            return multi_spline(which, x);
        case type_t::keyed:
            return keyed_curve(which, x);
        default:
            /* Periodic, exponent and multi-linear keys: their middle */
            return .5f;
        }
    }

    /*! 0..1 at input x, `range` picking between the curves */
    f32 unit(f32 x, f32 range) const
    {
        if(blend_range)
            return range;
        f32 out = curve(0, x);
        if(stl_types::any_flag_of(flags, flags_t::has_range))
            out = type == type_t::constant ? range : out + (curve(1, x) - out) * range;
        if(stl_types::any_flag_of(flags, flags_t::clamped))
            out = std::clamp(out, 0.f, 1.f);
        return out;
    }

    /*! The scalar at x */
    f32 scalar(f32 x, f32 range = 0.f) const
    {
        if(!valid)
            return 0.f;
        return lower + (upper - lower) * unit(x, range);
    }

    /*! The colour at x: along the palette for two or more colours */
    Vecf4 color(f32 x, f32 range = 0.f) const
    {
        if(!valid || colors == 0)
            return Vecf4(1.f);
        if(colors == 1)
            return palette[0];
        f32 const    t    = std::clamp(unit(x, range), 0.f, 1.f) * static_cast<f32>(colors - 1);
        size_t const from = std::min(static_cast<size_t>(t), static_cast<size_t>(colors - 2));
        f32 const    mix  = t - static_cast<f32>(from);
        return palette[from] + (palette[from + 1] - palette[from]) * mix;
    }
};

} // namespace blam
