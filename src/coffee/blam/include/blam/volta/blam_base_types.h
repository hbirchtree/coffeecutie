#pragma once

#include "../common/endian.h"
#include "peripherals/typing/vectors/glm_vector_types.h"
#include <peripherals/error/result.h>
#include <peripherals/libc/types.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/stl/types.h>
#include <peripherals/typing/geometry/rect.h>
#include <peripherals/typing/pixels/rgba.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <optional>

namespace blam {

using namespace libc_types;
using semantic::Span;
using std::optional;
using stl_types::result;

using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

using error_msg = std::string_view;

/*!
 * \brief Blam, at least for Halo 1, uses int16 to store bitmap sizes
 */
using bl_size_t = typing::vectors::tvector<i16, 2>;
static_assert(sizeof(bl_size_t) == 4, "bl_size_t must be 4 bytes");
/*!
 * \brief As with blam_size, int16 is standard size for Halo 1.
 */
using bl_point_t = typing::vectors::tvector<i16, 2>;
static_assert(sizeof(bl_point_t) == 4, "bl_point_t must be 4 bytes");

using bl_rect = typing::vector_types::tvec4<i16>;

/*!
 * \brief The blam_bounding_box struct
 * Stored as three min/max pairs: {x_min, x_max, y_min, y_max, z_min, z_max}.
 */
struct bounding_box
{
    f32 x_min, x_max;
    f32 y_min, y_max;
    f32 z_min, z_max;

    inline bool contains(Vecf3 const& point) const
    {
        return point.x >= x_min && point.x <= x_max && point.y >= y_min &&
               point.y <= y_max && point.z >= z_min && point.z <= z_max;
    }

    std::pair<Vecf3, Vecf3> points() const
    {
        return {{x_min, y_min, z_min}, {x_max, y_max, z_max}};
    }
};

struct bl_rotate_2
{
    f32 yaw;
    f32 pitch;
};

struct bl_rotate_3
{
    f32 yaw;
    f32 pitch;
    f32 roll;
};

static_assert(sizeof(bounding_box) == 24, "bounding_box must be 24 bytes");

/*!
 * \brief Blam maptypes. Names being obvious, the UI type does not give a
 * playable map.
 */
enum class maptype_t : i32
{
    singleplayer =
        0,           /*!< A single-player map, typically with cutscenes and AI*/
    multiplayer = 1, /*!< A multi-player map, typically with up to 16 players*/
    ui          = 2, /*!< A UI map, used only in the main menu*/
};

enum class game_difficulty_t : u16
{
    easy       = 0,
    normal     = 1,
    hard       = 2,
    impossible = 3,
};

/*!
 * \brief Possible Blam versions which we may encounter. The different formats
 * work in different ways. For instance, Xbox stores bitmaps and other data in a
 * single file while PC spreads it across "bitmaps.map" and "sounds.map". Both
 * ways are necessary for parsing to happen correctly.
 */
enum class version_t : i32
{
    xbox  = 5, /*!< The 2001 version of Halo: Combat Evolved for Xbox*/
    trial = 6, /*!< The 2004 Halo: Combat Evoled Trial for PC */
    pc    = 7, /*!< The 2004 version of Halo: Combat Evolved for PC*/
    halo2 = 8, /*!< Halo 2 for Xbox (2004) and Windows Vista (2007)*/
    mcc   = 13,

    custom_edition = 609, /*!< 2004 Halo: Combat Evolved Custom Edition for PC*/
};

using bl_rgba_t = typing::pixels::rgba_t;
static_assert(sizeof(bl_rgba_t) == 4, "bl_rgba_t must be 4 bytes");

template<size_t Size>
struct bl_string_var
{
    static constexpr size_t size = Size;

    std::array<char, Size> data{};

    template<typename Dummy = void>
    requires(Size == 4)
    inline std::string str() const
    {
        if(data.at(0) == 0)
            return {};

        auto out = std::string(data.data(), Size);
        if constexpr(tag_endian == std::endian::little)
            std::reverse(out.begin(), out.end());
        return out;
    }

    template<typename Dummy = void>
    requires(Size != 4)
    inline std::string_view str() const
    {
        /* TODO: Enforce max length of the string here */
        return std::string_view(data.data());
    }

    template<typename Dummy = void>
    requires(Size == 4)
    explicit operator u32() const
    {
        u32 const* idata = C_RCAST<u32 const*>(data.data());
        return *idata;
    }

    template<typename Dummy = void>
    requires(Size != 4)
    inline operator std::string_view() const
    {
        return str();
    }

    static std::optional<bl_string_var> from(std::string_view from)
    {
        if(from.size() > Size - 1)
            return std::nullopt;

        bl_string_var out;
        std::copy(from.begin(), from.end(), out.data.begin());
        return out;
    }
};

using bl_tag    = bl_string_var<4>;
using bl_string = bl_string_var<32>;

/*! Radians in the tag data (Guerilla shows degrees) */
using angle_t   = f32;
using bl_header = std::array<char, 4>;
using bl_footer = std::array<char, 4>;

} // namespace blam
