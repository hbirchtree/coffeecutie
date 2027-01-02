#pragma once

#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

/* No font files on the GameCube: the map's fonts draw all text */
namespace image::font {

struct text_bounds
{
    float max_width{std::numeric_limits<float>::infinity()};
    int   max_lines{0};
};

struct text_metrics
{
    float advance{0.f};
    int   width{0};
    int   height{0};
    int   origin_x{0};
    int   baseline{0};

    bool empty() const
    {
        return true;
    }
};

struct bitmap_view
{
    std::span<std::byte> pixels;
    size_t               stride{0};
};

struct typeface
{
    text_metrics measure(std::string_view, float, text_bounds const&) const
    {
        return {};
    }
    bool rasterize(std::string_view, float, bitmap_view const&, text_bounds const&) const
    {
        return false;
    }
};

} // namespace image::font
