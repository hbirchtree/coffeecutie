#pragma once

#include "../common/hud.h"
#include "geometry.h"
#include "map.h"

/* Halo 2's HUD definitions, and how they read as a hud::layout_t */
namespace blam::dimeter::hud {

using namespace blam::hud;

enum class input_source_t : u8
{
    zero                 = 0x0,
    one                  = 0x1,
    time                 = 0x2,
    global_fade          = 0x3,
    unit_shield          = 0x10,
    unit_body            = 0x11,
    unit_autoaimed       = 0x12,
    unit_no_grenades     = 0x13,
    unit_frags           = 0x14,
    unit_plasmas         = 0x15,
    unit_shield_depleted = 0x16,
    unit_zoom            = 0x17,
    unit_camouflage      = 0x18,
    parent_shield        = 0x20,
    parent_body          = 0x21,
    clip_ammo            = 0x30,
    heat                 = 0x31,
    battery              = 0x32,
    total_ammo           = 0x33,
    barrel_spin          = 0x34,
    overheated           = 0x35,
    clip_ammo_fraction   = 0x36,
    overheat_time        = 0x37,
    battery_fraction     = 0x38,
    locking_fraction     = 0x39,
};

enum class unit_states_t : u16
{
    none              = 0x0,
    always            = 0x1,
    grenade_none      = 0x2,
    grenade_frag      = 0x4,
    grenade_plasma    = 0x8,
    single_wielding   = 0x10,
    dual_wielding     = 0x20,
    unzoomed          = 0x40,
    zoomed_1          = 0x80,
    zoomed_2          = 0x100,
    grenades_disabled = 0x200,
    binoculars        = 0x400,
    motion_sensor     = 0x800,
    shield            = 0x1000,
    dervish           = 0x2000,
};
C_FLAGS(unit_states_t, u16);

enum class aim_states_t : u16
{
    none       = 0x0,
    friendly   = 0x1,
    plasma     = 0x2,
    headshot   = 0x4,
    vulnerable = 0x8,
    invincible = 0x10,
};
C_FLAGS(aim_states_t, u16);

enum class weapon_states_t : u16
{
    none           = 0x0,
    primary        = 0x1,
    secondary      = 0x2,
    backpack       = 0x4,
    age_low        = 0x8,
    clip_low       = 0x10,
    total_low      = 0x20,
    overheated     = 0x40,
    out_of_ammo    = 0x80,
    lock_available = 0x100,
    locking        = 0x200,
    locked         = 0x400,
};
C_FLAGS(weapon_states_t, u16);

enum class engine_states_t : u16
{
    none          = 0x0,
    campaign_solo = 0x1,
    campaign_coop = 0x2,
    free_for_all  = 0x4,
    team_game     = 0x8,
    leading       = 0x10,
    not_leading   = 0x20,
    timed         = 0x40,
    untimed       = 0x80,
    other_score   = 0x100,
    no_other      = 0x200,
    arming_bomb   = 0x400,
    talking       = 0x800,
};
C_FLAGS(engine_states_t, u16);

struct alignas(2) states_t
{
    unit_states_t   unit;
    aim_states_t    aim;
    weapon_states_t weapon;
    engine_states_t engine;
};

enum class widget_anchor_t : u16
{
    health_and_shield, /*!< Top right */
    weapon_hud,        /*!< Top left */
    motion_sensor,     /*!< Bottom left */
    scoreboard,        /*!< Bottom right */
    crosshair,
    lock_on_target,
};

/*! What bitmap and text widgets start with */
template<typename Flags>
struct alignas(4) widget_base_t
{
    string_id                     name;
    std::array<input_source_t, 4> inputs;
    states_t                      shown_by; /*!< Any of these */
    states_t                      hidden_by;
    i8                            age_cutoff;
    i8                            clip_cutoff;
    i8                            total_cutoff;
    i8                            unknown_0;
    widget_anchor_t               anchor;
    Flags                         flags;
};

enum class bitmap_flags_t : u16
{
    none            = 0x0,
    flip_x          = 0x1,
    flip_y          = 0x2,
    scope_mirror_x  = 0x4,
    scope_mirror_y  = 0x8,
    scope_stretched = 0x10,
};
C_FLAGS(bitmap_flags_t, u16);

enum class special_t : u16
{
    none,
    player_emblem,
    other_emblem,
    player_score,
    other_score,
    unit_shield,
    motion_sensor,
    territory,
};

/*! Three of each: a full, half and quarter screen's */
struct alignas(4) bitmap_widget_t
{
    widget_base_t<bitmap_flags_t>    base;
    tag_reference<tag_class_t::bitm> bitmap;
    tag_reference<tag_class_t::shad> shader;
    std::array<i8, 3>                sequences;
    i8                               unknown_0;
    std::array<bl_point_t, 3>        offsets;
    std::array<Vecf2, 3>             registration;
    tag_block<u8>                    effects; /*!< 0x68 each */
    special_t                        special;
    i16                              unknown_1;
};

static_assert(offsetof(widget_base_t<bitmap_flags_t>, flags) == 0x1E);
static_assert(offsetof(bitmap_widget_t, bitmap) == 0x20);
static_assert(offsetof(bitmap_widget_t, registration) == 0x40);
static_assert(sizeof(bitmap_widget_t) == 0x64);

enum class text_flags_t : u16
{
    none         = 0x0,
    number       = 0x1,
    two_digits   = 0x2,
    three_digits = 0x4,
    talking      = 0x8,
};
C_FLAGS(text_flags_t, u16);

enum class justification_t : u16
{
    left,
    center,
    right,
};

struct alignas(4) text_widget_t
{
    widget_base_t<text_flags_t>      base;
    tag_reference<tag_class_t::shad> shader;
    string_id                        string; /*!< hud_input1 to 4 for a number */
    justification_t                  justification;
    i16                              unknown_0;
    std::array<u8, 3>                fonts;
    u8                               unknown_1;
    std::array<f32, 3>               scales;
    std::array<bl_point_t, 3>        offsets;
    tag_block<u8>                    effects;
};

static_assert(offsetof(text_widget_t, string) == 0x28);
static_assert(offsetof(text_widget_t, offsets) == 0x40);
static_assert(sizeof(text_widget_t) == 0x54);

/*! new hud definition ("nhdt") */
struct alignas(4) definition_t
{
    static constexpr tag_class_t tag_class = tag_class_t::nhdt;

    tag_reference<>            unknown_0;
    tag_block<bitmap_widget_t> bitmaps;
    tag_block<text_widget_t>   texts;
    i16                        low_clip;
    i16                        low_ammo;
    f32                        low_age;
    tag_block<u8>              screen_effects; /*!< 0x50 each */
};

static_assert(offsetof(definition_t, low_clip) == 0x18);
static_assert(sizeof(definition_t) == 0x28);

namespace detail {

template<typename F>
inline condition_t each_bit(F flags, std::initializer_list<std::pair<F, condition_t>> names)
{
    condition_t out = condition_t::none;
    auto const  raw = static_cast<F>(from_le(static_cast<u16>(flags)));
    for(auto const& [bit, condition] : names)
        if((raw & bit) != F::none)
            out |= condition;
    return out;
}

inline condition_t conditions_of(states_t const& s)
{
    using enum condition_t;
    return each_bit<unit_states_t>(
               s.unit,
               {{unit_states_t::always, always},
                {unit_states_t::grenade_none, grenade_none},
                {unit_states_t::grenade_frag, grenade_0},
                {unit_states_t::grenade_plasma, grenade_1},
                {unit_states_t::single_wielding, single_wielding},
                {unit_states_t::dual_wielding, dual_wielding},
                {unit_states_t::unzoomed, unzoomed},
                {unit_states_t::zoomed_1, zoomed_1},
                {unit_states_t::zoomed_2, zoomed_2},
                {unit_states_t::shield, has_shield}}) |
           /* What the reticle rests on, but not where on it */
           each_bit<aim_states_t>(s.aim, {{aim_states_t::friendly, aimed_friend}}) |
           each_bit<weapon_states_t>(
               s.weapon,
               {{weapon_states_t::primary, in_hand},
                {weapon_states_t::secondary, in_left_hand},
                {weapon_states_t::backpack, in_backpack},
                {weapon_states_t::age_low, battery_low},
                {weapon_states_t::clip_low, loaded_low},
                {weapon_states_t::total_low, reserve_low},
                {weapon_states_t::overheated, overheated},
                {weapon_states_t::out_of_ammo, out_of_ammo}});
}

inline input_t input_of(input_source_t source)
{
    switch(source)
    {
    case input_source_t::one:
        return input_t::one;
    case input_source_t::unit_shield:
        return input_t::shield;
    case input_source_t::unit_body:
        return input_t::body;
    case input_source_t::unit_autoaimed:
        return input_t::aimed;
    case input_source_t::unit_frags:
        return input_t::grenades_0;
    case input_source_t::unit_plasmas:
        return input_t::grenades_1;
    case input_source_t::clip_ammo:
        return input_t::loaded;
    case input_source_t::clip_ammo_fraction:
        return input_t::loaded_fraction;
    case input_source_t::total_ammo:
        return input_t::reserve;
    case input_source_t::battery:
    case input_source_t::battery_fraction:
        return input_t::battery;
    case input_source_t::heat:
        return input_t::heat;
    default:
        return input_t::zero;
    }
}

inline anchor_t anchor_of(widget_anchor_t anchor)
{
    switch(static_cast<widget_anchor_t>(from_le(static_cast<u16>(anchor))))
    {
    case widget_anchor_t::health_and_shield:
        return anchor_t::top_right;
    case widget_anchor_t::weapon_hud:
        return anchor_t::top_left;
    case widget_anchor_t::motion_sensor:
        return anchor_t::bottom_left;
    case widget_anchor_t::scoreboard:
        return anchor_t::bottom_right;
    default:
        return anchor_t::center;
    }
}

/*! A HUD shader's postprocess constants: colours, blue first */
template<typename V>
inline std::vector<Vecf4> colors_of(map_container<V> const& map, tag_reference<tag_class_t::shad> const& shader)
{
    std::vector<Vecf4> out;
    if(auto const shad = map.template get<geo::shad_header_t>(shader))
        for(auto const& properties : map.span(shad->properties))
            for(auto const& c : map.span(properties.pixel_constants))
                out.push_back(Vecf4(c.b, c.g, c.r, c.a) / 255.f);
    return out;
}

template<typename Flags>
inline widget_t widget_of(widget_base_t<Flags> const& base, bl_point_t const& offset)
{
    return {
        .anchor = anchor_of(base.anchor),
        .input  = input_of(base.inputs[0]),
        .needs  = {conditions_of(base.shown_by)},
        .hides  = conditions_of(base.hidden_by),
        .offset = Vecf2(from_le(offset.x), from_le(offset.y)),
    };
}

} // namespace detail

/*!
 * \brief A definition's widgets for a whole screen. `image_of(bitmap,
 * sequence)` gives a sprite's image, or none; numbers are set in `font`.
 */
template<typename V, typename ImageOf>
inline layout_t hud_layout_of(
    definition_t const&             hud,
    map_container<V> const&         map,
    std::shared_ptr<digits_t const> font,
    ImageOf&&                       image_of)
{
    layout_t out{
        .height      = 480.f,
        .inset       = {40.f, 30.f},
        .low_loaded  = static_cast<u16>(std::max<i16>(from_le(hud.low_clip), 0)),
        .low_reserve = static_cast<u16>(std::max<i16>(from_le(hud.low_ammo), 0)),
        .low_battery = from_le(hud.low_age),
    };
    auto const stretched =
        bitmap_flags_t::scope_mirror_x | bitmap_flags_t::scope_mirror_y | bitmap_flags_t::scope_stretched;
    for(auto const& from : map.span(hud.bitmaps))
    {
        auto const flags   = static_cast<bitmap_flags_t>(from_le(static_cast<u16>(from.base.flags)));
        auto const special = static_cast<special_t>(from_le(static_cast<u16>(from.special)));
        /* TODO: scope masks, the scoreboard and the motion sensor's blips */
        if((flags & stretched) != bitmap_flags_t::none ||
           (special != special_t::none && special != special_t::unit_shield))
            continue;
        widget_t widget = detail::widget_of(from.base, from.offsets[0]);
        if(from.sequences[0] < 0 || widget.needs[0] == condition_t::none)
            continue;
        auto image = image_of(from.bitmap, from.sequences[0]);
        if(!image)
            continue;
        widget.image  = *image;
        widget.origin = Vecf2(from_le(from.registration[0].x), from_le(from.registration[0].y));
        if((flags & bitmap_flags_t::flip_x) != bitmap_flags_t::none)
            widget.flags |= widget_flags_t::flip_x;
        if((flags & bitmap_flags_t::flip_y) != bitmap_flags_t::none)
            widget.flags |= widget_flags_t::flip_y;

        /* The first constant is unused; each template orders the rest its own way */
        auto const colors   = detail::colors_of(map, from.shader);
        auto const color    = [&](size_t i) { return i < colors.size() ? Vecf4(Vecf3(colors[i]), 1.f) : Vecf4(1.f); };
        auto const shader   = map.template get<geo::shad_header_t>(from.shader);
        auto const kind     = shader ? map.name_of(shader->shader_template) : std::string_view{};
        auto const is       = [&](std::string_view name) { return kind.find(name) != std::string_view::npos; };
        if(special == special_t::unit_shield)
        {
            /* Its colours are set by the engine; the ramp is all there is */
            widget.kind      = widget_t::kind_t::meter;
            widget.input     = input_t::shield;
            widget.colors[0] = Vecf4(.29f, .58f, .87f, 1.f);
            widget.unlit     = Vecf4(.12f, .38f, .65f, .4f);
            widget.ramp      = .8f;
            widget.ramp_from = .2f;
        } else if(is("meter"))
        {
            widget.kind      = widget_t::kind_t::meter;
            widget.colors[0] = color(1);
            widget.unlit     = color(3);
            /* The art's coverage stops halfway: what is lit takes it doubled */
            widget.alpha   = 2.f;
            widget.unlit.a = .5f;
        } else if(is("gradient"))
        {
            /* Bright to dark by green, outlined by blue */
            widget.colors[0] = color(2);
            widget.colors[2] = color(1) - color(2);
            widget.colors[3] = color(5) - color(2);
        } else
        {
            widget.colors[0] = color(1);
            if(widget.input == input_t::aimed)
                widget.over_enemy = color(2);
            else if(widget.input == input_t::one)
                widget.colors[0] = color(2);
        }
        out.widgets.push_back(std::move(widget));
    }
    for(auto const& from : map.span(hud.texts))
    {
        auto const flags = static_cast<text_flags_t>(from_le(static_cast<u16>(from.base.flags)));
        if((flags & text_flags_t::number) == text_flags_t::none)
            continue;
        widget_t widget   = detail::widget_of(from.base, from.offsets[0]);
        auto const string = map.string(from.string);
        size_t const slot = string.empty() ? 0 : static_cast<size_t>(string.back() - '1');
        if(slot >= from.base.inputs.size() || widget.needs[0] == condition_t::none)
            continue;
        widget.kind      = widget_t::kind_t::number;
        widget.input     = detail::input_of(from.base.inputs[slot]);
        widget.layer     = 1;
        widget.font      = font;
        widget.digits    = (flags & text_flags_t::three_digits) != text_flags_t::none ? 3
                           : (flags & text_flags_t::two_digits) != text_flags_t::none ? 2
                                                                                      : 0;
        auto const justification = static_cast<justification_t>(from_le(static_cast<u16>(from.justification)));
        widget.origin.x          = static_cast<f32>(justification) * .5f;
        auto const colors        = detail::colors_of(map, from.shader);
        widget.colors[0]         = colors.size() > 1 ? Vecf4(Vecf3(colors[1]), 1.f) : Vecf4(1.f);
        /* The dim ones differ in this constant's alpha alone */
        if(colors.size() > 5)
            widget.alpha = std::min(colors[5].a / .6f, 1.f);
        out.widgets.push_back(std::move(widget));
    }
    out.sort();
    return out;
}

} // namespace blam::dimeter::hud

namespace blam::dimeter {
using hud::hud_layout_of;
}
