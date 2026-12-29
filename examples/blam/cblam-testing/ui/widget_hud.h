#pragma once

#include "components.h"
#include "ui/hud.h"
#include "world/game_hud.h"

#include <blam/common/hud.h>

#include <string>

/* Draws Halo 2 and 3's HUD layouts into the HudScene Halo 1's fills */
namespace widget_hud {

using blam::hud::anchor_t;
using blam::hud::condition_t;
using blam::hud::input_t;
using blam::hud::layout_t;
using blam::hud::state_t;
using blam::hud::widget_flags_t;
using blam::hud::widget_t;
using libc_types::f32;
using libc_types::u32;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf4;

/*! What `layout`, a weapon's or the unit's, is shown for */
inline state_t state_of(
    BipedEquipment const&           equip,
    BipedStatus const&              status,
    BipedEquipment::weapon_t const* weapon,
    condition_t                     held_as,
    layout_t const&                 layout,
    u32                             loaded_most)
{
    using enum condition_t;
    state_t    out;
    auto const set = [&](condition_t bit, bool when) {
        if(when)
            out.is |= bit;
    };
    /* TODO: dual wielding */
    out.is |= single_wielding | held_as | has_shield;
    out.is |= equip.zoom == 0 ? unzoomed : equip.zoom == 1 ? zoomed_1 : zoomed_2;
    set(aimed_enemy, equip.aimed > 0);
    set(aimed_friend, equip.aimed < 0);

    out[input_t::one]    = 1.f;
    out[input_t::shield] = std::clamp(status.shield, 0.f, 1.f);
    out[input_t::body]   = std::clamp(status.body, 0.f, 1.f);
    out[input_t::aimed]  = equip.aimed > 0 ? 1.f : 0.f;
    set(shield_empty, status.shield <= 0.f);
    set(shield_low, status.shield < .25f);

    bool any = false;
    for(u32 i = 0; i < 4 && i < equip.equipment.size(); i++)
    {
        u32 const left = equip.equipment[i].left;
        out[static_cast<input_t>(static_cast<u32>(input_t::grenades_0) + i)] = static_cast<f32>(left);
        set(of_type(out_of_type_0, i), left == 0);
        set(of_type(grenade_0, i), equip.grenade == i && left > 0);
        any = any || left > 0;
    }
    set(grenade_none, !any);

    if(!weapon)
        return out;
    f32 const loaded = weapon->rounds_loaded, reserve = weapon->rounds_total, battery = 1.f - weapon->age;
    out[input_t::loaded]          = loaded;
    out[input_t::loaded_fraction] = loaded_most ? loaded / static_cast<f32>(loaded_most) : 0.f;
    out[input_t::reserve]         = reserve;
    out[input_t::battery]         = battery;
    out[input_t::heat]            = std::min(weapon->heat, 1.f);
    set(overheated, weapon->overheated);
    if(loaded_most)
    {
        set(loaded_low, loaded <= layout.low_loaded);
        set(loaded_empty, loaded <= 0.f);
        set(reserve_low, reserve <= layout.low_reserve);
        set(reserve_empty, reserve <= 0.f);
        set(out_of_ammo, loaded <= 0.f && reserve <= 0.f);
    } else
    {
        set(battery_low, battery <= layout.low_battery);
        set(battery_empty, battery <= 0.f);
    }
    return out;
}

/*! How far apart the grenade types carried are */
static constexpr f32 grenade_spacing = 62.f;

inline Vecf2 anchor_at(layout_t const& layout, state_t const& state, anchor_t anchor, Vecf2 const& size)
{
    Vecf2 const in = layout.inset;
    switch(anchor)
    {
    case anchor_t::top_left:
        return in;
    case anchor_t::top_right:
        return {size.x - in.x, in.y};
    case anchor_t::bottom_left:
        return {in.x, size.y - in.y};
    case anchor_t::bottom_right:
        return size - in;
    case anchor_t::top_center:
        return {size.x * .5f, in.y};
    case anchor_t::bottom_center:
        return {size.x * .5f, size.y - in.y};
    case anchor_t::center:
        return size * .5f;
    default:
        break;
    }
    f32 x = in.x;
    for(u32 i = static_cast<u32>(input_t::grenades_0), last = i + static_cast<u32>(anchor) - static_cast<u32>(anchor_t::grenade_0); i < last; i++)
        if(state[static_cast<input_t>(i)] > 0.f)
            x += grenade_spacing;
    return {x, in.y};
}

/*! Adds what `layout` shows in `state` to a view; `clock` runs its flashes */
inline void draw(
    HudScene::view_t& view, layout_t const& layout, state_t const& state, world::GameHud const& hud, f32 clock)
{
    f32 const   unit = HudScene::height / layout.height;
    Vecf2 const size{view.width / unit, layout.height};
    for(widget_t const& widget : layout.widgets)
    {
        if(!shown(widget, state))
            continue;
        /* A type there is none of takes no room */
        if(widget.anchor >= anchor_t::grenade_0 &&
           state[static_cast<input_t>(
               static_cast<u32>(input_t::grenades_0) + static_cast<u32>(widget.anchor) -
               static_cast<u32>(anchor_t::grenade_0))] <= 0.f)
            continue;
        f32 const alpha = holds(state.is, widget.flashes) ? widget.flash.at(clock) : widget.alpha;
        if(alpha <= 0.f)
            continue;
        Vecf4 color = holds(state.is, condition_t::aimed_enemy) && widget.over_enemy     ? *widget.over_enemy
                      : holds(state.is, condition_t::aimed_friend) && widget.over_friend ? *widget.over_friend
                                                                                         : widget.colors[0];
        color.a           = alpha;
        Vecf2 const from  = anchor_at(layout, state, widget.anchor, size);
        Vecf2 const at    = from + widget.offset;
        f32 const   value = state[widget.input];
        if(widget.kind == widget_t::kind_t::number)
        {
            if(!widget.font)
                continue;
            std::string text = std::to_string(static_cast<int>(value));
            if(text.size() < widget.digits)
                text.insert(0, widget.digits - text.size(), '0');
            f32 width = 0.f;
            for(char const c : text)
                width += widget.font->digits[static_cast<size_t>(c - '0')].advance;
            Vecf2 pen = at - widget.origin * Vecf2(width, widget.font->height) * widget.scale;
            for(char const c : text)
            {
                auto const& digit = widget.font->digits[static_cast<size_t>(c - '0')];
                Vecf2 const from  = pen + digit.bearing * widget.scale;
                if(static_cast<size_t>(digit.image.index) < hud.images.size())
                    view.sprites.push_back({
                        .min    = from * unit,
                        .max    = (from + digit.image.size * widget.scale) * unit,
                        .bitmap = &hud.images[static_cast<size_t>(digit.image.index)],
                        .uv     = digit.image.uv,
                        .color  = color,
                        .layers = HudScene::layers_t{},
                    });
                pen.x += digit.advance * widget.scale.x;
            }
            continue;
        }
        if(static_cast<size_t>(widget.image.index) >= hud.images.size())
            continue;
        Vecf2 const extent = widget.image.size * widget.scale;
        Vecf2 const corner = at - widget.origin * extent;
        auto        uv     = widget.image.uv;
        if((widget.flags & widget_flags_t::flip_x) != widget_flags_t::none)
            std::swap(uv.x, uv.z);
        if((widget.flags & widget_flags_t::flip_y) != widget_flags_t::none)
            std::swap(uv.y, uv.w);
        HudScene::sprite_t sprite{
            .min    = corner * unit,
            .max    = (corner + extent) * unit,
            .bitmap = &hud.images[static_cast<size_t>(widget.image.index)],
            .uv     = uv,
            .color  = color,
            .layers = HudScene::layers_t{widget.colors[1], widget.colors[2], widget.colors[3]},
        };
        if(widget.kind == widget_t::kind_t::meter)
        {
            sprite.fill  = value > 0.f ? widget.ramp_from + value * widget.ramp : 0.f;
            sprite.empty = widget.unlit;
        }
        view.sprites.push_back(sprite);
        if((widget.flags & widget_flags_t::mirrored) != widget_flags_t::none)
        {
            f32 const across = from.x * 2.f * unit;
            sprite.min.x     = across - (corner.x + extent.x) * unit;
            sprite.max.x     = across - corner.x * unit;
            std::swap(sprite.uv.x, sprite.uv.z);
            view.sprites.push_back(sprite);
        }
    }
}

/*! A seat's whole HUD: its unit's, its weapon's and the one slung */
inline void draw(
    HudScene::view_t& view, BipedEquipment const& equip, BipedStatus const& status, world::GameHud const& hud, f32 clock)
{
    draw(view, hud.unit, state_of(equip, status, nullptr, condition_t::none, hud.unit, 0), hud, clock);
    for(size_t i = 0; i < equip.weapons.size(); i++)
    {
        auto const& carried = equip.weapons[i];
        auto const  own     = carried.id.valid() ? hud.weapons.find(carried.id.tag) : hud.weapons.end();
        if(own == hud.weapons.end())
            continue;
        auto const& [layout, most] = own->second;
        draw(view, layout, state_of(equip, status, &carried, i == 0 ? condition_t::in_hand : condition_t::in_backpack, layout, most), hud, clock);
    }
}

} // namespace widget_hud
