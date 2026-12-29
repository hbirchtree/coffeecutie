#pragma once

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

/* What Halo 2 and 3 draw a HUD from: widgets shown by the player's state.
 * Each game's hud_layout_of() fills one */
namespace blam::hud {

using libc_types::f32;
using libc_types::i32;
using libc_types::u16;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf4;

/*! What can be true of the player, their weapon and their target */
enum class condition_t : u32
{
    none            = 0x0,
    always          = 0x1,
    unzoomed        = 0x2,
    zoomed_1        = 0x4,
    zoomed_2        = 0x8,
    single_wielding = 0x10,
    dual_wielding   = 0x20,
    in_hand         = 0x40, /*!< The weapon whose HUD it is */
    in_left_hand    = 0x80,
    in_backpack     = 0x100,
    grenade_none    = 0x200, /*!< Nothing to throw */
    grenade_0       = 0x400, /*!< The type chosen */
    grenade_1       = 0x800,
    grenade_2       = 0x1000,
    grenade_3       = 0x2000,
    out_of_type_0   = 0x4000,
    out_of_type_1   = 0x8000,
    out_of_type_2   = 0x10000,
    out_of_type_3   = 0x20000,
    aimed_friend    = 0x40000,
    aimed_enemy     = 0x80000,
    loaded_low      = 0x100000,
    loaded_empty    = 0x200000,
    reserve_low     = 0x400000,
    reserve_empty   = 0x800000,
    out_of_ammo     = 0x1000000,
    battery_low     = 0x2000000,
    battery_empty   = 0x4000000,
    overheated      = 0x8000000,
    shield_low      = 0x10000000,
    shield_empty    = 0x20000000,
    has_shield      = 0x40000000,
    never           = 0x80000000, /*!< States nothing here enters */
};
C_FLAGS(condition_t, u32);

/*! A type's bit, from its first's */
constexpr condition_t of_type(condition_t first, u32 type)
{
    return type < 4 ? static_cast<condition_t>(static_cast<u32>(first) << type) : condition_t::none;
}

/*! Any of `mask` is set */
constexpr bool holds(condition_t state, condition_t mask)
{
    return (state & mask) != condition_t::none;
}

enum class input_t : u8
{
    zero,
    one,
    shield,
    body,
    aimed,
    loaded, /*!< Rounds */
    loaded_fraction,
    reserve, /*!< Rounds */
    battery, /*!< Left of it, 0 to 1 */
    heat,
    grenades_0,
    grenades_1,
    grenades_2,
    grenades_3,
    count,
};

enum class anchor_t : u8
{
    top_left,
    top_right,
    bottom_left,
    bottom_right,
    center,
    top_center,
    bottom_center,
    grenade_0, /*!< Beside each other, those carried */
    grenade_1,
    grenade_2,
    grenade_3,
};

enum class widget_flags_t : u8
{
    none     = 0x0,
    flip_x   = 0x1,
    flip_y   = 0x2,
    mirrored = 0x4, /*!< Drawn again mirrored about its anchor */
};
C_FLAGS(widget_flags_t, u8);

/*! An image as the HUD draws it: a rectangle of one of the layouts' images */
struct image_t
{
    i32   index{-1};
    Vecf4 uv{0.f, 0.f, 1.f, 1.f}; /*!< left, top, right, bottom */
    Vecf2 size{0.f};              /*!< Texels */
};

/*! Opacity over milliseconds, looping */
struct fade_t
{
    std::vector<std::pair<f32, f32>> keys;

    f32 at(f32 seconds) const
    {
        if(keys.empty())
            return 1.f;
        f32 const length = keys.back().first;
        f32 const t      = length > 0.f ? std::fmod(seconds * 1000.f, length) : 0.f;
        for(size_t i = 1; i < keys.size(); i++)
            if(t <= keys[i].first)
            {
                auto const [t0, v0] = keys[i - 1];
                auto const [t1, v1] = keys[i];
                return t1 > t0 ? v0 + (v1 - v0) * (t - t0) / (t1 - t0) : v1;
            }
        return keys.back().second;
    }
};

/*! A font's digits, for numbers */
struct digits_t
{
    struct digit_t
    {
        image_t image; /*!< Coverage in alpha */
        Vecf2   bearing{0.f}; /*!< Of its top left from the pen, y down from the line's top */
        f32     advance{0.f};
    };
    std::array<digit_t, 10> digits;
    f32                     height{0.f}; /*!< Of the line */
};

struct widget_t
{
    enum class kind_t : u8
    {
        image,
        meter,  /*!< Lit where the texel's ramp is under the input */
        number,
    };

    kind_t         kind{kind_t::image};
    widget_flags_t flags{widget_flags_t::none};
    anchor_t       anchor{anchor_t::center};
    input_t        input{input_t::zero};
    u8             layer{0};  /*!< Higher over lower */
    u8             digits{0}; /*!< At least as many */

    /*! Shown when one of each holds, and none of `hides` */
    std::vector<condition_t> needs;
    condition_t              hides{condition_t::none};

    Vecf2 offset{0.f}; /*!< From the anchor, y down */
    Vecf2 origin{0.f}; /*!< The point of it put there, 0 to 1 */
    Vecf2 scale{1.f};
    /*! Numbers: null without the game's fonts */
    std::shared_ptr<digits_t const> font;

    image_t image;
    /*! A texel's colour is the first, plus the others by its red, green and
     * blue; its alpha is its coverage */
    std::array<Vecf4, 4> colors{};
    /*! In place of the first over an enemy, a friend */
    std::optional<Vecf4> over_enemy;
    std::optional<Vecf4> over_friend;
    /*! Meters: the unlit part, and what the input is worth on the ramp */
    Vecf4 unlit{0.f};
    f32   ramp{1.f};
    f32   ramp_from{0.f}; /*!< Where the ramp starts */

    f32         alpha{1.f};
    condition_t flashes{condition_t::none}; /*!< When it takes `flash` instead of `alpha` */
    fade_t      flash;
};

/*! A tag's widgets, back to front */
struct layout_t
{
    std::vector<widget_t> widgets;
    f32                   height{480.f}; /*!< Of the view, in the widgets' units */
    Vecf2                 inset{0.f};    /*!< Corners keep this far in */
    u16                   low_loaded{0};
    u16                   low_reserve{0};
    f32                   low_battery{0.f};

    void sort()
    {
        std::stable_sort(
            widgets.begin(), widgets.end(), [](auto const& a, auto const& b) { return a.layer < b.layer; });
    }
};

struct state_t
{
    condition_t                                             is{condition_t::always};
    std::array<f32, static_cast<size_t>(input_t::count)> values{};

    f32& operator[](input_t input)
    {
        return values[static_cast<size_t>(input)];
    }
    f32 operator[](input_t input) const
    {
        return values[static_cast<size_t>(input)];
    }
};

inline bool shown(widget_t const& widget, state_t const& state)
{
    return !holds(state.is, widget.hides) &&
           std::all_of(widget.needs.begin(), widget.needs.end(), [&](condition_t any) { return holds(state.is, any); });
}

} // namespace blam::hud
