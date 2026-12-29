#pragma once

#include "../common/hud.h"
#include "font.h"
#include "map.h"

#include <initializer_list>

/* Halo 3's HUD definitions, and how they read as a hud::layout_t */
namespace blam::elegy::hud {

using namespace blam::hud;

enum class skin_states_t : u16
{
    none    = 0x0,
    spartan = 0x1,
    elite   = 0x2,
    monitor = 0x4,
};
C_FLAGS(skin_states_t, u16);

enum class window_states_t : u16
{
    none          = 0x0,
    hd_full       = 0x1,
    hd_half       = 0x2,
    sd_wide_full  = 0x4,
    sd_full       = 0x8,
    hd_quarter    = 0x10,
    sd_half       = 0x20,
    sd_wide_quarter = 0x40,
    sd_quarter    = 0x80,
};
C_FLAGS(window_states_t, u16);

enum class zoom_states_t : u16
{
    none     = 0x0,
    unzoomed = 0x1,
    zoomed_1 = 0x2,
    zoomed_2 = 0x4,
};
C_FLAGS(zoom_states_t, u16);

enum class armed_states_t : u16
{
    none            = 0x0,
    unarmed         = 0x1,
    single_wielding = 0x2,
    dual_wielding   = 0x4,
    support_weapon  = 0x8,
};
C_FLAGS(armed_states_t, u16);

enum class unit_states_t : u16
{
    none                   = 0x0,
    motion_sensor          = 0x1,
    no_motion_sensor       = 0x2,
    frag_selected          = 0x4,
    plasma_selected        = 0x8,
    spike_selected         = 0x10,
    firebomb_selected      = 0x20,
    binoculars             = 0x40,
    no_binoculars          = 0x80,
    first_person           = 0x100,
    third_person           = 0x200,
    talking                = 0x400,
    broadcasting           = 0x800,
    overshield_2           = 0x1000,
    overshield_3           = 0x2000,
    overshield_4           = 0x4000,
    shield                 = 0x8000,
};
C_FLAGS(unit_states_t, u16);

enum class wield_states_t : u16
{
    none       = 0x0,
    right_hand = 0x1,
    left_hand  = 0x2,
    backpack   = 0x4,
    hidden     = 0x8,
};
C_FLAGS(wield_states_t, u16);

enum class crosshair_states_t : u16
{
    none             = 0x0,
    normal           = 0x1,
    friendly         = 0x2,
    enemy            = 0x4,
    enemy_headshot   = 0x8,
    enemy_weakpoint  = 0x10,
    invincible       = 0x20,
    lock_available   = 0x40,
    plasma_track     = 0x80,
    lock_unavailable = 0x100,
};
C_FLAGS(crosshair_states_t, u16);

enum class unit_flashes_t : u16
{
    none           = 0x0,
    shield_low     = 0x1,
    shield_empty   = 0x2,
    frag_empty     = 0x4,
    plasma_empty   = 0x8,
    spike_empty    = 0x10,
    firebomb_empty = 0x20,
};
C_FLAGS(unit_flashes_t, u16);

enum class weapon_flashes_t : u16
{
    none          = 0x0,
    loaded_low    = 0x1,
    loaded_empty  = 0x2,
    reserve_low   = 0x4,
    reserve_empty = 0x8,
    battery_low   = 0x10,
    battery_empty = 0x20,
    overheating   = 0x40,
};
C_FLAGS(weapon_flashes_t, u16);

enum class hiding_states_t : u16
{
    none               = 0x0,
    zoomed             = 0x1,
    grenades_unusable  = 0x2,
    backpack_unusable  = 0x4,
};
C_FLAGS(hiding_states_t, u16);

/*! When a widget shows: one of each word that asks for any. The flashes are
 * when it flashes instead */
struct states_t
{
    be<u16>                game;
    be<skin_states_t>      skin;
    be<u16>                team;
    be<window_states_t>    window;
    be<u16>                engine;
    be<u16>                misc;
    be<u16>                sandbox;
    be<u16>                hindsight;
    be<u16>                unit_impulse;
    be<zoom_states_t>      zoom;
    be<armed_states_t>     armed;
    be<unit_states_t>      unit;
    be<u16>                weapon_impulse;
    be<wield_states_t>     wield;
    be<crosshair_states_t> crosshair;
    be<u16>                locking;
    be<unit_flashes_t>     unit_flashes;
    be<weapon_flashes_t>   weapon_flashes;
    be<hiding_states_t>    hidden_by;
    be<i16>                unknown_0;
};

static_assert(offsetof(states_t, unit) == 0x16);
static_assert(sizeof(states_t) == 0x28);

enum class placement_anchor_t : u16
{
    top_left,
    top_right,
    bottom_right,
    bottom_left,
    crosshair,
    top_center,
    grenade_frag,
    grenade_plasma,
    grenade_spike,
    grenade_firebomb,
    friendly_score,
    enemy_score,
    parent,
    center,
    backpack_weapon,
    equipment,
    bottom_center = 0x17,
};

struct placement_t
{
    be<placement_anchor_t> anchor;
    be<u16>                flags;
    be<Vecf2>              origin; /*!< -1 to 1 across the widget */
    be<Vecf2>              offset;
    be<Vecf2>              scale;
};

static_assert(sizeof(placement_t) == 0x1C);

struct animation_key_t
{
    be<i32> time; /*!< Milliseconds */
    be<f32> value;
};

struct animation_track_t
{
    tag_block<animation_key_t> keys;
    data_reference             function;
};

static_assert(sizeof(animation_track_t) == 0x20);

/*! HUD animation ("chad") */
struct animation_t
{
    static constexpr tag_class_t tag_class = tag_class_t::chad;

    be<u16>                      flags;
    be<i16>                      unknown_0;
    std::array<u8, 0x30>         motion; /*!< Position, rotation, scale and colour tracks */
    tag_block<animation_track_t> alpha;
    tag_block<animation_track_t> flash;
    std::array<u8, 0x10>         unknown_1;
};

static_assert(offsetof(animation_t, alpha) == 0x34);
static_assert(sizeof(animation_t) == 0x5C);

struct animation_slot_t
{
    be<u16>         flags;
    be<u16>         input;
    tag_reference<> animation;
};

struct animations_t
{
    animation_slot_t starting;
    animation_slot_t resting;
    animation_slot_t flashing;
    animation_slot_t readying;
    animation_slot_t unreadying;
    animation_slot_t impulse;
};

static_assert(sizeof(animations_t) == 0x78);

enum class render_type_t : u16
{
    simple,
    meter,
    text,
    meter_shield,
    meter_gradient,
    crosshair,
    directional_damage,
    solid,
    sensor,
    meter_one_color,
    navpoints,
    medal,
    really_simple = 0x18,
};

enum class render_input_t : u16
{
    zero                 = 0x0,
    one                  = 0x1,
    shield               = 0x4,
    shield_recent_damage = 0x5,
    ammo_loaded          = 0x6,
    ammo_reserve         = 0x7,
    heat                 = 0x8,
    battery              = 0x9,
    impulse              = 0xA,
    autoaim              = 0xB,
    grenade_selected     = 0xC,
    grenade_count        = 0xD,
    charge               = 0xE,
};

enum class color_source_t : u16
{
    custom_a,
    custom_b,
    custom_c,
    custom_d,
    primary_background = 0xE,
    secondary_background,
    highlight,
    flash,
    crosshair_normal,
    crosshair_enemy,
    crosshair_friendly,
};

struct render_t
{
    be<render_type_t>             type;
    be<i16>                       unknown_0;
    std::array<be<render_input_t>, 2> inputs;
    std::array<be<u32>, 4>        custom_colors;
    std::array<be<f32>, 4>        custom_scalars;
    std::array<be<color_source_t>, 6> colors;
    std::array<be<u16>, 6>        scalars;
};

static_assert(sizeof(render_t) == 0x40);

/*! What collections and widgets start with */
struct widget_base_t
{
    string_id                name;
    be<u16>                  scripting_class;
    u8                       flags;
    u8                       layer; /*!< Back to front; inherit takes the collection's */
    tag_block<states_t>      states;
    tag_block<placement_t>   placements;
    tag_block<animations_t>  animations;
    tag_block<render_t>      renders;

    static constexpr u8 layer_inherited = 6;
};

static_assert(sizeof(widget_base_t) == 0x38);

enum class bitmap_flags_t : u16
{
    none              = 0x0,
    mirror_x          = 0x1,
    mirror_y          = 0x2,
    extend_border     = 0x4,
    texture_camera    = 0x8,
    wrap              = 0x10,
    auto_permute      = 0x20,
    emblem_1          = 0x40,
    emblem_2          = 0x80,
    emblem_3          = 0x100,
    emblem_4          = 0x200,
    alpha_by_output_a = 0x400,
    stretched         = 0x800,
};
C_FLAGS(bitmap_flags_t, u16);

struct bitmap_widget_t
{
    widget_base_t      base;
    be<i32>            runtime_index;
    be<bitmap_flags_t> flags;
    be<i16>            unknown_0;
    tag_reference<>    bitmap;
    u8                 sequence;
    std::array<u8, 3>  unknown_1;
};

static_assert(sizeof(bitmap_widget_t) == 0x54);

enum class text_flags_t : u16
{
    none         = 0x0,
    number       = 0x1,
    two_digits   = 0x2,
    three_digits = 0x4,
    kudos        = 0x8,
    meters       = 0x10,
    /* TODO: more formats, see the plugin */
};
C_FLAGS(text_flags_t, u16);

/*! Numbered apart from the package's slots */
enum class text_font_t : u16
{
    full_screen_hud_message,
    split_screen_hud_message,
    terminal,
    body_text,
    title,
    super_large,
    large_body_text,
    english_body_text,
    hud_number_text,
    subtitle,
    main_menu,
};

struct text_widget_t
{
    widget_base_t    base;
    be<i32>          runtime_index;
    be<text_flags_t> flags;
    be<text_font_t>  font;
    string_id        string;
};

static_assert(sizeof(text_widget_t) == 0x44);

struct collection_t
{
    widget_base_t              base;
    tag_block<bitmap_widget_t> bitmaps;
    tag_block<text_widget_t>   texts;
};

static_assert(sizeof(collection_t) == 0x50);

/*! HUD definition ("chdt") */
struct definition_t
{
    static constexpr tag_class_t tag_class = tag_class_t::chdt;

    tag_block<collection_t> collections;
    be<i32>                 low_loaded;
    be<i32>                 low_reserve;
    be<i32>                 low_battery;
};

static_assert(sizeof(definition_t) == 0x18);

/*! A character's colours, 0xRRGGBB */
struct skin_t
{
    be<u32> type;
    be<u32> primary_background;
    be<u32> secondary_background;
    be<u32> highlight;
    be<u32> flash;
    be<u32> crosshair_normal;
    be<u32> crosshair_enemy;
    be<u32> crosshair_friendly;
    /* The rest is not decoded; its size is the caller's to step over */
};

/*! HUD globals ("chgd"), as far as the first character's colours */
struct globals_t
{
    static constexpr tag_class_t tag_class = tag_class_t::chgd;

    tag_block<skin_t> skins; /*!< Only the first can be read */
};

namespace detail {

template<typename F>
inline condition_t each_bit(F flags, std::initializer_list<std::pair<F, condition_t>> names)
{
    condition_t out = condition_t::none;
    for(auto const& [bit, condition] : names)
        if((flags & bit) != F::none)
            out |= condition;
    return out;
}

/*! Adds what `s` asks for to a widget */
inline void add_states(widget_t& widget, states_t const& s)
{
    using enum condition_t;
    /* One of these must hold, if any is asked for; `never` for states
     * nothing here enters */
    auto const need = [&]<typename F>(be<F> const& word, std::initializer_list<std::pair<F, condition_t>> names) {
        if(word.value() == F{})
            return;
        condition_t const any = each_bit(word.value(), names);
        widget.needs.push_back(any == none ? never : any);
    };
    need(s.skin, {{skin_states_t::spartan, always}});
    need(s.window, {{window_states_t::hd_full, always}});
    need(s.zoom, {{zoom_states_t::unzoomed, unzoomed}, {zoom_states_t::zoomed_1, zoomed_1}, {zoom_states_t::zoomed_2, zoomed_2}});
    need(
        s.armed,
        {{armed_states_t::single_wielding, single_wielding}, {armed_states_t::dual_wielding, dual_wielding}});
    need(
        s.unit,
        {{unit_states_t::motion_sensor, always},
         {unit_states_t::frag_selected, grenade_0},
         {unit_states_t::plasma_selected, grenade_1},
         {unit_states_t::spike_selected, grenade_2},
         {unit_states_t::firebomb_selected, grenade_3},
         {unit_states_t::no_binoculars, always},
         {unit_states_t::first_person, always},
         {unit_states_t::shield, has_shield}});
    need(
        s.wield,
        {{wield_states_t::right_hand, in_hand},
         {wield_states_t::left_hand, in_left_hand},
         {wield_states_t::backpack, in_backpack}});
    need(
        s.crosshair,
        {{crosshair_states_t::normal, always}, {crosshair_states_t::friendly, aimed_friend}, {crosshair_states_t::enemy, aimed_enemy}});
    if((s.hidden_by.value() & hiding_states_t::zoomed) != hiding_states_t::none)
        widget.hides |= zoomed_1 | zoomed_2;
    for(auto const* word : {&s.engine, &s.misc, &s.sandbox, &s.hindsight, &s.unit_impulse, &s.weapon_impulse, &s.locking})
        if(word->value() != 0)
            widget.needs.push_back(never);

    widget.flashes |= each_bit(
                          s.unit_flashes.value(),
                          {{unit_flashes_t::shield_low, shield_low},
                           {unit_flashes_t::shield_empty, shield_empty},
                           {unit_flashes_t::frag_empty, out_of_type_0},
                           {unit_flashes_t::plasma_empty, out_of_type_1},
                           {unit_flashes_t::spike_empty, out_of_type_2},
                           {unit_flashes_t::firebomb_empty, out_of_type_3}}) |
                      each_bit(
                          s.weapon_flashes.value(),
                          {{weapon_flashes_t::loaded_low, loaded_low},
                           {weapon_flashes_t::loaded_empty, loaded_empty},
                           {weapon_flashes_t::reserve_low, reserve_low},
                           {weapon_flashes_t::reserve_empty, reserve_empty},
                           {weapon_flashes_t::battery_low, battery_low},
                           {weapon_flashes_t::battery_empty, battery_empty},
                           {weapon_flashes_t::overheating, overheated}});
}

inline fade_t fade_of(map_container const& map, tag_reference<> const& ref)
{
    fade_t out;
    if(auto const animation = map.get<animation_t>(ref))
        for(auto const& track : map.span(animation->alpha))
            for(auto const& key : map.span(track.keys))
                out.keys.emplace_back(static_cast<f32>(key.time.value()), key.value.value());
    return out;
}

inline std::optional<anchor_t> anchor_of(placement_anchor_t anchor)
{
    switch(anchor)
    {
    case placement_anchor_t::top_left:
        return anchor_t::top_left;
    case placement_anchor_t::top_right:
        return anchor_t::top_right;
    case placement_anchor_t::bottom_right:
        return anchor_t::bottom_right;
    case placement_anchor_t::bottom_left:
        return anchor_t::bottom_left;
    case placement_anchor_t::crosshair:
    case placement_anchor_t::center:
        return anchor_t::center;
    case placement_anchor_t::top_center:
        return anchor_t::top_center;
    case placement_anchor_t::bottom_center:
        return anchor_t::bottom_center;
    case placement_anchor_t::grenade_frag:
    case placement_anchor_t::grenade_plasma:
    case placement_anchor_t::grenade_spike:
    case placement_anchor_t::grenade_firebomb:
        return static_cast<anchor_t>(
            static_cast<u8>(anchor_t::grenade_0) + static_cast<u16>(anchor) -
            static_cast<u16>(placement_anchor_t::grenade_frag));
    default:
        return std::nullopt;
    }
}

inline std::optional<input_t> input_of(render_input_t input, anchor_t anchor)
{
    switch(input)
    {
    case render_input_t::zero:
    case render_input_t::grenade_selected:
        return input_t::zero;
    case render_input_t::one:
        return input_t::one;
    case render_input_t::shield:
        return input_t::shield;
    case render_input_t::ammo_loaded:
        return input_t::loaded;
    case render_input_t::ammo_reserve:
        return input_t::reserve;
    case render_input_t::heat:
        return input_t::heat;
    case render_input_t::battery:
        return input_t::battery;
    case render_input_t::autoaim:
        return input_t::aimed;
    case render_input_t::grenade_count:
        if(anchor < anchor_t::grenade_0)
            return std::nullopt;
        return static_cast<input_t>(
            static_cast<u8>(input_t::grenades_0) + static_cast<u8>(anchor) - static_cast<u8>(anchor_t::grenade_0));
    default:
        return std::nullopt;
    }
}

inline font::slot_t slot_of(text_font_t font)
{
    using enum font::slot_t;
    constexpr std::array slots{
        full_screen_hud_message,
        split_screen_hud_message,
        terminal,
        body_text,
        title,
        super_large,
        large_body_text,
        english_body_text,
        hud_number_text,
        subtitle,
        main_menu,
    };
    auto const at = static_cast<size_t>(font);
    return at < slots.size() ? slots[at] : hud_number_text;
}

inline Vecf4 color_of(u32 rgb)
{
    return Vecf4((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255.f) / 255.f;
}

inline Vecf4 color_of(render_t const& render, size_t output, skin_t const& skin)
{
    auto const source = render.colors[output].value();
    switch(source)
    {
    case color_source_t::custom_a:
    case color_source_t::custom_b:
    case color_source_t::custom_c:
    case color_source_t::custom_d:
        return color_of(render.custom_colors[static_cast<size_t>(source)].value());
    case color_source_t::primary_background:
        return color_of(skin.primary_background.value());
    case color_source_t::secondary_background:
        return color_of(skin.secondary_background.value());
    case color_source_t::highlight:
        return color_of(skin.highlight.value());
    case color_source_t::flash:
        return color_of(skin.flash.value());
    case color_source_t::crosshair_normal:
        return color_of(skin.crosshair_normal.value());
    case color_source_t::crosshair_enemy:
        return color_of(skin.crosshair_enemy.value());
    case color_source_t::crosshair_friendly:
        return color_of(skin.crosshair_friendly.value());
    default:
        return Vecf4(1.f);
    }
}

/*! Where, when and how opaque; none for one that can't show here */
inline std::optional<widget_t> widget_of(map_container const& map, widget_base_t const& parent, widget_base_t const& own)
{
    auto const places = map.span(own.placements);
    if(places.empty())
        return std::nullopt;
    auto const& place = places[0];
    widget_t    out;
    Vecf2       base{0.f};
    auto        anchor = place.anchor.value();
    if(anchor == placement_anchor_t::parent)
    {
        auto const above = map.span(parent.placements);
        if(above.empty())
            return std::nullopt;
        anchor = above[0].anchor.value();
        base   = above[0].offset.value();
    }
    auto const at = anchor_of(anchor);
    if(!at)
        return std::nullopt;
    out.anchor = *at;
    out.offset = base + place.offset.value();
    out.origin = (place.origin.value() + Vecf2(1.f)) * .5f;
    out.scale  = place.scale.value();
    out.layer  = own.layer == widget_base_t::layer_inherited ? parent.layer : own.layer;
    for(auto const* from : {&parent, &own})
        for(auto const& states : map.span(from->states))
            add_states(out, states);
    if(std::ranges::find(out.needs, condition_t::never) != out.needs.end())
        return std::nullopt;
    if(auto const animations = map.span(own.animations); !animations.empty())
    {
        if(auto const rest = fade_of(map, animations[0].resting.animation); !rest.keys.empty())
            out.alpha = rest.keys.back().second;
        out.flash = fade_of(map, animations[0].flashing.animation);
        if(out.flash.keys.empty() && out.alpha > 0.f)
            out.flashes = condition_t::none;
    } else
        out.flashes = condition_t::none;
    return out;
}

} // namespace detail

/*!
 * \brief A definition's widgets for a whole 720p screen, in `skin`'s
 * colours. `image_of(bitmap, sequence)` gives a sprite's image, or none;
 * `digits_of(slot)` a font's digits.
 */
template<typename ImageOf, typename DigitsOf>
inline layout_t hud_layout_of(
    definition_t const& hud, map_container const& map, skin_t const& skin, ImageOf&& image_of, DigitsOf&& digits_of)
{
    layout_t out{
        .height      = 720.f,
        /* The globals' safe frame, 0.87 of 1280x720 */
        .inset       = {83.f, 47.f},
        .low_loaded  = static_cast<u16>(std::max(hud.low_loaded.value(), 0)),
        .low_reserve = static_cast<u16>(std::max(hud.low_reserve.value(), 0)),
        .low_battery = static_cast<f32>(hud.low_battery.value()) / 100.f,
    };
    for(auto const& group : map.span(hud.collections))
    {
        for(auto const& from : map.span(group.bitmaps))
        {
            auto const renders = map.span(from.base.renders);
            auto       widget  = renders.empty() ? std::nullopt : detail::widget_of(map, group.base, from.base);
            if(!widget)
                continue;
            auto const& render = renders[0];
            auto const  input  = detail::input_of(render.inputs[0].value(), widget->anchor);
            auto const  color  = [&](size_t i) { return detail::color_of(render, i, skin); };
            if(!input)
                continue;
            widget->input = *input;
            switch(render.type.value())
            {
            case render_type_t::simple:
            case render_type_t::really_simple:
                widget->colors = {Vecf4(0.f, 0.f, 0.f, 1.f), color(0), color(1), color(2)};
                break;
            case render_type_t::crosshair:
                widget->colors[0]   = color(0);
                widget->over_enemy  = color(1);
                widget->over_friend = color(2);
                break;
            case render_type_t::meter:
            case render_type_t::meter_shield:
            case render_type_t::meter_gradient:
            case render_type_t::meter_one_color:
                widget->kind = widget_t::kind_t::meter;
                if(render.type.value() == render_type_t::meter)
                {
                    widget->colors[0] = color(1);
                    widget->unlit     = color(2);
                } else
                {
                    widget->colors[0] = color(0);
                    widget->unlit     = Vecf4(0.f);
                }
                /* Each round of the meter's art holds its number */
                if(*input == input_t::loaded)
                    widget->ramp = 1.f / 255.f;
                /* Without an input, all of it: the shield's border */
                if(*input == input_t::zero)
                    widget->input = input_t::one;
                break;
            default:
                continue;
            }
            auto const flags = from.flags.value();
            if((flags & bitmap_flags_t::mirror_x) != bitmap_flags_t::none)
                widget->flags |= widget_flags_t::mirrored;
            auto image = image_of(from.bitmap, static_cast<i32>(from.sequence));
            if(!image)
                continue;
            widget->image = *image;
            out.widgets.push_back(std::move(*widget));
        }
        for(auto const& from : map.span(group.texts))
        {
            auto const renders = map.span(from.base.renders);
            auto       widget  = renders.empty() ? std::nullopt : detail::widget_of(map, group.base, from.base);
            auto const flags   = from.flags.value();
            if(!widget || (flags & text_flags_t::number) == text_flags_t::none ||
               (flags & text_flags_t::kudos) != text_flags_t::none)
                continue;
            auto const input = detail::input_of(renders[0].inputs[0].value(), widget->anchor);
            if(!input)
                continue;
            widget->kind      = widget_t::kind_t::number;
            widget->input     = *input;
            widget->font      = digits_of(detail::slot_of(from.font.value()));
            widget->digits    = (flags & text_flags_t::three_digits) != text_flags_t::none ? 3
                                : (flags & text_flags_t::two_digits) != text_flags_t::none ? 2
                                                                                           : 0;
            widget->colors[0] = detail::color_of(renders[0], 0, skin);
            out.widgets.push_back(std::move(*widget));
        }
    }
    out.sort();
    return out;
}

} // namespace blam::elegy::hud

namespace blam::elegy {
using hud::hud_layout_of;
}
