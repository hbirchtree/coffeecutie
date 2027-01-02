#include "ui/hud.h"
#include "game/coop.h"
#include "game/game_mode.h"
#include "ui/chat_input.h"
#include "ui/ui_profile.h"

#include "loading/blam_files.h"
#include "scripting/cinematic.h"
#include "components.h"
#include "world/devices.h"
#include "selected_version.h"
#include "ui/ui.h"
#include "ui/ui_caching_item.h"
#include "ui/ui_data.h"
#include "combat/weapons.h"
#include "network/networking.h"

#include <blam/volta/blam_effects.h>
#include <blam/volta/blam_bitm.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_strings.h>
#include <blam/volta/blam_ui.h>
#include <blam/volta/blam_unit.h>
#include <coffee/comp_app/subsystems.h>
#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <array>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include "audio/sounds.h"

using HudManifest = compo::SubsystemManifest<
    type_list_t<
        const PlayerInfo,
        const PlayerCamera,
        const NetworkInfo,
        const BipedEquipment,
        const BipedStatus,
        const PlayerInput,
        const Actor,
        const DeviceState,
        const Model>,
    type_list_t<
        HudScene,
        CinematicState,
        PostProcessParameters,
        ScreenText,
        const GameState,
        ChatState,
        const BlamFiles<halo_version>,
        const LoadingStatus,
        const NetworkState>,
    type_list_t<comp_app::GraphicsFramebuffer, comp_app::EventBus<SoundEvent>>>;

namespace {

using blam::grenade_hud_interface;
using blam::unit_hud_interface;
using blam::weapon_hud_interface;

using anchor_t   = unit_hud_interface::anchor_t;
using sprite_t   = HudScene::sprite_t;
using attached_t = weapon_hud_interface::attached_to_t;

/* The values HUD elements are attached to */
struct state_t
{
    f32 total{0.f};  /*!< rounds carried, past the magazine */
    f32 loaded{0.f}; /*!< rounds in the magazine */
    f32 total_max{1.f};
    f32 loaded_max{1.f};
    f32 secondary_total{0.f};
    f32 secondary_loaded{0.f};
    f32 heat{0.f};
    f32 battery{1.f}; /*!< What is left of it */
    u8  zoom{0};      /*!< Zoom level, 0 = none */
    libc_types::i8 aimed{0}; /*!< The reticle is on an enemy (1) or a friend (-1) */
};

/* Drawn premultiplied: alpha is how much of what is behind an element it
 * hides, so at zero it only adds on */
Vecf4 color_of(blam::argb8_t c)
{
    return Vecf4(c.r, c.g, c.b, c.a) / 255.f;
}

/* A reticle that flashes when active takes its flashing colour over an
 * enemy, and a friend's green over a friend, at its own alpha. Alpha 0 is
 * additive (the stock reticles), where the tint goes on whole */
template<typename Overlay>
Vecf4 reticle_color(Overlay const& ov, libc_types::i8 aimed)
{
    using flags_t       = typename Overlay::flags_t;
    Vecf4 const resting = color_of(ov.colors.default_color);
    if(aimed == 0 || (ov.flags & flags_t::flashes_when_active) == flags_t::none)
        return resting;
    Vecf3 const friend_color{0.f, 1.f, 0.f};
    Vecf3 const tint = aimed > 0 ? Vecf3(color_of(ov.colors.flashing_color)) : friend_color;
    return Vecf4(resting.a > 0.f ? tint * resting.a : tint, resting.a);
}

bool blank(blam::argb8_t c)
{
    return c.r == 0 && c.g == 0 && c.b == 0 && c.a == 0;
}

/* MCC lays its HUD out on a 1280x960 canvas (tag offsets twice ours),
 * every bitmap at twice that again, unflagged */
template<typename V>
constexpr libc_types::f32 hud_canvas_scale(V)
{
    return 1.f;
}
constexpr libc_types::f32 hud_canvas_scale(blam::mcc_version_t)
{
    return .5f;
}
template<typename V>
constexpr libc_types::f32 hud_bitmap_scale(V)
{
    return 1.f;
}
constexpr libc_types::f32 hud_bitmap_scale(blam::mcc_version_t)
{
    return .25f;
}

} // namespace

struct HudSystem : compo::RestrictedSubsystem<HudSystem, HudManifest>
{
    using type  = HudSystem;
    using Proxy = compo::proxy_of<HudManifest>;

    HudSystem()
    {
        /* After weapons and equipment have settled for the frame */
        this->priority = 910;
    }

    /* A sequence's frame: its sprite, or a whole image, and its size in
     * texels */
    struct frame_t
    {
        sprite_t sprite;
        Vecf2    size;
    };

    std::optional<frame_t> frame_of(blam::tagref_t const& bitmap, i16 sequence, i16 frame)
    {
        if(!bitmap.valid())
            return std::nullopt;
        /* Custom Edition keeps most HUD bitmaps in bitmaps.map */
        auto found = m_index.template resource<blam::bitm::header_t>(bitmap.tag_id);
        if(!found)
            return std::nullopt;
        auto const& [tag, header_ptr, magic] = *found;
        auto images    = header_ptr->images.data(magic);
        auto sequences = header_ptr->sequences.data(magic);
        if(!images.has_value() || images.value().empty())
            return std::nullopt;
        frame_t out{.sprite = {.bitmap = &bitmap}};
        u16 image = 0;
        if(sequences.has_value() && sequence >= 0 &&
           static_cast<size_t>(sequence) < sequences.value().size())
        {
            auto const& seq     = sequences.value()[sequence];
            auto        sprites = seq.sprites.data(magic);
            if(sprites.has_value() && !sprites.value().empty())
            {
                auto const& sprite =
                    sprites.value()[static_cast<size_t>(frame) % sprites.value().size()];
                image          = sprite.bitmap_index;
                out.sprite.uv  = Vecf4(sprite.left, sprite.top, sprite.right, sprite.bottom);
            } else if(seq.bitmap_count > 0)
                image = static_cast<u16>(
                    seq.first_bitmap + static_cast<u32>(frame) % seq.bitmap_count);
        }
        if(image >= images.value().size())
            return std::nullopt;
        auto const& size = images.value()[image].isize;
        out.sprite.image = image;
        out.size         = Vecf2(out.sprite.uv.z - out.sprite.uv.x, out.sprite.uv.w - out.sprite.uv.y) *
                   Vecf2(size.x, size.y);
        return out;
    }

    /* Where an element of `size` goes for its anchor and offset; corners
     * keep to the title-safe frame */
    Vecf2 place(anchor_t anchor, blam::vec2i16 offset, Vecf2 size) const
    {
        Vecf2 const o = Vecf2(offset.x, offset.y) * offset_scale + (anchor == anchor_t::center ? Vecf2() : safe_inset);
        switch(anchor)
        {
        case anchor_t::top_right:
            return {m_width - o.x - size.x, o.y};
        case anchor_t::bottom_left:
            return {o.x, HudScene::height - o.y - size.y};
        case anchor_t::bottom_right:
            return {m_width - o.x - size.x, HudScene::height - o.y - size.y};
        case anchor_t::center:
            return Vecf2(m_width, HudScene::height) * .5f + o - size * .5f;
        default:
            return o;
        }
    }

    static constexpr f32 offset_scale = hud_canvas_scale(halo_version_v);
    static constexpr f32 sprite_scale = hud_bitmap_scale(halo_version_v);

    /* Bitmaps drawn for high resolutions are twice the size they show at */
    static Vecf2 scale_of(unit_hud_interface::background_base_t const& base)
    {
        using flags_t = unit_hud_interface::background_base_t::scaling_flags_t;
        bool const high_res =
            (base.scaling_flags & flags_t::use_high_res_scale) != flags_t::none &&
            (base.scaling_flags & flags_t::dont_scale_size) == flags_t::none;
        return Vecf2(
                   base.width_scale > 0.f ? base.width_scale : 1.f,
                   base.height_scale > 0.f ? base.height_scale : 1.f) *
               (high_res ? .5f : 1.f) * sprite_scale;
    }

    void push(
        anchor_t                                     anchor,
        unit_hud_interface::background_base_t const& base,
        blam::tagref_t const&                        bitmap,
        i16                                          sequence,
        Vecf4 const&                                 color,
        f32                                          fill  = -1.f,
        Vecf4 const&                                 empty = {},
        i16                                          sprite = 0)
    {
        auto frame = frame_of(bitmap, sequence, sprite);
        if(!frame)
            return;
        Vecf2 const size = frame->size * scale_of(base);
        Vecf2 const at   = place(anchor, base.anchor_offset, size);
        frame->sprite.min   = at;
        frame->sprite.max   = at + size;
        frame->sprite.color = color;
        frame->sprite.fill  = fill;
        frame->sprite.empty = empty;
        m_view->sprites.push_back(frame->sprite);
    }

    void background(anchor_t anchor, unit_hud_interface::background_t const& bg, bool blink = false)
    {
        if(blank(bg.colors.default_color))
            return;
        bool const on = lit(bg.colors, blink, m_blink_time);
        push(anchor, bg, bg.interface_bitmap, bg.sequence_index,
             color_of(on ? bg.colors.flashing_color : bg.colors.default_color));
    }

    /* The alpha a texel must stay under to light, as the shader reads it:
     * the value in the meter's units through the tag's multiplier and
     * bias, never under the tag's minimum. An ammo meter counts rounds; a
     * fraction is scaled by value_scale, or without one to the range the
     * multiplier and bias leave (health: 8 cells of 30 past a bias of 15) */
    static f32 fill_of(unit_hud_interface::meter_base_t const& m, f32 value, bool fraction)
    {
        f32 const mult = std::max<f32>(m.alpha_multiplier, 1.f);
        if(fraction)
            value = std::clamp(value, 0.f, 1.f) *
                    (m.value_scale > 0 ? m.value_scale : (255.f - m.alpha_bias) / mult);
        f32 const alpha = std::max<f32>(m.minimum_meter_value, value * mult + m.alpha_bias);
        return std::min(alpha, 255.f) / 255.f;
    }

    /* Lit up to `value` along the meter bitmap's alpha ramp, in a colour
     * of its own if given */
    void meter(
        anchor_t                                anchor,
        unit_hud_interface::meter_base_t const& m,
        f32                                     value,
        bool                                    fraction = true,
        std::optional<Vecf4>                    color    = std::nullopt)
    {
        f32 const t   = fraction ? std::clamp(value, 0.f, 1.f) : 1.f;
        Vecf4     lit = color ? *color
                              : glm::mix(color_of(m.color_at_minimum), color_of(m.color_at_maximum), t);
        /* The tags leave these colours' alpha at 0: a lit bar is solid */
        if(lit.a <= 0.f)
            lit.a = 1.f;
        push(anchor, m, m.meter_bitmap, m.sequence_index, lit, fill_of(m, value, fraction),
             color_of(m.empty_color));
    }

    /* What a bar has just lost, lit in its flash colour under the bar
     * itself, fading out */
    void damage_flash(
        anchor_t                                anchor,
        unit_hud_interface::meter_base_t const& m,
        f32                                     peak,
        f32                                     strength)
    {
        if(strength <= 0.f)
            return;
        Vecf4 const flash = color_of(m.flash_color);
        push(anchor, m, m.meter_bitmap, m.sequence_index,
             Vecf4(Vecf3(flash) * strength, strength), fill_of(m, peak, true), Vecf4(0.f));
    }

    /* Digits in the hud# font, right-aligned in their field */
    void number(
        anchor_t anchor, grenade_hud_interface::numbers_t const& n, i32 value)
    {
        if(!m_digits || blank(n.colors.default_color))
            return;
        using flags_t = grenade_hud_interface::numbers_t::flags_t;
        std::string text = std::to_string(std::max(value, 0));
        u32 const   width = std::max<u32>(n.maximum_number_digits, 1);
        if(text.size() > width)
            text = std::string(width, '9');
        if((n.flags & flags_t::show_leading_zeros) != flags_t::none)
            text.insert(0, width - text.size(), '0');
        auto glyph = frame_of(m_digits->digits_bitmap, 0, 0);
        if(!glyph)
            return;
        /* Digits sit side by side on the sheet, one sprite or strip cell each */
        Vecf2 const cell(m_digits->bitmap_digit_width, glyph->size.y);
        Vecf2 const scale = scale_of(n);
        f32 const   step  = m_digits->screen_digit_width * scale.x;
        /* The offset places the last digit, the rest run back from it */
        Vecf2 const at = place(anchor, n.anchor_offset, Vecf2(step, cell.y * scale.y)) -
                         Vecf2(step * (width - 1), 0.f) +
                         Vecf2(m_digits->x_offset, m_digits->y_offset) * scale;
        for(size_t i = 0; i < text.size(); i++)
        {
            auto digit = digit_frame(text[i] - '0', *glyph, cell);
            Vecf2 const min = at + Vecf2(step * (width - text.size() + i), 0.f);
            digit.min       = min;
            digit.max       = min + cell * scale;
            digit.color     = color_of(n.colors.default_color);
            m_view->sprites.push_back(digit);
        }
    }

    sprite_t digit_frame(i32 digit, frame_t const& first, Vecf2 cell)
    {
        if(m_digit_sprites)
            if(auto frame = frame_of(m_digits->digits_bitmap, 0, static_cast<i16>(digit)))
                return frame->sprite;
        sprite_t out  = first.sprite;
        f32 const du  = (out.uv.z - out.uv.x) * cell.x / std::max(first.size.x, 1.f);
        out.uv.x     += du * digit;
        out.uv.z      = out.uv.x + du;
        return out;
    }

    /* ---- Unit ---- */

    /* Per seat: what its bars held last frame and what is still lit */
    struct warning_t
    {
        f32 shield{1.f};
        f32 body{1.f};
        f32 shield_peak{1.f}; /*!< What the bar had before the blows */
        f32 body_peak{1.f};
        f32 shield_flash{0.f}; /*!< Seconds the loss stays lit */
        f32 body_flash{0.f};
        u32 latched{0}; /*!< sound_t::latched_to_t bits in effect */
    };

    /* The HUD's warning sounds latch to what the shield and health enter;
     * the shield hit plays for every blow */
    void warning_sounds(
        Proxy&                    p,
        warning_t&                watch,
        unit_hud_interface const& hud,
        BipedStatus const&        status,
        bool                      shield_hit)
    {
        using latch_t = unit_hud_interface::sound_t::latched_to_t;
        auto sounds   = hud.hud_warning_sounds.data(*m_magic);
        if(!sounds.has_value() || sounds.value().empty())
            return;
        u32 now = 0;
        /* The shield fills by ticks, so frames between them see it hold:
         * recharging lasts until it is full or drops */
        bool const recharging = (watch.latched & static_cast<u32>(latch_t::shield_recharging)) != 0;
        if((status.shield > watch.shield + 1e-4f && watch.shield < 1.f) ||
           (recharging && status.shield >= watch.shield - 1e-4f && status.shield < 1.f))
            now |= static_cast<u32>(latch_t::shield_recharging);
        if(status.shield <= 0.f)
            now |= static_cast<u32>(latch_t::shield_empty) |
                   static_cast<u32>(latch_t::shield_low);
        if(status.body < hud.min_color_health_fraction_cutoff)
            now |= static_cast<u32>(latch_t::health_low);
        if(status.body <= 0.f)
            now |= static_cast<u32>(latch_t::health_empty);
        u32 entered   = now & ~watch.latched;
        watch.latched = now;
        if(shield_hit)
            entered |= static_cast<u32>(latch_t::shield_damaged);
        if(!entered)
            return;
        auto* bus = p.template service<comp_app::EventBus<SoundEvent>>();
        for(auto const& entry : sounds.value())
        {
            if(!(static_cast<u32>(entry.latched_to) & entered) || !entry.sound.valid())
                continue;
            SoundEvent     ev{.type = SoundEvent::play_sound};
            PlaySoundEvent play{
                .sound    = &static_cast<blam::tagref_t const&>(entry.sound),
                .relative = true,
            };
            bus->inject(ev, &play);
        }
    }

    /* An over shield fills the shield meter again in the overcharge colours,
     * over a full one; the stock HUDs leave those blank, so the meter's
     * full and flash colours stand in */
    void overcharge(unit_hud_interface const& hud, f32 value)
    {
        auto const& m        = hud.shield_panel_meter;
        bool const  authored = !blank(hud.overcharge_minimum_color) ||
                              !blank(hud.overcharge_maximum_color);
        Vecf4 const low  = color_of(authored ? hud.overcharge_minimum_color : m.color_at_maximum);
        Vecf4 const high = color_of(authored ? hud.overcharge_maximum_color : m.flash_color);
        Vecf4 const below = color_of(
            blank(hud.overcharge_empty_color) ? m.color_at_maximum : hud.overcharge_empty_color);
        value = std::clamp(value, 0.f, 1.f);
        push(hud.anchor, m, m.meter_bitmap, m.sequence_index, glm::mix(low, high, value),
             fill_of(m, value, true), below);
    }

    void unit_hud(
        Proxy& p, u64 id, unit_hud_interface const& hud, BipedStatus const& status)
    {
        f32 const shield = status.shield;
        f32 const health = status.body;
        auto&     watch  = m_warnings[id];
        /* A blow holds what it took lit for a moment; an over shield
         * running down is not one */
        bool const shield_hit = shield < watch.shield - 1e-4f && status.recent_shield > 0.f;
        bool const body_hit   = health < watch.body - 1e-4f;
        if(shield_hit)
        {
            watch.shield_peak  = std::max(watch.shield_peak, std::min(watch.shield, 1.f));
            watch.shield_flash = damage_flash_seconds;
        }
        if(body_hit)
        {
            watch.body_peak  = std::max(watch.body_peak, watch.body);
            watch.body_flash = damage_flash_seconds;
        }
        watch.shield_flash = std::max(watch.shield_flash - m_dt, 0.f);
        watch.body_flash   = std::max(watch.body_flash - m_dt, 0.f);
        if(watch.shield_flash <= 0.f)
            watch.shield_peak = shield;
        if(watch.body_flash <= 0.f)
            watch.body_peak = health;
        warning_sounds(p, watch, hud, status, shield_hit);
        watch.shield = shield;
        watch.body   = health;

        auto const& shown = p.template subsystem<CinematicState>().hud_parts;
        auto const& blink = p.template subsystem<CinematicState>().hud_blink;
        if(shown.health || shown.shield)
            background(hud.anchor, hud.unit_hud_background);
        if(shown.shield)
        {
            background(hud.anchor, hud.shield_panel_background, blink.shield);
            if(shield > 1.f)
                overcharge(hud, (shield - 1.f) / (BipedStatus::over_shield - 1.f));
            else
            {
                damage_flash(hud.anchor, hud.shield_panel_meter, watch.shield_peak,
                             watch.shield_flash / damage_flash_seconds);
                meter(hud.anchor, hud.shield_panel_meter, shield);
            }
        }
        if(shown.health)
            health_panel(hud, watch, health, blink.health);
        /* Without players on it, it still shows the objectives of a game type
         * that has them there */
        auto const& game = p.template subsystem<GameState>();
        if(!shown.motion_sensor || (game.no_tracker && game.indicator != GameState::indicator_t::tracker))
            return;
        /* The motion sensor keeps to the bottom left */
        background(anchor_t::bottom_left, hud.motion_sensor_background, blink.motion_sensor);
        background(anchor_t::bottom_left, hud.motion_sensor_foreground, blink.motion_sensor);
        motion_sensor(p, id, hud);
    }

    void health_panel(unit_hud_interface const& hud, warning_t const& watch, f32 health, bool blink = false)
    {
        background(hud.anchor, hud.health_panel_background, blink);
        damage_flash(hud.anchor, hud.health_panel_meter, watch.body_peak,
                     watch.body_flash / damage_flash_seconds);
        /* Health shows in three bands, not a blend: the max colour, the
         * medium one, then the min colour */
        using mflags_t = unit_hud_interface::meter_base_t::meter_flags_t;
        auto const& hm = hud.health_panel_meter;
        std::optional<Vecf4> band;
        if((hm.flags & mflags_t::use_min_max_for_state_changes) != mflags_t::none)
            band = health > hud.max_color_health_fraction_cutoff ? color_of(hm.color_at_maximum)
                   : health > hud.min_color_health_fraction_cutoff
                       ? color_of(hud.medium_health_left_color)
                       : color_of(hm.color_at_minimum);
        meter(hud.anchor, hm, health, true, band);
    }

    /* Blips for what moves within the sensor's range, the view's forward
     * up: foes red, friends yellow, a vehicle's larger. Like a phosphor
     * screen, each sweep lights them where they are and they fade after */
    void motion_sensor(Proxy& p, u64 self, unit_hud_interface const& hud)
    {
        auto const* info = p.template get<PlayerInfo>(self);
        auto const* cam  = p.template get<PlayerCamera>(self);
        if(!info || !cam || !m_hudg)
            return;
        auto const& fg    = hud.motion_sensor_foreground;
        auto        frame = frame_of(fg.interface_bitmap, fg.sequence_index, 0);
        if(!frame)
            return;
        auto blip = frame_of(m_blip, 0, 0);
        if(!blip)
            return;
        Vecf2 const size   = frame->size * scale_of(fg);
        Vecf2 const corner = place(anchor_t::bottom_left, fg.anchor_offset, size);
        m_sensor_top[m_view->seat] = corner.y;
        /* The dial's centre, from the frame's bottom left; its radius is as far */
        Vecf2 const at_dial = Vecf2(hud.motion_sensor_center.anchor_offset.x, hud.motion_sensor_center.anchor_offset.y) *
                              scale_of(hud.motion_sensor_center);
        bool const  known  = at_dial.x > 0.f && at_dial.y > 0.f;
        Vecf2 const centre = known ? Vecf2(corner.x + at_dial.x, corner.y + size.y - at_dial.y) : corner + size * .5f;
        f32 const   dial   = known ? std::min(at_dial.x, at_dial.y) : std::min(size.x, size.y) * .5f;
        f32 const   radius = dial * sensor_ring;
        f32 const   range  = m_hudg->motion_sensor_range > 0.f ? m_hudg->motion_sensor_range : 20.f;

        Vecf3 const view    = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
        Vecf2 const forward = glm::dot(Vecf2(view), Vecf2(view)) > 1e-6f ? glm::normalize(Vecf2(view))
                                                                           : Vecf2{1.f, 0.f};
        Vecf2 const right{forward.y, -forward.x};
        auto&       sensor = m_sensors[std::min<u32>(m_view->seat, m_sensors.size() - 1)];
        if(sweep(sensor, centre, Vecf2(dial * 2.f)))
            sensor.blips.clear();
        else
        {
            draw_blips(sensor, *blip, centre, radius, range, forward, right, cam->camera.position);
            return;
        }
        auto const& game   = p.template subsystem<GameState>();
        auto const  my_team = [&]() -> i16 {
            if(game.kind != GameState::kind_t::multiplayer || !game.teams)
                return -1;
            for(auto const& pl : game.players)
                if(pl.player_idx == info->player_idx)
                    return pl.team;
            return -1;
        }();
        /* Objectives show wherever they are, at the rim when out of range */
        for(auto const& nav : game.nav_points)
        {
            if(nav.arrow != GameState::on_tracker || !meant_for(game, nav, *info))
                continue;
            Vecf3 at = nav.position;
            if(nav.object || nav.unit >= 0 || nav.net)
            {
                auto const* model = p.template get<Model>(marked(p, nav));
                if(!model)
                    continue;
                at = model->position;
            }
            sensor.blips.push_back({.at = Vecf2(at), .vehicle = false, .foe = false, .objective = true});
        }
        for(auto ent : p.template select<Model>())
        {
            if(game.no_tracker)
                break;
            if(ent.id() == self || ent.id() == info->riding.vehicle)
                continue;
            auto const& model = ent.template get<Model>();
            auto const* tag   = model.origin_object;
            if(!tag || !model.tick_posed)
                continue;
            bool const vehicle = tag->matches(blam::tag_class_t::vehi);
            auto const* status = p.template get<BipedStatus>(ent.id());
            auto const* other  = p.template get<PlayerInfo>(ent.id());
            if(!vehicle && (!status || status->dead))
                continue;
            if(other && other->riding.vehicle)
                continue;
            /* Standing still, or crouched along, it is not seen */
            f32 const speed = glm::distance(model.position, model.tick_position) * tick_rate;
            if(speed < sensor_speed)
                continue;
            Vecf2 const rel = Vecf2(model.position - cam->camera.position);
            f32 const   d   = glm::length(rel);
            if(d > range)
                continue;
            bool foe = true;
            if(other)
            {
                if(my_team >= 0)
                    for(auto const& pl : game.players)
                        if(pl.player_idx == other->player_idx)
                            foe = pl.team != my_team;
                if(game.kind != GameState::kind_t::multiplayer)
                    foe = false;
            } else if(auto const* actor = p.template get<Actor>(ent.id()))
                foe = hostile(actor->team);
            else if(!vehicle)
                continue;
            sensor.blips.push_back({Vecf2(model.position), vehicle, foe});
        }
        draw_blips(sensor, *blip, centre, radius, range, forward, right, cam->camera.position);
    }

    struct sensor_t
    {
        struct blip_t
        {
            Vecf2 at; /*!< World position when the sweep lit it */
            bool  vehicle;
            bool  foe;
            bool  objective{false};
        };
        f32                 phase{1.f}; /*!< Through the sweep, 0..1 */
        std::vector<blip_t> blips;
    };

    /* The sweep's glow grows out over the dial; true when a new one starts */
    bool sweep(sensor_t& sensor, Vecf2 centre, Vecf2 size)
    {
        sensor.phase += m_dt / sweep_seconds;
        bool const fresh = sensor.phase >= 1.f;
        if(fresh)
            sensor.phase = std::fmod(sensor.phase, 1.f);
        if(auto glow = frame_of(m_sweep, 0, 0))
        {
            f32 const fade = 1.f - sensor.phase;
            auto      ring = glow->sprite;
            Vecf2 const half = size * .5f * sensor.phase;
            ring.min   = centre - half;
            ring.max   = centre + half;
            /* No alpha: added to what is below, as light */
            ring.color = Vecf4(sweep_tint * (sweep_glow * fade * fade), 0.f);
            m_view->sprites.push_back(ring);
        }
        return fresh;
    }

    template<typename Frame>
    void draw_blips(
        sensor_t const& sensor, Frame const& blip, Vecf2 centre, f32 radius, f32 range,
        Vecf2 forward, Vecf2 right, Vecf3 const& eye)
    {
        f32 const glow = std::exp(-blip_decay * sensor.phase);
        for(auto const& b : sensor.blips)
        {
            Vecf2     rel = b.at - Vecf2(eye);
            f32 const far = glm::length(rel);
            if(b.objective && far > range * objective_rim)
                rel *= range * objective_rim / far;
            else if(far > range)
                continue;
            Vecf2 const at   = centre + Vecf2(glm::dot(rel, right), -glm::dot(rel, forward)) * (radius / range);
            f32 const   half = (b.vehicle ? blip_vehicle : blip_unit) * .5f;
            auto        dot  = blip.sprite;
            dot.min          = at - Vecf2(half);
            dot.max          = at + Vecf2(half);
            Vecf4 const tint = b.objective ? blip_objective : b.foe ? blip_foe : blip_friend;
            /* The sweep lights an objective as it reaches it, never quite fading */
            f32 const lit = !b.objective ? glow
                                         : std::max(std::exp(-blip_decay * glm::fract(sensor.phase - glm::distance(at, centre) *
                                                                                      sensor_ring / radius)),
                                                    objective_glow);
            dot.color     = Vecf4(Vecf3(tint) * lit, 0.f);
            m_view->sprites.push_back(dot);
        }
    }

    static bool meant_for(GameState const& game, GameState::nav_point_t const& nav, PlayerInfo const& info)
    {
        /* Players are all of the player team to the scripts */
        if(nav.player >= 0 ? nav.player != static_cast<i32>(info.player_idx)
                           : nav.team != static_cast<i16>(blam::scn::unit::team_t::player))
            return false;
        if(nav.mp_team >= 0)
            if(auto const* mine = game.player(info.player_idx); !mine || mine->team != nav.mp_team)
                return false;
        /* Not over one's own head: a flag carrier's marker is for the team */
        return nav.unit != static_cast<i32>(info.player_idx);
    }

    /* The scripts' nav points this player is shown: the waypoint arrow over
     * the spot when it is in view, else at the screen's edge turned toward
     * it */
    void nav_points(Proxy& p, PlayerInfo const& info, PlayerCamera const& cam)
    {
        using flags_t = blam::hud_globals::waypoint_arrow_t::flags_t;
        auto const& game = p.template subsystem<GameState>();
        auto const& navs = game.nav_points;
        if(navs.empty() || !m_hudg)
            return;
        auto arrows = m_hudg->waypoint_arrows.data(*m_magic);
        if(!arrows.has_value())
            return;
        Vecf4 const inset = m_hudg->waypoint_offsets; /* top, bottom, left, right */
        Vecf2 const lo{inset.z, inset.x};
        Vecf2 const hi{m_width - inset.w, HudScene::height - inset.y};
        for(auto const& nav : navs)
        {
            if(nav.arrow == GameState::on_tracker || nav.arrow == GameState::hidden || !meant_for(game, nav, info))
                continue;
            auto const* arrow = [&]() -> blam::hud_globals::waypoint_arrow_t const* {
                for(auto const& a : arrows.value())
                    if(a.name.str() == nav.arrow)
                        return &a;
                return arrows.value().empty() ? nullptr : &arrows.value()[0];
            }();
            if(!arrow)
                continue;
            Vecf3 at = nav.position;
            if(nav.object || nav.unit >= 0 || nav.net)
            {
                auto const* model = p.template get<Model>(marked(p, nav));
                if(!model)
                    continue;
                at = model->position;
            }
            at.z += nav.offset;
            Vecf4 const clip   = cam.matrix * Vecf4(at, 1.f);
            bool const  behind = clip.w <= 1e-4f;
            Vecf2 const ndc    = Vecf2(clip) / std::max(std::abs(clip.w), 1e-4f);
            Vecf2       spot{(ndc.x * .5f + .5f) * m_width, (.5f - ndc.y * .5f) * HudScene::height};
            bool const  inside = !behind && glm::all(glm::greaterThanEqual(spot, lo)) &&
                                glm::all(glm::lessThanEqual(spot, hi));
            auto frame = frame_of(
                m_hudg->waypoint_arrow_bitmap, inside ? arrow->on_screen_sequence : arrow->off_screen_sequence, 0);
            if(!frame)
                continue;
            f32 turn = 0.f;
            if(!inside)
            {
                /* Out along the way to it, to the inset edge */
                Vecf2 const middle = (lo + hi) * .5f;
                Vecf2       dir    = Vecf2(ndc.x, -ndc.y);
                if(glm::dot(dir, dir) < 1e-8f)
                    dir = {0.f, 1.f};
                Vecf2 const half = (hi - lo) * .5f;
                f32 const   t    = std::min(
                    std::abs(dir.x) > 1e-6f ? half.x / std::abs(dir.x) : 1e9f,
                    std::abs(dir.y) > 1e-6f ? half.y / std::abs(dir.y) : 1e9f);
                spot = middle + dir * t;
                if((arrow->flags & flags_t::dont_rotate_when_pointing_offscreen) == flags_t::none)
                    turn = std::atan2(-dir.x, dir.y); /* the art points down */
            }
            auto        sprite = frame->sprite;
            Vecf4 const color  = color_of(arrow->color);
            sprite.min         = spot - frame->size * (offset_scale * .5f);
            sprite.max         = spot + frame->size * (offset_scale * .5f);
            /* Lit in full colour; the opacity only lets the world show through */
            sprite.color       = Vecf4(Vecf3(color), arrow->opacity);
            sprite.rotation    = turn;
            m_view->sprites.push_back(sprite);
        }
    }

    /* A chevron over each teammate, anywhere on the map; faded far off so
     * a crowd doesn't clutter the view */
    void team_chevrons(Proxy& p, PlayerInfo const& info, PlayerCamera const& cam)
    {
        auto const& game = p.template subsystem<GameState>();
        auto const* mine = game.player(info.player_idx);
        if(game.kind != GameState::kind_t::multiplayer || !game.teams || !game.friend_marks || !mine || mine->team < 0 ||
           !m_hudg)
            return;
        auto arrows = m_hudg->waypoint_arrows.data(*m_magic);
        if(!arrows.has_value() || arrows.value().empty())
            return;
        auto frame = frame_of(m_hudg->waypoint_arrow_bitmap, arrows.value()[0].on_screen_sequence, 0);
        if(!frame)
            return;
        for(auto ent : p.template select<PlayerInfo, PlayerCamera, BipedStatus>())
        {
            auto [other, their_cam, status] = ent.components();
            auto const* theirs = game.player(other.player_idx);
            if(other.player_idx == info.player_idx || !theirs || theirs->team != mine->team || status.dead ||
               !other.spawned)
                continue;
            Vecf3 const at   = their_cam.camera.position + Vecf3{0.f, 0.f, chevron_rise};
            Vecf4 const clip = cam.matrix * Vecf4(at, 1.f);
            if(clip.w <= 1e-4f)
                continue;
            Vecf2 const ndc = Vecf2(clip) / clip.w;
            if(glm::any(glm::greaterThan(glm::abs(ndc), Vecf2(1.f))))
                continue;
            Vecf2 const spot{(ndc.x * .5f + .5f) * m_width, (.5f - ndc.y * .5f) * HudScene::height};
            f32 const   far  = glm::distance(at, cam.camera.position) > chevron_near ? chevron_far_alpha : 1.f;
            auto        sprite = frame->sprite;
            sprite.min         = spot - frame->size * (offset_scale * chevron_scale * .5f);
            sprite.max         = spot + frame->size * (offset_scale * chevron_scale * .5f);
            sprite.color       = Vecf4(.2f, 1.f, .2f, far);
            m_view->sprites.push_back(sprite);
        }
    }
    static constexpr f32 chevron_rise      = .35f; /* wu over the eye */
    static constexpr f32 chevron_near      = 15.f; /* wu; past it, faded */
    static constexpr f32 chevron_far_alpha = .4f;
    static constexpr f32 chevron_scale     = .6f;

    /* What a nav point marks: an object, a player's body, or an object
     * the server named that may only now have arrived */
    u64 marked(Proxy& p, GameState::nav_point_t const& nav)
    {
        if(nav.object)
            return nav.object;
        for(auto ent : p.template select<PlayerInfo>())
            if(nav.unit >= 0 && ent.template get<PlayerInfo>().player_idx == static_cast<u32>(nav.unit))
                return ent.id();
        if(nav.net)
            for(auto ent : p.template select<NetworkInfo>())
                if(ent.template get<NetworkInfo>().instance_id == nav.net)
                    return ent.id();
        return 0;
    }

    /* Players and humans stand together; everyone else is against them */
    static bool hostile(u16 team)
    {
        using team_t = blam::scn::unit::team_t;
        auto const t = static_cast<team_t>(team);
        return t != team_t::player && t != team_t::human;
    }

    static constexpr f32   tick_rate    = 30.f;
    static constexpr f32   sensor_ring  = .9f;  /* of the dial, used for blips */
    static constexpr f32   sensor_speed = .5f;  /* wu/s, slower goes unseen */
    static constexpr f32   blip_unit    = 5.f;  /* HUD px */
    static constexpr f32   blip_vehicle = 8.f;
    static constexpr f32   objective_rim = .755f; /* of the range, where far objectives stay */
    static constexpr f32   objective_glow = .4f;
    static inline Vecf4 const blip_objective{.85f, .9f, 1.f, 1.f};
    static inline Vecf4 const blip_foe{1.f, .15f, .1f, 1.f};
    static inline Vecf4 const blip_friend{1.f, .9f, .2f, 1.f};
    static constexpr f32   sweep_seconds = 1.f;  /* one sweep, and a blip's life */
    static constexpr f32   blip_decay    = 2.5f; /* e-folds over a sweep */
    static constexpr f32   sweep_glow    = .35f;
    static inline Vecf3 const sweep_tint{.45f, .75f, 1.f};

    /* ---- Weapon ---- */

    f32 value_of(attached_t to, state_t const& s, bool fraction) const
    {
        switch(to)
        {
        case attached_t::total_ammo:
            return fraction ? s.total / s.total_max : s.total;
        case attached_t::loaded_ammo:
            return fraction ? s.loaded / s.loaded_max : s.loaded;
        case attached_t::secondary_weapon_total_ammo:
            return s.secondary_total;
        case attached_t::secondary_weapon_loaded_ammo:
            return s.secondary_loaded;
        case attached_t::heat:
            return fraction ? s.heat : s.heat * 100.f;
        case attached_t::age:
            return fraction ? s.battery : std::round(s.battery * 100.f);
        default:
            return 0.f;
        }
    }

    /* Rounds are shown as they are, heat and age as a fraction */
    static bool counts(attached_t to)
    {
        return to == attached_t::total_ammo || to == attached_t::loaded_ammo ||
               to == attached_t::secondary_weapon_total_ammo ||
               to == attached_t::secondary_weapon_loaded_ammo;
    }

    bool on_this_map(weapon_hud_interface::use_on_map_type_t type) const
    {
        using map_t = weapon_hud_interface::use_on_map_type_t;
        return type == map_t::any || (type == map_t::multiplayer) == m_multiplayer;
    }

    /* Its elements, then its child's, down the chain */
    void weapon_hud(blam::tag_t const* tag, state_t const& s, u32 depth = 0)
    {
        using crosshair_t = weapon_hud_interface::crosshair_t;
        if(!tag || depth > max_child_depth)
            return;
        auto data = tag->template data<weapon_hud_interface>(*m_magic);
        if(!data.has_value())
            return;
        auto const&    hud    = *data.value();
        anchor_t const anchor = hud.screen_alignment.anchor;
        if(depth == 0)
            scope_mask(hud, s.zoom > 0);

        if(auto statics = hud.screen_alignment.static_elements.data(*m_magic); statics.has_value())
            for(auto const& el : statics.value())
                if(on_this_map(el.can_use_on_map_type))
                    background(anchor, el.background);
        if(auto meters = hud.meter_elements.data(*m_magic); meters.has_value())
            for(auto const& el : meters.value())
                if(on_this_map(el.can_use_on_map_type))
                {
                    bool const fraction = !counts(el.state_attached_to);
                    meter(anchor, el.meter, value_of(el.state_attached_to, s, fraction), fraction);
                }
        if(auto numbers = hud.number_elements.data(*m_magic); numbers.has_value())
            for(auto const& el : numbers.value())
            {
                if(!on_this_map(el.can_use_on_map_type))
                    continue;
                using nflags_t = grenade_hud_interface::numbers_t::flags_t;
                if((el.number.flags & nflags_t::only_show_when_zoomed) != nflags_t::none &&
                   s.zoom == 0)
                    continue;
                using wflags_t = decltype(el.number.weapon_flags);
                f32 value      = value_of(el.state_attached_to, s, false);
                if((el.number.weapon_flags & wflags_t::divide_number_by_clip_size) !=
                   wflags_t::none)
                    value = std::ceil(value / std::max(s.loaded_max, 1.f));
                number(anchor, el.number, static_cast<i32>(value));
            }

        /* Reticles for what the weapon needs */
        bool const empty      = s.loaded <= 0.f;
        bool const none_spare = s.total <= 0.f;
        auto const shown = [&](crosshair_t::crosshair_type_t type) {
            using type_t = crosshair_t::crosshair_type_t;
            switch(type)
            {
            case type_t::aim:
                return true;
            case type_t::zoom:
                return s.zoom > 0;
            case type_t::should_reload:
                return empty && !none_spare;
            case type_t::low_ammo_and_none_left_to_reload:
                return none_spare && s.loaded < s.loaded_max * low_ammo_fraction;
            case type_t::flash_when_firing_and_no_ammo:
                return empty && none_spare;
            default:
                return false;
            }
        };
        if(auto crosshairs = hud.crosshairs.data(*m_magic); crosshairs.has_value())
            for(auto const& ch : crosshairs.value())
            {
                if(!m_crosshair || !on_this_map(ch.can_use_on_map_type) || !shown(ch.crosshair_type))
                    continue;
                auto overlays = ch.crosshair_overlays.data(*m_magic);
                if(!overlays.has_value())
                    continue;
                using flags_t = weapon_hud_interface::crosshair_overlay_t::flags_t;
                auto const hidden = s.zoom > 0 ? flags_t::dont_show_when_zoomed
                                                : flags_t::show_only_when_zoomed;
                for(auto const& ov : overlays.value())
                {
                    if((ov.flags & hidden) != flags_t::none || blank(ov.colors.default_color))
                        continue;
                    /* A zoom readout's sequence has a sprite per zoom level */
                    i16 const level = ch.crosshair_type == crosshair_t::crosshair_type_t::zoom &&
                                              (ov.flags & flags_t::one_zoom_level) == flags_t::none
                                          ? static_cast<i16>(std::max(s.zoom - 1, 0))
                                          : i16(0);
                    push(anchor_t::center, ov, ch.crosshair_bitmap, ov.sequence_index,
                         reticle_color(ov, s.aimed), -1.f, {}, level);
                }
            }

        if(auto elements = hud.overlay_elements.data(*m_magic); elements.has_value())
            for(auto const& el : elements.value())
            {
                auto overlays = el.overlays.data(*m_magic);
                if(!on_this_map(el.can_use_on_map_type) || !overlays.has_value())
                    continue;
                using type_t = weapon_hud_interface::overlay_t::type_t;
                for(auto const& ov : overlays.value())
                    if((ov.type & (type_t::show_always | type_t::show_on_default)) !=
                           type_t::none &&
                       !blank(ov.colors.default_color))
                        push(anchor, ov, el.overlay_bitmap, ov.sequence_index,
                             color_of(ov.colors.default_color));
            }

        auto child = hud.child_hud.valid() ? m_index.find(hud.child_hud.tag_id) : m_index.end();
        weapon_hud(child != m_index.end() ? &(*child) : nullptr, s, depth + 1);
    }

    static state_t state_of(
        BipedEquipment::weapon_t const& held,
        BipedEquipment::weapon_t const& slung,
        blam::map_ptr const&            magic,
        u8                              zoom = 0)
    {
        state_t s{
            .total            = static_cast<f32>(held.rounds_total),
            .loaded           = static_cast<f32>(held.rounds_loaded),
            .secondary_total  = static_cast<f32>(slung.rounds_total),
            .secondary_loaded = static_cast<f32>(slung.rounds_loaded),
            .heat             = std::min(held.heat, 1.f),
            .battery          = 1.f - held.age,
            .zoom             = zoom,
        };
        auto triggers  = held.weapon->triggers.data(magic);
        auto magazines = held.weapon->magazines.data(magic);
        if(triggers.has_value() && !triggers.value().empty() && magazines.has_value())
            if(auto const i = triggers.value()[0].magazine;
               i >= 0 && static_cast<size_t>(i) < magazines.value().size())
            {
                auto const& magazine = magazines.value()[i];
                s.loaded_max = std::max<f32>(magazine.rounds_loaded_maximum, 1.f);
                s.total_max  = std::max<f32>(magazine.rounds_reserved_maximum, 1.f);
            }
        return s;
    }

    /* ---- Vehicles ---- */

    struct riding_t
    {
        bool                     armed{true}; /*!< Its own weapon in hand */
        blam::tag_t const*       hud{nullptr}; /*!< The seat's, over the biped's */
        BipedEquipment::weapon_t mounted{};    /*!< A gunner's, full */
    };

    /* A rider's seat: its HUD, and the vehicle's gun for its gunner */
    riding_t rider_of(Proxy& p, PlayerInfo const& info)
    {
        using flags_t       = blam::scn::unit::seat_t::seat_flags_t;
        auto const* vehicle = info.riding.vehicle ? p.template get<Model>(info.riding.vehicle) : nullptr;
        if(!vehicle || !vehicle->origin_object)
            return {};
        auto unit = vehicle->origin_object->template data<blam::scn::unit>(*m_magic);
        if(!unit.has_value())
            return {};
        auto seats = unit.value()[0].seats.data(*m_magic);
        if(!seats.has_value() || info.riding.seat < 0 ||
           static_cast<size_t>(info.riding.seat) >= seats.value().size())
            return {};
        auto const& seat = seats.value()[info.riding.seat];
        riding_t    out{.armed = (seat.flags & flags_t::allows_weapons) != flags_t::none};
        if(auto huds = seat.hud_interfaces.data(*m_magic); huds.has_value() && !huds.value().empty())
            if(auto tag = m_index.find(huds.value()[0].hud.tag_id);
               huds.value()[0].hud.valid() && tag != m_index.end())
                out.hud = &(*tag);
        auto weapons = unit.value()[0].weapons.data(*m_magic);
        if((seat.flags & flags_t::gunner) == flags_t::none || !weapons.has_value() ||
           weapons.value().empty())
            return out;
        auto tag = m_index.find(weapons.value()[0].weapon.tag_id);
        if(!weapons.value()[0].weapon.valid() || tag == m_index.end())
            return out;
        auto weapon = (*tag).template data<blam::scn::weapon>(*m_magic);
        if(!weapon.has_value())
            return out;
        out.mounted = {.weapon = weapon.value(), .tag = &(*tag)};
        auto triggers  = weapon.value()->triggers.data(*m_magic);
        auto magazines = weapon.value()->magazines.data(*m_magic);
        if(triggers.has_value() && !triggers.value().empty() && magazines.has_value())
            if(auto const i = triggers.value()[0].magazine;
               i >= 0 && static_cast<size_t>(i) < magazines.value().size())
            {
                out.mounted.rounds_loaded = static_cast<u16>(
                    std::max<i16>(magazines.value()[i].rounds_loaded_maximum, 0));
                out.mounted.rounds_total = static_cast<u16>(
                    std::max<i16>(magazines.value()[i].rounds_reserved_maximum, 0));
            }
        return out;
    }

    /* ---- Grenades ---- */

    void grenade_hud(blam::tag_t const* tag, i32 count)
    {
        if(!tag)
            return;
        auto data = tag->template data<grenade_hud_interface>(*m_magic);
        if(!data.has_value())
            return;
        auto const& hud = *data.value();
        background(hud.anchor, hud.grenade_hud_background);
        background(hud.anchor, hud.total_grenades_background);
        number(hud.anchor, hud.total_grenades_numbers, count);
        auto overlays = hud.total_grenades_overlays.overlays.data(*m_magic);
        if(!overlays.has_value())
            return;
        using type_t = grenade_hud_interface::overlay_t::type_t;
        type_t const now = count > 0 ? type_t::show_on_default : type_t::show_on_empty;
        for(auto const& ov : overlays.value())
            if((ov.type & (now | type_t::show_always)) != type_t::none &&
               !blank(ov.colors.default_color))
                push(hud.anchor, ov, hud.total_grenades_overlays.overlay_bitmap,
                     ov.sequence_index, color_of(ov.colors.default_color));
    }

    /* A cutscene title, in the 640x480 space the tag places it in, centred
     * on the window */
    void title(Proxy& p, CinematicState::title_t& t, f32 dt, Vecf2 window)
    {
        t.elapsed += dt;
        f32 const   scale = window.y / HudScene::height;
        f32 const   left  = window.x * .5f - 320.f * scale;
        f32 const   x     = glm::mix(t.bounds.y, t.bounds.w, t.align);
        Vecf4       color = t.color;
        color.a *= t.opacity();
        p.template subsystem<ScreenText>().lines.push_back({
            .text     = t.text,
            .baseline = {left + x * scale, (t.bounds.x + t.bounds.z) * .5f * scale},
            .color    = color,
            .align    = t.align,
        });
    }

    /* Who a spectator follows, and the button to follow another */
    void watched(Proxy& p, PlayerCamera const& cam, Vecf2 window)
    {
        std::u16string text = u"%y-button Follow a player";
        if(cam.watched >= 0)
            text = wide(name_of(p, static_cast<u32>(cam.watched))) + u"   %y-button Next player";
        prompt(p, std::move(text), window);
    }

    /* A line at the bottom of the view, for those without a HUD */
    static void prompt(Proxy& p, std::u16string text, Vecf2 window)
    {
        f32 const scale = window.y / HudScene::height;
        p.template subsystem<ScreenText>().lines.push_back({
            .text     = std::move(text),
            .baseline = {window.x * .5f, window.y - 24.f * scale},
            .color    = Vecf4(1.f, 1.f, 1.f, .8f),
            .align    = .5f,
        });
    }

    /* Every local seat is at the birds-eye view, until the server lets it go */
    static bool awaits_spawn(Proxy& p)
    {
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded)
            return false;
        bool any = false;
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = player.components();
            if(info.is_remote() || info.bot || !cam.is_active())
                continue;
            if(info.spawned || info.permissions.camera || info.permissions.spectator)
                return false;
            any = true;
        }
        return any;
    }

    /* Who it waits for, in the bottom bar of the letterbox beside the spinner */
    static void spawn_wait(Proxy& p, f32 opacity, Vecf2 window)
    {
        u32 loaded = 0, total = 0;
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = player.components();
            if(info.permissions.spectator || (!info.is_remote() && !info.bot && !cam.is_active()))
                continue;
            total++;
            loaded += info.loading_progress >= 100;
        }
        f32 const scale = window.y / HudScene::height;
        p.template subsystem<ScreenText>().lines.push_back({
            .text     = loaded < total ? wide(fmt::format("Waiting for players to load in {}/{}", loaded, total))
                                       : std::u16string(u"Get ready"),
            .baseline = {window.x - 56.f * scale, window.y - 20.f * scale},
            .color    = Vecf4(1.f, 1.f, 1.f, .8f * opacity),
            .align    = 1.f,
        });
    }

    /* In the bottom bar of the letterbox, right-aligned */
    void skip_prompt(Proxy& p, Vecf2 window)
    {
        f32 const scale = window.y / HudScene::height;
        p.template subsystem<ScreenText>().lines.push_back({
            .text     = u"%a-button Skip",
            .baseline = {window.x * .5f + 300.f * scale, window.y - 18.f * scale},
            .color    = Vecf4(1.f, 1.f, 1.f, .8f),
            .align    = 1.f,
        });
    }

    /* ---- Messages ---- */

    using run_t = HudScene::text_t::run_t;

    /* Icons past the hudg's buttons are game actions, then values the
     * message is given */
    static constexpr i32 first_action = 18;
    static constexpr i32 first_value  = 32;
    /* Each action's button on the Xbox's default layout; -1 for unknown */
    static constexpr auto action_buttons = std::to_array<libc_types::i8>({
        2,  /* action: X */
        6,  /* throw grenade: left trigger */
        7,  /* fire: right trigger */
        5,  /* flashlight: white */
        0,  /* jump: A */
        1,  /* melee: B */
        3,  /* switch weapons: Y */
        -1, -1,
        14, /* crouch: left thumb */
        -1, -1,
        16, /* move: left stick */
        17, /* look: right stick */
    });

    /* The fields of a hudg button icon or a messaging_information */
    struct icon_t
    {
        i16           sequence_index;
        i16           width_offset;
        blam::vec2i16 offset;
        blam::argb8_t color;
        u8            flags;
    };

    /* A sprite of the hudg's message icons, placed and spaced as the icon
     * says */
    std::optional<run_t> icon_run(icon_t const& icon, Vecf4 const& color)
    {
        using flags_t = blam::hud_globals::button_icon_t::flags_t;
        auto const bitmap = m_hudg ? m_index.find(m_hudg->icon_bitmap.tag_id) : m_index.end();
        if(bitmap == m_index.end())
            return std::nullopt;
        auto header = (*bitmap).template data<blam::bitm::header_t>(*m_magic);
        if(!header.has_value())
            return std::nullopt;
        /* Some shipped tags point past the sheet */
        auto seqs = header.value()->sequences.data(*m_magic);
        if(!seqs.has_value() || icon.sequence_index < 0 ||
           static_cast<size_t>(icon.sequence_index) >= seqs.value().size())
            return std::nullopt;
        auto frame = frame_of(m_hudg->icon_bitmap, icon.sequence_index, 0);
        if(!frame)
            return std::nullopt;
        auto const  has    = [&icon](flags_t f) { return (icon.flags & static_cast<u8>(f)) != 0; };
        Vecf2 const offset = Vecf2(icon.offset.x, icon.offset.y) * offset_scale;
        frame->size        *= sprite_scale;
        frame->sprite.min   = offset;
        frame->sprite.max   = offset + frame->size;
        frame->sprite.color = has(flags_t::override_default_color) ? color_of(icon.color) : color;
        return run_t{
            .icon    = frame->sprite,
            .advance = has(flags_t::width_offset_is_absolute_icon_width)
                           ? icon.width_offset * offset_scale
                           : frame->size.x + icon.width_offset * offset_scale,
        };
    }

    /* A button icon of the hudg, or its stand-in text */
    std::optional<run_t> button_run(i32 button)
    {
        using flags_t = blam::hud_globals::button_icon_t::flags_t;
        if(!m_hudg)
            return std::nullopt;
        auto buttons = m_hudg->button_icons.data(*m_magic);
        if(!buttons.has_value() || button < 0 || static_cast<size_t>(button) >= buttons.value().size())
            return std::nullopt;
        auto const& b = buttons.value()[button];
        if((static_cast<u8>(b.flags) & static_cast<u8>(flags_t::use_text_from_string_list)) == 0)
            return icon_run({b.sequence_index, b.width_offset, b.offset, b.color, static_cast<u8>(b.flags)}, icon_color());
        auto const list = located_of<blam::ui::unicode_string_list>(m_hudg->alternate_icon_text);
        if(!list)
            return std::nullopt;
        auto subs = list->first->data.data(list->second);
        if(!subs.has_value() || b.text_index < 0 || static_cast<size_t>(b.text_index) >= subs.value().size())
            return std::nullopt;
        auto text = subs.value()[b.text_index].str(list->second);
        if(!text.has_value())
            return std::nullopt;
        return run_t{.text = std::u16string(text.value())};
    }

    Vecf4 icon_color() const
    {
        /* Stored a, r, g, b */
        return m_hudg ? Vecf4(m_hudg->icon_color.y, m_hudg->icon_color.z, m_hudg->icon_color.w, m_hudg->icon_color.x)
                      : Vecf4(1.f);
    }

    /* A message as runs of text and icons; `values` stand in for the icons
     * past the actions */
    std::vector<run_t> message_of(
        blam::hud_message_text const* hmt,
        blam::map_ptr const&          magic,
        std::string_view              name,
        std::span<run_t const>        values = {})
    {
        std::vector<run_t> out;
        if(!hmt)
            return out;
        auto messages = hmt->messages.data(magic);
        auto elements = hmt->elements.data(magic);
        auto text     = hmt->text(magic);
        if(!messages.has_value() || !elements.has_value() || !text.has_value())
            return out;
        auto const message = std::find_if(messages.value().begin(), messages.value().end(), [name](auto const& m) {
            return m.name.str() == name;
        });
        if(message == messages.value().end())
            return out;
        using type_t = blam::hud_message_text::element_t::type_t;
        auto append  = [&out](run_t run) {
            if(out.empty() || out.back().icon)
                out.emplace_back();
            out.back().text += run.text;
            out.back().icon    = run.icon;
            out.back().advance = run.advance;
        };
        size_t at = static_cast<size_t>(std::max<i16>(message->text_start, 0));
        for(i32 i = 0; i < message->element_count; i++)
        {
            size_t const e = static_cast<size_t>(message->element_start) + i;
            if(e >= elements.value().size())
                break;
            auto const& element = elements.value()[e];
            if(element.type == type_t::text)
            {
                auto const     chars = text.value().subspan(std::min(at, text.value().size()));
                std::u16string run(chars.begin(), chars.begin() + std::min<size_t>(std::max<libc_types::i8>(element.data, 0), chars.size()));
                run.erase(std::find(run.begin(), run.end(), u'\0'), run.end());
                /* "|n" breaks the line */
                for(size_t n; (n = run.find(u"|n")) != std::u16string::npos;)
                    run.replace(n, 2, u"\n");
                append({.text = run});
                at += static_cast<size_t>(std::max<libc_types::i8>(element.data, 0));
                continue;
            }
            i32 const icon = element.data;
            std::optional<run_t> run;
            if(icon >= first_value)
            {
                if(static_cast<size_t>(icon - first_value) < values.size())
                    run = values[icon - first_value];
            } else if(icon >= first_action)
            {
                if(static_cast<size_t>(icon - first_action) < action_buttons.size())
                    run = button_run(action_buttons[icon - first_action]);
            } else
                run = button_run(icon);
            if(run)
                append(*run);
        }
        return out;
    }

    /* Flashing for its first few beats of each period, as hudg's help text
     * colors say */
    static bool lit(unit_hud_interface::colors_t const& c, bool flash, f32 t)
    {
        using flags_t = unit_hud_interface::colors_t::flash_flags_t;
        bool on       = false;
        if(flash && c.flash_period > 0.f)
        {
            f32 const in   = std::fmod(t, c.flash_period);
            f32 const beat = c.flash_length + c.flash_delay;
            i32 const n    = beat > 0.f ? static_cast<i32>(in / beat) : 0;
            on             = n < c.num_flashes && in - n * beat < c.flash_length;
        }
        if((c.flash_flags & flags_t::reverse_default_flashing_colors) != flags_t::none)
            on = !on;
        return on;
    }

    static Vecf4 flashing(unit_hud_interface::colors_t const& c, bool flash, f32 t)
    {
        Vecf4 const color = color_of(lit(c, flash, t) ? c.flashing_color : c.default_color);
        /* Glyphs are drawn over the world, not added to it */
        return Vecf4(Vecf3(color), 1.f);
    }

    /* The weapon a press of use would swap the one in hand for */
    blam::scn::weapon const* offered(Proxy& p, PlayerInfo const& info)
    {
        auto const* model = info.offered.weapon ? p.template get<Model>(info.offered.weapon) : nullptr;
        if(!model || !model->origin_object)
            return nullptr;
        auto weapon = model->origin_object->template data<blam::scn::weapon>(*m_magic);
        return weapon.has_value() ? weapon.value() : nullptr;
    }

    /* The scripts' help text, and what the player could pick up */
    void messages(Proxy& p, CinematicState const& cinematic, PlayerInfo const& info, PlayerCamera const& cam, BipedEquipment const& equip)
    {
        if(!m_hudg)
            return;
        Vecf2 const at = place(m_hudg->anchor, m_hudg->placement.anchor_offset, Vecf2());
        countdown(cinematic.timer);
        if(cinematic.help.shown && !cinematic.help.message.empty())
            if(auto runs = message_of(m_messages, *m_magic, cinematic.help.message); !runs.empty())
                m_view->texts.push_back({
                    .runs  = std::move(runs),
                    .at    = at,
                    .color = flashing(m_hudg->help_text_colors, cinematic.help.flash, cinematic.help.elapsed),
                });
        checkpoint_notice(at);
        stray_notice(p, info, cam, at);
        /* A seat in reach is what use boards, so its prompt comes first */
        if(auto runs = seat_prompt(p, info); !runs.empty())
        {
            Vecf4 const text = m_hudg->text_color;
            m_view->texts.push_back({
                .runs  = std::move(runs),
                .at    = at,
                .color = Vecf4(text.y, text.z, text.w, 1.f),
                .below = !m_view->texts.empty(),
            });
            return;
        }
        if(auto runs = device_prompt(p, info, cam); !runs.empty())
        {
            Vecf4 const text = m_hudg->text_color;
            m_view->texts.push_back({
                .runs  = std::move(runs),
                .at    = at,
                .color = Vecf4(text.y, text.z, text.w, 1.f),
                .below = !m_view->texts.empty(),
            });
            return;
        }
        auto const* weapon = offered(p, info);
        auto hud = weapon && weapon->hud_interface.valid() ? m_index.find(weapon->hud_interface.tag_id) : m_index.end();
        if(hud == m_index.end())
            return;
        auto wphi = (*hud).template data<weapon_hud_interface>(*m_magic);
        if(!wphi.has_value())
            return;
        auto const& info_ = wphi.value()->messaging_information;
        auto const  icon  = icon_run(
            {info_.sequence_index,
             info_.width_offset,
             info_.offset_from_reference_corner,
             info_.override_icon_color,
             static_cast<u8>(info_.flags)},
            icon_color());
        if(!icon)
            return;
        Vecf4 const text = m_hudg->text_color;
        if(auto runs = message_of(m_global_messages, m_global_magic, "swap_weapon", std::span(&*icon, 1)); !runs.empty())
            m_view->texts.push_back({
                .runs  = std::move(runs),
                .at    = at,
                .color = Vecf4(text.y, text.z, text.w, 1.f),
                .below = !m_view->texts.empty(),
            });
    }

    /* "Checkpoint... done", for as long as the hudg keeps its messages up */
    void checkpoint_notice(Vecf2 const& at)
    {
        f32 const left = m_hudg->up_time + m_hudg->fade_time - m_saved_ago;
        if(left <= 0.f)
            return;
        auto run = string_of(m_hudg->item_message_text, checkpoint_done);
        if(!run)
            return;
        Vecf4 const text = m_hudg->text_color;
        f32 const   fade = m_hudg->fade_time > 0.f ? std::min(left / m_hudg->fade_time, 1.f) : 1.f;
        m_view->texts.push_back({
            .runs  = {std::move(*run)},
            .at    = at,
            .color = Vecf4(text.y, text.z, text.w, fade),
            .below = !m_view->texts.empty(),
        });
    }

    /* Co-op: too far from the leader, who it is brought back to before long */
    void stray_notice(Proxy& p, PlayerInfo const& info, PlayerCamera const& cam, Vecf2 const& at)
    {
        if(p.template subsystem<GameState>().kind != GameState::kind_t::campaign)
            return;
        auto const lead = coop::leader(p);
        auto const* own = lead ? p.template get<PlayerInfo>(lead->id) : nullptr;
        if(!own || own->player_idx == info.player_idx ||
           !coop::strays(*lead, 0, info, cam, coop::stray_warn))
            return;
        Vecf4 const text = m_hudg->text_color;
        m_view->texts.push_back({
            .runs  = {{.text = u"Return to your partner"}},
            .at    = at,
            .color = Vecf4(text.y, text.z, text.w, 1.f),
            .below = !m_view->texts.empty(),
        });
    }

    /* A string of the hudg's icon text list, as a run */
    std::optional<run_t> icon_text(i32 index)
    {
        return m_hudg ? string_of(m_hudg->alternate_icon_text, index) : std::nullopt;
    }

    template<typename Ref>
    std::optional<run_t> string_of(Ref const& strings, i32 index)
    {
        auto const list = located_of<blam::ui::unicode_string_list>(strings);
        if(!list)
            return std::nullopt;
        auto subs = list->first->data.data(list->second);
        if(!subs.has_value() || index < 0 || static_cast<size_t>(index) >= subs.value().size())
            return std::nullopt;
        auto text = subs.value()[index].str(list->second);
        if(!text.has_value())
            return std::nullopt;
        return run_t{.text = std::u16string(text.value())};
    }

    /* "Press X to <word>" for a control in reach whose object names one in
     * the hudg's icon text, else "Press X to touch device" */
    std::vector<run_t> device_prompt(Proxy& p, PlayerInfo const& info, PlayerCamera const& cam)
    {
        if(info.riding.vehicle != 0)
            return {};
        auto const aimed = aimed_control(p, cam);
        if(!aimed.usable)
            return {};
        auto const* control = p.template get<DeviceState>(aimed.id)->control;
        if(i16 const word = control->export_.hud_msg.index; word > 0)
            if(auto const run = icon_text(word))
                return message_of(m_global_messages, m_global_magic, "custom_device", std::span(&*run, 1));
        return message_of(m_global_messages, m_global_magic, "touch_device");
    }

    /* The scripts' countdown as m:ss, in the hudg's text colour until it
     * runs into its warning time */
    void countdown(CinematicState::timer_t const& timer)
    {
        if(!timer.shown)
            return;
        auto const seconds = (std::max<libc_types::i64>(timer.ticks, 0) + 29) / 30;
        auto const text    = fmt::format("{}:{:02}", seconds / 60, seconds % 60);
        Vecf4 const normal = m_hudg->text_color;
        bool const  warn   = timer.ticks <= timer.warning;
        m_view->texts.push_back({
            .runs  = {{.text = std::u16string(text.begin(), text.end())}},
            .at    = place(static_cast<anchor_t>(std::min<u16>(timer.corner, 4)),
                        blam::vec2i16{timer.x, timer.y},
                        Vecf2(countdown_width, countdown_height)),
            .color = warn ? Vecf4(1.f, .25f, .2f, 1.f) : Vecf4(normal.y, normal.z, normal.w, 1.f),
        });
    }
    static constexpr f32 countdown_width  = 36.f; /* px, "0:00" in the HUD font */
    static constexpr f32 countdown_height = 14.f;

    /* A screen effect's mask over the whole view, under the rest of the
     * HUD: the sniper scope's frame */
    void scope_mask(weapon_hud_interface const& hud, bool zoomed)
    {
        using flags_t = weapon_hud_interface::screen_effect_t::flags_t;
        auto effects  = hud.screen_effects.data(*m_magic);
        if(!effects.has_value())
            return;
        for(auto const& fx : effects.value())
        {
            if((static_cast<u16>(fx.mask.flags) & static_cast<u16>(flags_t::only_when_zoomed)) && !zoomed)
                continue;
            auto const& bitmap = m_split && fx.mask.mask_splitscreen.valid() ? fx.mask.mask_splitscreen
                                                                             : fx.mask.mask_fullscreen;
            auto frame = frame_of(bitmap, 0, 0);
            if(!frame)
                continue;
            /* At its own size in the Xbox's 480-line view, a split view's
             * half as tall; centred, and its corner fills around it */
            Vecf2 const size = frame->size / std::max(m_view_rect.w, .25f);
            Vecf2 const at   = (Vecf2(m_width, HudScene::height) - size) * .5f;
            sprite_t    mask = frame->sprite;
            mask.min         = at;
            mask.max         = at + size;
            m_view->masks.push_back(mask);
            sprite_t fill = mask;
            fill.uv       = Vecf4(Vecf2(glm::mix(mask.uv.x, mask.uv.z, .002f), glm::mix(mask.uv.y, mask.uv.w, .002f)),
                            Vecf2(glm::mix(mask.uv.x, mask.uv.z, .002f), glm::mix(mask.uv.y, mask.uv.w, .002f)));
            for(Vecf4 const band : {Vecf4(0.f, 0.f, m_width, std::max(at.y, 0.f)),
                                    Vecf4(0.f, at.y + size.y, m_width, HudScene::height),
                                    Vecf4(0.f, at.y, std::max(at.x, 0.f), at.y + size.y),
                                    Vecf4(at.x + size.x, at.y, m_width, at.y + size.y)})
                if(band.z > band.x && band.w > band.y)
                {
                    fill.min = Vecf2(band.x, band.y);
                    fill.max = Vecf2(band.z, band.w);
                    m_view->masks.push_back(fill);
                }
            /* Its blur grows as the view narrows */
            auto const& conv = fx.convolution;
            if((static_cast<u16>(conv.flags) & static_cast<u16>(flags_t::only_when_zoomed)) && !zoomed)
                continue;
            Vecf2 const fov = conv.fov_in_bounds;
            f32 const   t   = fov.x > fov.y ? std::clamp((fov.x - m_fov) / (fov.x - fov.y), 0.f, 1.f) : 1.f;
            f32 const   radius = glm::mix(conv.radius_out_bounds.x, conv.radius_out_bounds.y, t);
            if(radius > 0.f && m_post)
                m_post->zoom_blurs.push_back({
                    .view  = m_view_rect,
                    .mask_rect = Vecf4(at.x / m_width, at.y / HudScene::height, size.x / m_width, size.y / HudScene::height),
                    .span  = radius * blur_span,
                    .mask  = &static_cast<blam::tagref_t const&>(bitmap),
                    .image = 0,
                });
        }
    }
    /* Of the way to the view's centre, per pixel of convolution radius */
    static constexpr f32 blur_span = 1.f / 80.f;

    /* A view's place in the composite, from the bottom left, split as the
     * viewports are */
    static Vecf4 view_rect(size_t k, size_t views)
    {
        if(views <= 1)
            return {0.f, 0.f, 1.f, 1.f};
        if(views == 2)
            return {0.f, k == 0 ? .5f : 0.f, 1.f, .5f};
        return {.5f * static_cast<f32>(k % 2), k < 2 ? .5f : 0.f, .5f, .5f};
    }

    /* The objective the scripts set, as text */
    std::u16string objective_text(std::string_view name)
    {
        std::u16string out;
        if(m_magic)
            for(auto const& run : message_of(m_messages, *m_magic, name))
                out += run.text;
        return out;
    }

    /* "Press X to enter <seat> seat of <vehicle>": the seat's and the
     * vehicle's words are indices into the hudg's icon text. "ask for" one
     * someone gives up */
    std::vector<run_t> seat_prompt(Proxy& p, PlayerInfo const& info)
    {
        auto const* vehicle = info.offered.vehicle ? p.template get<Model>(info.offered.vehicle) : nullptr;
        if(!vehicle || !vehicle->origin_object || info.offered.seat < 0)
            return {};
        auto unit = vehicle->origin_object->template data<blam::scn::unit>(*m_magic);
        if(!unit.has_value())
            return {};
        auto seats = unit.value()[0].seats.data(*m_magic);
        if(!seats.has_value() || static_cast<size_t>(info.offered.seat) >= seats.value().size())
            return {};
        auto const role = icon_text(seats.value()[info.offered.seat].hud_text_message_index);
        auto const name = icon_text(unit.value()[0].export_.hud_msg.index);
        if(!role || !name)
            return {};
        if(info.offered.occupant)
        {
            run_t const take{.text = u"ask for " + role->text + u" seat of " + name->text};
            return message_of(m_global_messages, m_global_magic, "custom_device", std::span(&take, 1));
        }
        std::array<run_t, 2> const values{*role, *name};
        return message_of(m_global_messages, m_global_magic, "enter_vehicle", values);
    }

    /* ---- Scoreboard ---- */

    static std::u16string wide(std::string_view text)
    {
        return std::u16string(text.begin(), text.end());
    }

    /* ---- Kill messages ---- */

    /* PC maps' ui\multiplayer_game_text, by place; Xbox maps carry none and
     * get the same words */
    enum game_text_t : size_t
    {
        text_guardians     = 76,
        text_vehicle       = 77,
        text_killed_by     = 78,
        text_betrayed_by   = 79,
        text_suicide       = 81,
        text_you_betrayed  = 82,
        text_you_killed    = 88,
        text_odd_man_out   = 95,
        text_first_place   = 102, /* on to 117; 16 more from "tied for first place" */
        text_tied_first    = 118,
        text_even          = 134,
        text_winning       = 135,
        text_losing        = 136,
        text_tied          = 137,
        text_you_scored    = 141,
        text_enemy_scored  = 142,
        text_ally_scored   = 143,
        text_enemy_has     = 145,
        text_ally_has      = 147,
        text_your_returned = 149,
        text_their_returned = 150,
        text_standing_time = 155,
        text_you_are_it    = 159,
        text_ally_is_it    = 160,
        text_is_it         = 161,
        text_you_have_ball = 162,
        text_ally_has_ball = 163,
        text_has_ball      = 164,
        text_one_flag      = 174,
        text_flags         = 175,
        text_laps_complete = 176,
        text_lap           = 177,
        text_new_target    = 180,
    };

    std::u16string game_text(game_text_t index, std::string_view fallback) const
    {
        return index < m_game_text.size() && !m_game_text[index].empty() ? m_game_text[index] : wide(fallback);
    }

    /* %s filled in order */
    static std::u16string fill(std::u16string const& format, std::initializer_list<std::u16string> names)
    {
        std::u16string out;
        auto           name = names.begin();
        for(size_t i = 0; i < format.size(); i++)
            if(format[i] == u'%' && i + 1 < format.size() && format[i + 1] == u's' && name != names.end())
            {
                out += *name++;
                i++;
            } else
                out += format[i];
        return out;
    }

    /* The deaths and chat of the last few seconds, as this player is told
     * them: their own kills as theirs, betrayals as such, the rest by what
     * did it; under them, the line this seat is typing. Set in the full
     * typeface, which has the characters chat needs */
    /* Under the reticle, the name of the player it rests on, in its colour */
    void aimed_name(Proxy& p, BipedEquipment const& equip)
    {
        auto const& game = p.template subsystem<GameState>();
        auto const* info = equip.aimed_unit ? p.template get<PlayerInfo>(equip.aimed_unit) : nullptr;
        if(game.kind != GameState::kind_t::multiplayer || !info || info->name.empty() || !m_crosshair ||
           p.template subsystem<ChatState>().streaming())
            return;
        Vecf4 const color = equip.aimed > 0 ? Vecf4(1.f, .2f, .2f, 1.f) : Vecf4(.3f, 1.f, .3f, 1.f);
        m_view->typeset.push_back({
            .runs    = {{info->name, color}},
            .at      = {m_width * .5f, HudScene::height * .5f + aimed_name_drop},
            .size    = aimed_name_em,
            .shadow  = true,
            .centred = true,
        });
    }
    static constexpr f32 aimed_name_drop = 34.f; /* HUD units under the screen's centre */
    static constexpr f32 aimed_name_em   = 11.f;

    static std::u16string shown_name(Proxy& p, u32 player_idx)
    {
        if(!p.template subsystem<ChatState>().streaming())
            for(auto player : p.template select<PlayerInfo>())
                if(auto const& info = player.template get<PlayerInfo>(); info.player_idx == player_idx && !info.name.empty())
                    return wide(info.name);
        return wide(fmt::format("Player {}", player_idx + 1));
    }

    void kill_feed(Proxy& p, PlayerInfo const& viewer)
    {
        auto&       chat   = p.template subsystem<ChatState>();
        bool const  typing = chat.typing && chat.typing->seat == viewer.seat_idx;
        if((m_feed.empty() && !typing) || !m_hudg)
            return;
        auto const& game    = p.template subsystem<GameState>();
        auto const  name_of = [&p](u32 player_idx) { return shown_name(p, player_idx); };
        auto const teammates = [&game](u32 a, u32 b) {
            auto const *x = game.player(a), *y = game.player(b);
            return game.teams && x && y && x->team >= 0 && x->team == y->team;
        };
        Vecf4 const kill_color = Vecf4(m_hudg->text_color.y, m_hudg->text_color.z, m_hudg->text_color.w, 1.f);
        using run_t = HudScene::typeset_t::run_t;
        std::vector<std::vector<run_t>> lines;
        for(auto const& entry : m_feed)
        {
            if(entry.chat && chat.streaming())
                continue;
            if(entry.chat)
            {
                std::string name;
                for(auto player : p.template select<PlayerInfo>())
                    if(auto const& info = player.template get<PlayerInfo>();
                       info.player_idx == entry.chat->player_idx && !info.name.empty())
                        name = info.name;
                if(name.empty())
                    name = fmt::format("Player {}", entry.chat->player_idx + 1);
                /* Its speaker in their team's colour */
                auto const* speaker = game.player(entry.chat->player_idx);
                Vecf4 const color   = !game.teams || !speaker ? name_color
                                      : speaker->team == 0    ? red
                                      : speaker->team == 1    ? blue
                                                              : name_color;
                lines.push_back({{name + ":", color}, {" " + entry.chat->text, chat_color}});
                continue;
            }
            if(entry.notice_for)
            {
                if(*entry.notice_for == viewer.player_idx)
                    lines.push_back({{utf8::utf16to8(entry.notice), kill_color}});
                continue;
            }
            auto const& kill      = entry.kill;
            if(entry.target_of >= 0)
            {
                if(entry.target_of == static_cast<i32>(viewer.player_idx))
                    lines.push_back(
                        {{utf8::utf16to8(fill(game_text(text_new_target, "New Target %s"), {name_of(kill.victim)})),
                          kill_color}});
                continue;
            }
            bool const  by_player = kill.killer != ObjectHitEvent::no_player;
            std::u16string line;
            if(by_player && kill.killer == kill.victim)
                line = fill(game_text(text_suicide, "%s committed suicide"), {name_of(kill.victim)});
            else if(by_player && kill.killer == viewer.player_idx)
                line = teammates(kill.killer, kill.victim)
                           ? fill(game_text(text_you_betrayed, "You betrayed %s"), {name_of(kill.victim)})
                           : fill(game_text(text_you_killed, "You killed %s"), {name_of(kill.victim)});
            else if(by_player)
                line = fill(
                    teammates(kill.killer, kill.victim) ? game_text(text_betrayed_by, "%s was betrayed by %s")
                                                        : game_text(text_killed_by, "%s was killed by %s"),
                    {name_of(kill.victim), name_of(kill.killer)});
            else if(kill.cause == UnitKilledEvent::vehicle)
                line = fill(game_text(text_vehicle, "%s was killed by a vehicle"), {name_of(kill.victim)});
            else
                line = fill(game_text(text_guardians, "%s was killed by the guardians"), {name_of(kill.victim)});
            lines.push_back({{utf8::utf16to8(line), kill_color}});
        }
        /* Above the motion sensor, oldest on top; the line being typed has
         * the row under them to itself. The top left is the prompts' */
        auto const sensor = m_sensor_top.find(m_view->seat);
        f32 const  top = sensor != m_sensor_top.end() ? sensor->second : HudScene::height - safe_inset.y - feed_bottom;
        f32 const  input    = top - feed_gap - feed_descent;
        f32        baseline = input - feed_line - feed_input_gap - feed_line * (static_cast<f32>(lines.size()) - 1.f);
        for(auto& runs : lines)
        {
            m_view->typeset.push_back({
                .runs      = std::move(runs),
                .at        = {safe_inset.x, baseline},
                .size      = feed_em,
                .max_width = m_width * feed_width,
                .shadow    = true,
            });
            baseline += feed_line;
        }
        if(!typing)
            return;
        m_view->typeset.push_back({
            .runs      = {{"Say:", name_color}, {" " + chat.typing->text + chat.typing->composing + "_", chat_color}},
            .at        = {safe_inset.x, input},
            .size      = feed_em,
            .max_width = m_width * feed_width,
            .shadow    = true,
            .backing   = typing_backing,
        });
        chat.typing->area = {
            static_cast<i32>(m_view_px.x + safe_inset.x * m_view_px.z),
            static_cast<i32>(m_view_px.y + (input - feed_em) * m_view_px.z),
            static_cast<i32>(m_width * feed_width * m_view_px.z),
            static_cast<i32>(feed_line * m_view_px.z),
        };
    }

    /* Kill in order: a line as a player here is given someone else to kill,
     * told by their marker */
    void new_targets(Proxy& p)
    {
        auto const& game = p.template subsystem<GameState>();
        if(game.nav_points.empty() || game.game_type != GameSetup::game_type_t::slayer)
            return;
        for(auto ent : p.template select<PlayerInfo>())
        {
            auto const& info = ent.template get<PlayerInfo>();
            if(!info.is_local_seat())
                continue;
            for(auto const& nav : game.nav_points)
            {
                if(nav.unit < 0 || nav.player != static_cast<i32>(info.player_idx))
                    continue;
                /* The first goes unsaid, as on the Xbox */
                auto const [last, first] = m_targets.try_emplace(info.player_idx, nav.unit);
                if(!first && last->second != nav.unit)
                    m_feed.push_back({.kill = {.victim = static_cast<u32>(nav.unit)}, .target_of = nav.player});
                last->second = nav.unit;
            }
        }
    }

    /* What changed in the game's objectives, told to each player here in
     * their own terms: who is it, the ball, the flags and their captures */
    void notices(Proxy& p)
    {
        auto const& game = p.template subsystem<GameState>();
        seen_t      now{.known = true, .flags = game.flags, .team_scores = game.team_scores};
        bool const  ctf  = game.game_type == GameSetup::game_type_t::ctf;
        if(game.kind == GameState::kind_t::multiplayer)
            for(auto const& player : game.players)
            {
                now.scores[player.player_idx] = player.score;
                if(game.has_ball(player.player_idx))
                    now.holders.insert(player.player_idx);
            }
        auto const before = std::exchange(m_seen, now);
        for(auto const& [idx, score] : now.scores)
        {
            auto const was = before.scores.find(idx);
            if(was != before.scores.end() && score > was->second)
                m_scored_ago[idx] = 0.f;
            else if(auto const at = m_scored_ago.find(idx); at != m_scored_ago.end())
                at->second += m_dt;
        }
        if(!before.known || (!ctf && now.holders == before.holders))
            return;
        for(auto ent : p.template select<PlayerInfo>())
        {
            auto const& info = ent.template get<PlayerInfo>();
            auto const* mine = game.player(info.player_idx);
            if(!info.is_local_seat() || !mine)
                continue;
            auto const say  = [&](std::u16string line) {
                m_feed.push_back({.notice_for = info.player_idx, .notice = std::move(line)});
            };
            auto const ally = [&](u32 idx) {
                auto const* other = game.player(idx);
                return game.teams && other && other->team == mine->team;
            };
            bool const ball = game.flags[GameState::ball].carrier >= 0;
            for(u32 const idx : now.holders)
            {
                /* Their own is on screen as long as they have it */
                if(before.holders.contains(idx) || idx == info.player_idx)
                    continue;
                if(ally(idx))
                    say(ball ? game_text(text_ally_has_ball, "An ally has the ball.")
                             : game_text(text_ally_is_it, "Ally is it!"));
                else
                    say(fill(ball ? game_text(text_has_ball, "%s has the ball.") : game_text(text_is_it, "%s is it."),
                             {shown_name(p, idx)}));
            }
            if(ctf && (mine->team == 0 || mine->team == 1))
                flag_notices(before, now, *mine, say);
        }
    }

    template<typename Say>
    void flag_notices(auto const& before, auto const& now, GameState::player_t const& mine, Say const& say)
    {
        size_t const us = static_cast<size_t>(mine.team), them = 1 - us;
        auto const   tally = [&](game_text_t text, std::string_view fallback) {
            say(fill_numbers(game_text(text, fallback), {now.team_scores[us], now.team_scores[them]}));
        };
        bool const ours   = now.team_scores[us] > before.team_scores[us];
        bool const theirs = now.team_scores[them] > before.team_scores[them];
        if(ours)
        {
            auto const was = before.scores.find(mine.player_idx);
            if(was != before.scores.end() && mine.score > was->second)
                tally(text_you_scored, "You scored %d to %d.");
            else
                tally(text_ally_scored, "Your ally scored %d to %d.");
        }
        if(theirs)
            tally(text_enemy_scored, "Enemy scored %d to %d.");
        for(size_t const t : {us, them})
        {
            auto const &was = before.flags[t], &is = now.flags[t];
            if(is.carrier >= 0 && was.carrier != is.carrier)
            {
                if(t == us)
                    say(game_text(text_enemy_has, "The enemy has your flag."));
                else if(is.carrier != static_cast<i32>(mine.player_idx))
                    say(game_text(text_ally_has, "Your ally has the flag."));
            } else if(was.taken && !is.taken && !(t == us ? theirs : ours))
                say(t == us ? game_text(text_your_returned, "Your flag was returned.")
                            : game_text(text_their_returned, "The enemy's flag was returned."));
        }
    }

    /* The last to die waits, and is told so */
    void odd_man(Proxy& p, u32 victim)
    {
        auto const& game = p.template subsystem<GameState>();
        if(!game.odd_man_out || game.players.size() < 2 || std::exchange(m_odd_man, victim) == victim)
            return;
        m_feed.push_back({.notice_for = victim, .notice = game_text(text_odd_man_out, "You are the odd man out")});
    }

    /* %d filled in order */
    static std::u16string fill_numbers(std::u16string text, std::initializer_list<i32> numbers)
    {
        for(i32 const n : numbers)
            if(auto const at = text.find(u"%d"); at != std::u16string::npos)
                text.replace(at, 2, wide(std::to_string(n)));
        return text;
    }

    /* Where a player stands: a team as winning or losing, anyone else by place */
    std::u16string place_of(GameState const& game, GameState::player_t const& mine) const
    {
        if(game.teams && mine.team >= 0)
        {
            auto const own = game.team_scores[static_cast<size_t>(mine.team & 1)];
            auto const other = game.team_scores[static_cast<size_t>(1 - (mine.team & 1))];
            return own > other   ? game_text(text_winning, "winning")
                   : own < other ? game_text(text_losing, "losing")
                                 : game_text(text_tied, "tied");
        }
        size_t ahead = 0, level = 0;
        for(auto const& other : game.players)
        {
            ahead += other.score > mine.score;
            level += other.score == mine.score && other.player_idx != mine.player_idx;
        }
        if(level + 1 >= game.players.size())
            return game_text(text_even, "even");
        ahead = std::min<size_t>(ahead, 15);
        /* An Xbox map does not have these: they are the game's own */
        constexpr std::array<std::string_view, 8> named{
            "first", "second", "third", "fourth", "fifth", "sixth", "seventh", "eighth"};
        return game_text(static_cast<game_text_t>((level ? text_tied_first : text_first_place) + ahead),
                         fmt::format("{}{} place", level ? "tied for " : "",
                                     ahead < named.size() ? std::string(named[ahead]) : fmt::format("{}th", ahead + 1)));
    }

    /* The game type's line under the weapon panel, as on the Xbox: a race's
     * laps or flags, the time of whoever is in the hill, who is it */
    void standing(Proxy& p, PlayerInfo const& viewer)
    {
        using type_t = GameSetup::game_type_t;
        auto const& game = p.template subsystem<GameState>();
        auto const* mine = game.player(viewer.player_idx);
        if(game.kind != GameState::kind_t::multiplayer || !mine || !m_hudg)
            return;
        std::u16string line;
        if(game.has_ball(viewer.player_idx))
            line = game.flags[GameState::ball].carrier == static_cast<i32>(viewer.player_idx)
                       ? game_text(text_you_have_ball, "You have the ball.")
                       : game_text(text_you_are_it, "You are it!");
        else if(game.game_type == type_t::koth && scoring(viewer.player_idx))
            line = fill_numbers(
                fill(game_text(text_standing_time, "%s (%d seconds)"), {place_of(game, *mine)}),
                {game.teams && mine->team >= 0 ? game.team_scores[static_cast<size_t>(mine->team & 1)] : mine->score});
        else if(game.game_type == type_t::race && game.rally)
            line = fill_numbers(
                fill(mine->score == 1 ? game_text(text_one_flag, "%s 1 flag") : game_text(text_flags, "%s %d flags"),
                     {place_of(game, *mine)}),
                {mine->score});
        else if(game.game_type == type_t::race)
            line = fill_numbers(
                fill(mine->score >= game.laps ? game_text(text_laps_complete, "%s all laps complete")
                                              : game_text(text_lap, "%s lap %d of %d"),
                     {place_of(game, *mine)}),
                {mine->score + 1, game.laps});
        if(line.empty())
            return;
        Vecf4 const color = Vecf4(m_hudg->text_color.y, m_hudg->text_color.z, m_hudg->text_color.w, 1.f);
        m_view->typeset.push_back({
            .runs   = {{utf8::utf16to8(line), color}},
            .at     = {safe_inset.x, safe_inset.y + standing_top},
            .size   = feed_em,
            .shadow = true,
        });
    }

    /* Their score rose within the last second or so */
    bool scoring(u32 player_idx) const
    {
        auto const at = m_scored_ago.find(player_idx);
        return at != m_scored_ago.end() && at->second < 1.2f;
    }
    static constexpr f32 standing_top = 44.f; /* HUD px under the safe inset: below the weapon panel, my pick */

    struct feed_t
    {
        KillFeedEvent                kill;
        std::optional<ChatLineEvent> chat;
        f32                          age{0.f};
        i32                          target_of{-1}; /*!< For this player only: kill.victim is their new target */
        std::optional<u32>           notice_for{};  /*!< For this player only: notice */
        std::u16string               notice{};
    };
    static constexpr f32    feed_seconds = 6.f;   /* a message stays, my pick */
    static constexpr f32    chat_seconds = 12.f;  /* a chat line, longer, my pick */
    static constexpr size_t feed_lines   = 7;
    static constexpr f32    feed_em      = 11.f;  /* HUD units */
    static constexpr f32    feed_descent = 3.f;   /* HUD units under a baseline */
    static constexpr f32    feed_width   = .5f;   /* of the view, past which a line is cut */
    static inline Vecf4 const chat_color{1.f, 1.f, 1.f, 1.f};
    static inline Vecf4 const name_color{1.f, .85f, .4f, 1.f}; /* a speaker with no team, my pick */
    static inline Vecf4 const typing_backing{0.f, 0.f, 0.f, .5f};
    static constexpr f32    feed_input_gap = 4.f; /* HUD px between the feed and the line typed */
    static constexpr f32    feed_line    = 14.f;  /* HUD px */
    static constexpr f32    feed_gap     = 6.f;   /* HUD px over the motion sensor */
    static constexpr f32    feed_bottom  = 110.f; /* HUD px above the bottom, with no sensor seen yet */
    std::map<u32, f32>      m_sensor_top;         /* HUD y of each seat's motion sensor */

    static std::string name_of(Proxy& p, u32 player_idx)
    {
        bool const generic = p.template subsystem<ChatState>().streaming();
        for(auto player : p.template select<PlayerInfo>())
            if(auto const& info = player.template get<PlayerInfo>();
               info.player_idx == player_idx && !info.name.empty() && !generic)
                return std::string(info.name);
        return fmt::format("Player {}", player_idx + 1);
    }

    /* Everyone's score, best first */
    void scoreboard(Proxy& p, GameState const& game, Vecf2 window)
    {
        f32 const scale  = window.y / HudScene::height;
        f32 const centre = window.x * .5f;
        auto&     lines  = p.template subsystem<ScreenText>().lines;
        f32       y      = scoreboard_top;
        /* A shadow under each line keeps it legible over the world */
        auto line = [&](std::string const& text, f32 x, Vecf4 color, f32 align) {
            Vecf2 const at{centre + x * scale, y * scale};
            lines.push_back({
                .text     = wide(text),
                .baseline = at + Vecf2(scale),
                .color    = shadow,
                .align    = align,
            });
            lines.push_back({.text = wide(text), .baseline = at, .color = color, .align = align});
        };
        static constexpr std::array<std::string_view, 2> team_names = {"Red", "Blue"};

        line(std::string(GameState::title(game.game_type, game.teams)), 0.f, heading, .5f);
        y += scoreboard_row;
        if(game.phase == GameState::phase_t::over)
        {
            std::string const who =
                game.winner < 0 ? std::string("Nobody")
                : game.teams    ? std::string(team_names[game.winner % 2]) + " team"
                                : name_of(p, static_cast<u32>(game.winner));
            line(who + " wins", 0.f, highlight, .5f);
            y += scoreboard_row;
        } else if(game.time_left >= 0.f)
        {
            i32 const left = static_cast<i32>(game.time_left);
            line(fmt::format("{}:{:02} left", left / 60, left % 60), 0.f, plain, .5f);
            y += scoreboard_row;
        }
        if(game.teams)
        {
            line(fmt::format("Red {}  -  Blue {}", game.team_scores[0], game.team_scores[1]),
                 0.f, plain, .5f);
            y += scoreboard_row;
        }
        y += scoreboard_row * .5f;
        line("Player", -scoreboard_width, heading, 0.f);
        line("Score", score_column, heading, 1.f);
        line("Kills", kills_column, heading, 1.f);
        line("Deaths", deaths_column, heading, 1.f);
        y += scoreboard_row;

        auto ranked = game.players;
        std::sort(ranked.begin(), ranked.end(), [](auto const& a, auto const& b) {
            return a.score != b.score ? a.score > b.score : a.kills > b.kills;
        });
        for(auto const& player : ranked)
        {
            Vecf4 const color = player.team == 0   ? red
                                : player.team == 1 ? blue
                                                   : plain;
            line(name_of(p, player.player_idx), -scoreboard_width, color, 0.f);
            line(std::to_string(player.score), score_column, color, 1.f);
            line(std::to_string(player.kills), kills_column, color, 1.f);
            line(std::to_string(player.deaths), deaths_column, color, 1.f);
            y += scoreboard_row;
        }
    }

    /* As the Xbox draws it after a game: team totals, then each player's
     * place, name, score, kills, assists and deaths; B quits, A picks the
     * next game. Laid out in 640x480 HUD units, centred on wider screens */
    void carnage_report(Proxy& p, GameState const& game, HudScene& scene, Vecf2 screen, u32 seat)
    {
        using run_t = HudScene::typeset_t::run_t;
        auto&       view  = scene.views.emplace_back(HudScene::view_t{
                   .seat      = seat,
                   .width     = HudScene::height * screen.x / std::max(screen.y, 1.f),
                   .menu_font = true,
        });
        f32 const   left  = (view.width - 640.f) * .5f;
        /* The game's own page, 640x480 of its bitmap, over black; a column
         * free of the title fills what a wider screen has beside it */
        scene.backdrops.push_back({.min = {-1.f, -1.f}, .max = {1.f, 1.f}, .color = {0.f, 0.f, 0.f, 1.f}});
        auto page = [&](f32 from, f32 to, f32 u0, f32 u1) {
            if(to > from && m_report.valid())
                scene.backdrops.push_back({
                    .min    = {from / view.width * 2.f - 1.f, 1.f},
                    .max    = {to / view.width * 2.f - 1.f, -1.f},
                    .bitmap = &m_report,
                    .uv     = Vecf4(u0 / 1024.f, 0.f, u1 / 1024.f, HudScene::height / 512.f),
                });
        };
        page(0.f, left, 2.f, 3.f);
        page(left, left + 639.f, 0.f, 639.f);
        page(left + 639.f, view.width, 620.f, 621.f);
        /* In the menus' font like the original, what it lacks in the typeface */
        auto text = [&](std::string s, f32 x, f32 y, Vecf4 color) {
            if(std::any_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; }))
            {
                view.typeset.push_back({
                    .runs   = {{std::move(s), color}},
                    .at     = {left + x, y},
                    .size   = report_em,
                    .shadow = true,
                });
                return;
            }
            Vecf2 const at(left + x, y - report_ascend);
            view.texts.push_back({.runs = {{.text = wide(s)}}, .at = at + Vecf2(1.f), .color = {0.f, 0.f, 0.f, 1.f}});
            view.texts.push_back({.runs = {{.text = wide(s)}}, .at = at, .color = color});
        };
        auto colour_of = [&](GameState::player_t const& player) {
            if(game.teams && player.team >= 0)
                return player.team == 0 ? red : blue;
            for(auto ent : p.template select<PlayerInfo>())
                if(auto const& info = ent.template get<PlayerInfo>();
                   info.player_idx == player.player_idx && info.color < PlayerProfile::colors.size())
                    return Vecf4(PlayerProfile::colors[info.color].rgb, 1.f);
            return plain;
        };

        f32 y = report_top;
        if(game.teams)
        {
            std::array<i32, 2> order{0, 1};
            if(game.team_scores[1] > game.team_scores[0])
                std::swap(order[0], order[1]);
            for(i32 team : order)
            {
                text(team == 0 ? "Red Team" : "Blue Team", 51.f, y, report_heading);
                text(std::to_string(game.team_scores[static_cast<size_t>(team)]), 205.f, y, report_heading);
                y += report_row;
            }
            y += report_row;
        }
        static constexpr std::array<std::pair<std::string_view, f32>, 6> columns = {{
            {"Place", 51.f}, {"Name", 127.f}, {"Score", 253.f}, {"Kills", 354.f}, {"Assists", 415.f}, {"Deaths", 505.f},
        }};
        for(auto const& [title, x] : columns)
            text(std::string(title), x, y, report_heading);
        y += report_row;
        auto ranked = game.players;
        std::stable_sort(ranked.begin(), ranked.end(), [](auto const& a, auto const& b) {
            return a.score != b.score ? a.score > b.score : a.kills > b.kills;
        });
        static constexpr std::array<std::string_view, 16> places = {
            "1st", "2nd", "3rd", "4th", "5th", "6th", "7th", "8th",
            "9th", "10th", "11th", "12th", "13th", "14th", "15th", "16th"};
        for(size_t i = 0; i < ranked.size() && i < places.size(); i++)
        {
            auto const& player = ranked[i];
            text(std::string(places[i]), 51.f, y, report_place);
            text(name_of(p, player.player_idx), 127.f, y, colour_of(player));
            text(std::to_string(player.score), 253.f, y, plain);
            text(std::to_string(player.kills), 354.f, y, plain);
            text("0", 415.f, y, plain);
            text(std::to_string(player.deaths), 505.f, y, plain);
            y += report_row;
        }
        /* A joined player waits for the host's pick */
        bool const joined = p.template subsystem<NetworkState>().client_state != NetworkState::ClientState::None;
        for(auto const& [x, button, what] : {std::tuple{382.f, 1, "=quit"}, std::tuple{467.f, 0, "=pick game"}})
        {
            if(button == 0 && joined)
                continue;
            if(auto run = button_run(button))
            {
                /* As tall as a line here */
                if(run->icon)
                    run->icon->max = run->icon->min + Vecf2(report_icon);
                view.texts.push_back({.runs = {std::move(*run)}, .at = {left + x, report_keys - report_icon + 11.f}});
            }
            text(what, x + report_icon + 2.f, report_keys, report_heading);
        }
    }
    /* Measured on an Xbox capture, in its 640x480 */
    static constexpr f32 report_top    = 89.f; /* first baseline */
    static constexpr f32 report_row    = 18.f;
    static constexpr f32 report_keys   = 426.f;
    static constexpr f32 report_icon   = 17.f;
    static constexpr f32 report_ascend = 16.f; /* top of a line to its baseline */
    static constexpr f32 report_em     = 18.f;
    static inline Vecf4 const report_heading{.46f, .74f, 1.f, 1.f};
    static inline Vecf4 const report_place{1.f, 1.f, 0.f, 1.f};

    /* In 640x480 HUD units */
    static constexpr f32 scoreboard_top   = 110.f;
    static constexpr f32 scoreboard_row   = 22.f;
    static constexpr f32 scoreboard_width = 210.f; /* names, left of centre */
    static constexpr f32 score_column     = 60.f;  /* right edges */
    static constexpr f32 kills_column     = 135.f;
    static constexpr f32 deaths_column    = 220.f;
    static inline Vecf4 const shadow{0.f, 0.f, 0.f, .8f};
    static inline Vecf4 const heading{.7f, .85f, 1.f, 1.f};
    static inline Vecf4 const highlight{1.f, .9f, .4f, 1.f};
    static inline Vecf4 const plain{1.f, 1.f, 1.f, 1.f};
    static inline Vecf4 const red{1.f, .45f, .4f, 1.f};
    static inline Vecf4 const blue{.45f, .65f, 1.f, 1.f};

    /* What colours a seat's whole view: a damage effect's flash, the glow
     * towards recent hurts, a teleporter's flash. Any game's players */
    void screen_effects(HudScene::view_t& out, PlayerInfo const* info, PlayerCamera const* cam) const
    {
        /* A damage effect's flash, fading: lighten adds its colour,
         * darken dims, the rest lay their colour over */
        if(info && info->damage_flash.left > 0.f && info->damage_flash.duration > 0.f)
        {
            using type_t      = blam::scn::damage_effect::screen_flash_type_t;
            auto const& flash = info->damage_flash;
            f32 const   a     = flash.intensity * flash.left / flash.duration;
            switch(static_cast<type_t>(flash.type))
            {
            case type_t::lighten:
                out.tint += Vecf4(flash.color * a, 0.f);
                break;
            case type_t::darken:
                out.tint = out.tint * (1.f - a) + Vecf4(0.f, 0.f, 0.f, a);
                break;
            default:
                out.tint = out.tint * (1.f - a) + Vecf4(flash.color * a, a);
                break;
            }
        }
        /* Hurts glow towards where they came from, as the sensor turns with the view */
        if(info && cam)
        {
            Vecf3 const look    = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
            Vecf2 const forward = glm::dot(Vecf2(look), Vecf2(look)) > 1e-6f ? glm::normalize(Vecf2(look)) : Vecf2{1.f, 0.f};
            Vecf2 const right{forward.y, -forward.x};
            for(auto const& glow : info->damage_glows)
            {
                if(glow.left <= 0.f)
                    continue;
                Vecf2 const flat = Vecf2(glow.from);
                Vecf2 const dir  = glm::dot(flat, flat) > 1e-6f
                                       ? glm::normalize(Vecf2(glm::dot(flat, right), -glm::dot(flat, forward)))
                                       : Vecf2(0.f);
                out.glows.push_back({dir, glow.strength * glow.left / PlayerInfo::damage_glow_seconds});
            }
        }
        /* A teleporter's white flash, fading */
        if(info && info->teleport_flash > 0.f)
        {
            f32 const a = teleport_flash_peak * info->teleport_flash;
            out.tint    = out.tint * (1.f - a) + Vecf4(a);
        }
    }

    /* The local seats shown, in seat order: only the cutscene's while one plays */
    static std::vector<std::pair<u32, u64>> local_seats(Proxy& p, std::optional<u32> cutscene)
    {
        std::vector<std::pair<u32, u64>> seats;
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = player.components();
            if(!info.is_remote() && cam.is_active() && (!cutscene || info.seat_idx == *cutscene))
                seats.emplace_back(info.seat_idx, player.id());
        }
        std::sort(seats.begin(), seats.end());
        return seats;
    }

    /* One seat's view of the screen: the same split as the world's viewports */
    static Vecf2 view_size(Vecf2 const& screen, size_t seats)
    {
        return seats <= 1 ? screen : seats == 2 ? Vecf2(screen.x, screen.y / 2) : screen / 2.f;
    }

    /* Without a Halo 1 map (Halo 2 and 3 play): no HUD, only what colours each view */
    void bare_views(Proxy& p, HudScene& scene)
    {
        auto* fb = p.template service<comp_app::GraphicsFramebuffer>();
        if(!fb)
            return;
        Vecf2 const screen(fb->size().w, fb->size().h);
        auto const  seats = local_seats(p, std::nullopt);
        Vecf2 const view  = view_size(screen, seats.size());
        for(auto const& [seat, id] : seats)
        {
            HudScene::view_t out{.seat = seat, .width = HudScene::height * view.x / std::max(view.y, 1.f)};
            screen_effects(out, p.template get<PlayerInfo>(id), p.template get<PlayerCamera>(id));
            scene.views.push_back(std::move(out));
        }
    }

    /* ---- Frame ---- */

    void start_restricted(Proxy& p, time_point const& t)
    {
        auto& scene = p.template subsystem<HudScene>();
        scene.views.clear();
        scene.backdrops.clear();
        m_post = &p.template subsystem<PostProcessParameters>();
        m_post->zoom_blurs.clear();
        m_post->visions.clear();

        /* Cutscenes cover it all */
        auto& cinematic = p.template subsystem<CinematicState>();
        f32 const dt    = m_last != time_point{} ? std::chrono::duration<f32>(t - m_last).count() : 0.f;
        m_last          = t;
        m_dt            = dt;
        m_blink_time += dt;
        if(m_feed_queue)
            m_feed_queue->poll();
        if(m_chat_queue)
            m_chat_queue->poll();
        new_targets(p);
        notices(p);
        std::vector<u32> died;
        for(auto const& line : m_feed)
            if(line.age == 0.f && !line.chat && line.target_of < 0 && !line.notice_for)
                died.push_back(line.kill.victim);
        for(u32 const victim : died)
            odd_man(p, victim);
        for(auto& line : m_feed)
            line.age += dt;
        std::erase_if(m_feed, [](feed_t const& line) {
            return line.age > (line.chat ? chat_seconds : feed_seconds);
        });
        while(m_feed.size() > feed_lines)
            m_feed.erase(m_feed.begin());
        cinematic.fade.elapsed += dt;
        cinematic.help.elapsed += dt;
        /* The one a level starts with goes unsaid */
        m_saved_ago += dt;
        u32 const saves = p.template subsystem<GameState>().saves;
        if(u32 const before = std::exchange(m_saves, saves); before != 0 && saves > before)
            m_saved_ago = 0.f;
        if(m_restore_queue)
            m_restore_queue->poll();
        scene.fade = Vecf4(cinematic.fade.color, cinematic.fade.opacity());
        bool const held    = awaits_spawn(p);
        scene.awaits_spawn = held;
        scene.letterbox = glm::clamp(
            scene.letterbox + (cinematic.letterbox || held ? dt : -dt) / letterbox_seconds * letterbox_height,
            0.f,
            letterbox_height);
        if(auto* fb = p.template service<comp_app::GraphicsFramebuffer>(); fb && held)
            spawn_wait(p, scene.letterbox / letterbox_height, Vecf2(fb->size().w, fb->size().h));
        if(auto* fb = p.template service<comp_app::GraphicsFramebuffer>(); fb && cinematic.title)
            title(p, *cinematic.title, dt, Vecf2(fb->size().w, fb->size().h));
        if(auto* fb = p.template service<comp_app::GraphicsFramebuffer>(); fb && cinematic.skippable)
            skip_prompt(p, Vecf2(fb->size().w, fb->size().h));
        if(cinematic.title && cinematic.title->opacity() <= 0.f &&
           cinematic.title->elapsed > cinematic.title->fade_in)
            cinematic.title.reset();
        auto const& files   = p.template subsystem<BlamFiles<halo_version>>();
        auto const& loading = p.template subsystem<LoadingStatus>();
        if(loading.loaded_map != LoadingStatus::loaded)
        {
            if(m_magic)
                unload();
            if(!files.container.map)
                bare_views(p, scene);
            return;
        }
        if(files.container.map->map_type == blam::maptype_t::ui)
            return;
        if(scene.generation != files.load_generation)
            load(files);
        scene.generation = files.load_generation;

        auto* fb = p.template service<comp_app::GraphicsFramebuffer>();
        if(!fb)
            return;

        auto const  seats = local_seats(p, cutscene_seat(p, cinematic.playing));
        Vecf2 const screen(fb->size().w, fb->size().h);
        auto const& game = p.template subsystem<GameState>();
        bool const  asked = std::any_of(seats.begin(), seats.end(), [&p](auto const& seat) {
            auto const* input = p.template get<PlayerInput>(seat.second);
            return input && input->scores;
        });
        /* A finished game: the carnage report, over the whole screen */
        if(game.kind == GameState::kind_t::multiplayer && game.shows_results() && !seats.empty())
        {
            carnage_report(p, game, scene, screen, seats.front().first);
            return;
        }
        if(game.kind == GameState::kind_t::multiplayer && asked)
            scoreboard(p, game, screen);
        Vecf2 const view = view_size(screen, seats.size());

        for(auto const& [seat, id] : seats)
        {
            auto& out = scene.views.emplace_back(HudScene::view_t{
                .seat  = seat,
                .width = HudScene::height * view.x / std::max(view.y, 1.f),
            });
            {
                size_t const k = scene.views.size() - 1;
                Vecf2 const  at = seats.size() <= 1   ? Vecf2(0.f)
                                  : seats.size() == 2 ? Vecf2(0.f, view.y * k)
                                                      : Vecf2(view.x * (k % 2), view.y * (k / 2));
                m_view_px = Vecf3(at, view.y / HudScene::height);
            }
            auto const* info   = p.template get<PlayerInfo>(id);
            auto const* cam    = p.template get<PlayerCamera>(id);
            auto const* net    = p.template get<NetworkInfo>(id);
            auto const* equip  = p.template get<BipedEquipment>(id);
            auto const* status = p.template get<BipedStatus>(id);
            /* Full spectrum vision, fading out over its last second */
            if(info && (info->powerups.vision > 0.f || info->night_vision))
            {
                f32 const strength = info->night_vision ? 1.f : std::min(info->powerups.vision, 1.f);
                out.tint          = vision_tint * strength;
                out.tint_in_masks = info->night_vision;
                m_post->visions.push_back({
                    .view     = view_rect(scene.views.size() - 1, seats.size()),
                    .strength = strength,
                });
            }
            screen_effects(out, info, cam);
            if(!info || !cam || !net || !equip || !status || !cinematic.show_hud ||
               cam->cinematic || !biped_shown(*info, *cam, *net) || !info->mode.physics ||
               status->dead)
            {
                /* Deaths are told while dead too */
                if(info && cam && cinematic.show_hud && !cam->cinematic)
                {
                    m_view  = &out;
                    m_width = out.width;
                    kill_feed(p, *info);
                    if(info->permissions.spectator || cam->spectating)
                        watched(p, *cam, screen);
                    else if(status && status->dead && info->mode.physics &&
                            p.template subsystem<GameState>().kind == GameState::kind_t::multiplayer)
                        prompt(p, u"%a-button Spectate", screen);
                }
                continue;
            }
            m_view      = &out;
            m_width     = out.width;
            m_view_rect = view_rect(scene.views.size() - 1, seats.size());
            m_fov       = glm::radians(cam->camera.fieldOfView);

            size_t const split  = seats.size() > 1 ? 1 : 0;
            m_split             = split != 0;
            auto const   riding = rider_of(p, *info);
            if(auto const* unit = riding.hud ? riding.hud : m_unit_huds[split])
                if(auto hud = unit->template data<unit_hud_interface>(*m_magic);
                   hud.has_value())
                    unit_hud(p, id, *hud.value(), *status);
            m_crosshair = p.template subsystem<CinematicState>().hud_parts.crosshair;
            if(riding.mounted.weapon)
            {
                auto hud = m_index.find(riding.mounted.weapon->hud_interface.tag_id);
                auto s = state_of(riding.mounted, {}, *m_magic);
                s.aimed = equip->aimed;
                weapon_hud(
                    riding.mounted.weapon->hud_interface.valid() && hud != m_index.end() ? &(*hud)
                                                                                        : nullptr,
                    s);
            } else if(auto const* held = riding.armed ? equip->held(files.load_generation) : nullptr)
            {
                auto hud = m_index.find(held->weapon->hud_interface.tag_id);
                auto s  = state_of(*held, equip->weapons[1], *m_magic, equip->zoom);
                s.aimed = equip->aimed;
                weapon_hud(
                    held->weapon->hud_interface.valid() && hud != m_index.end() ? &(*hud)
                                                                                : nullptr,
                    s);
            }
            /* The grenades it would throw */
            if(equip->grenade < equip->equipment.size())
            {
                auto const& carried = equip->equipment[equip->grenade];
                for(auto const& [equipment, hud] : m_grenades)
                    if(carried.equip == equipment)
                        grenade_hud(hud, carried.left);
            }
            messages(p, cinematic, *info, *cam, *equip);
            kill_feed(p, *info);
            aimed_name(p, *equip);
            standing(p, *info);
            nav_points(p, *info, *cam);
            team_chevrons(p, *info, *cam);
        }
        m_view = nullptr;
    }

    /* A tag's data, if it is in the map and of T's class */
    template<typename T>
    T const* data_of(blam::tagref_t const& ref) const
    {
        auto tag = ref.valid() ? m_index.find(ref.tag_id) : m_index.end();
        if(tag == m_index.end() || !(*tag).matches(T::tag_class))
            return nullptr;
        auto data = (*tag).template data<T>(*m_magic);
        return data.has_value() ? data.value() : nullptr;
    }

    /* A tag's data with the magic its pointers need: the map's, or the
     * loc.map blob's for a tag a Custom Edition map only indexes */
    template<typename T>
    std::optional<std::pair<T const*, blam::map_ptr>> located_of(blam::tagref_t const& ref) const
    {
        auto tag = ref.valid() ? m_index.find(ref.tag_id) : m_index.end();
        if(tag == m_index.end() || !(*tag).matches(T::tag_class))
            return std::nullopt;
        if(auto loc = m_index.template localized<T>(*tag); loc)
            return loc;
        auto data = (*tag).template data<T>(*m_magic);
        if(!data.has_value())
            return std::nullopt;
        return std::make_pair(data.value(), *m_magic);
    }

    /* What this map's HUD is drawn from */
    /* The map's HUD tags go with it; load() takes the next map's */
    void unload()
    {
        m_magic           = nullptr;
        m_unit_huds       = {};
        m_digits          = nullptr;
        m_hudg            = nullptr;
        m_messages        = nullptr;
        m_global_messages = nullptr;
        m_grenades.clear();
    }

    void load(BlamFiles<halo_version> const& files)
    {
        m_magic       = &files.container.magic;
        m_index       = blam::tag_index_view<halo_version>(files.container);
        if(files.loc_file)
            m_index.add_atlas(
                blam::atlas_type_t::localization,
                blam::map_ptr(static_cast<semantic::BytesConst>(*files.loc_file)));
        if(files.bitmap_file)
            m_index.add_atlas(
                blam::atlas_type_t::bitmaps,
                blam::map_ptr(static_cast<semantic::BytesConst>(*files.bitmap_file)));
        m_multiplayer = files.container.map->map_type == blam::maptype_t::multiplayer;
        m_report = {};
        if(auto report = m_index.tag_of("ui\\shell\\bitmaps\\postgame_carnage_report"); report.has_value())
            m_report = (*report)->as_ref();
        m_feed.clear();
        m_targets.clear();
        m_seen = {};
        m_scored_ago.clear();
        m_odd_man.reset();
        m_sensor_top.clear();
        m_game_text.clear();
        if(auto text = m_index.tag_of("ui\\multiplayer_game_text"); text.has_value())
            if(auto list = (*text)->template data<blam::ui::unicode_string_list>(*m_magic); list.has_value())
                if(auto strings = list.value()->data.data(*m_magic); strings.has_value())
                    for(auto const& ref : strings.value())
                    {
                        auto s = ref.str(*m_magic);
                        m_game_text.emplace_back(s.has_value() ? std::u16string(s.value()) : std::u16string{});
                    }
        /* Japanese and Korean maps name most of these glyphs by their place in the font */
        for(auto const font_name : {"ui\\large_ui", "ui\\small_ui"})
            if(auto font = m_index.tag_of(font_name); font.has_value())
                if(auto data = (*font)->template data<blam::font>(*m_magic); data.has_value())
                    if(auto chars = data.value()->characters.data(*m_magic); chars.has_value())
                    {
                        bool const by_place = names_glyphs_by_place(chars.value());
                        for(auto& text : m_game_text)
                            for(char16_t& c : text)
                                if(by_place && c >= 0x100 && c < 0xA1 + chars.value().size() && c < 0x3000)
                                    c = static_cast<char16_t>(chars.value()[c - 0xA1].character);
                        if(by_place)
                            break;
                    }
        m_unit_huds   = {};
        m_digits      = nullptr;
        m_grenades.clear();
        m_hudg            = nullptr;
        m_messages        = nullptr;
        m_global_messages = nullptr;
        if(auto const* scenario = files.container.scenario().value_or(nullptr))
            m_messages = data_of<blam::hud_message_text>(scenario->ui_text.hud_text);

        auto globals_tag = m_index.tag_of("globals\\globals");
        if(!globals_tag.has_value())
            return;
        auto globals = (*globals_tag)->template data<blam::globals::globals>(*m_magic);
        if(!globals.has_value())
            return;
        auto const& g = *globals.value();

        if(auto bitmaps = g.interface.data(*m_magic); bitmaps.has_value() && !bitmaps.value().empty())
        {
            m_blip  = bitmaps.value()[0].motion_sensor_blip_bitmap;
            m_sweep = bitmaps.value()[0].motion_sensor_sweep_bitmap;
        }
        if(auto bitmaps = g.interface.data(*m_magic); bitmaps.has_value() && !bitmaps.value().empty())
            if((m_hudg = data_of<blam::hud_globals>(bitmaps.value()[0].hud_globals)))
                if(auto hmt = located_of<blam::hud_message_text>(m_hudg->hud_messages); hmt)
                    std::tie(m_global_messages, m_global_magic) = *hmt;
if(auto bitmaps = g.interface.data(*m_magic); bitmaps.has_value() && !bitmaps.value().empty())
            if(auto digits = m_index.find(bitmaps.value()[0].hud_digits_definition.tag_id);
               bitmaps.value()[0].hud_digits_definition.valid() && digits != m_index.end())
                if(auto d = (*digits).template data<blam::hud_number>(*m_magic); d.has_value())
                    m_digits = d.value();
        if(m_digits)
            if(auto found = m_index.template resource<blam::bitm::header_t>(m_digits->digits_bitmap.tag_id))
            {
                auto const& [tag, header, magic] = *found;
                if(auto seqs = header->sequences.data(magic); seqs.has_value() && !seqs.value().empty())
                    if(auto sprites = seqs.value()[0].sprites.data(magic); sprites.has_value())
                        m_digit_sprites = sprites.value().size() >= 10;
            }

        if(auto grenades = g.grenades.data(*m_magic); grenades.has_value())
            for(auto const& grenade : grenades.value())
            {
                auto eqip = m_index.find(grenade.equipment.tag_id);
                auto hud  = m_index.find(grenade.hud_interface.tag_id);
                if(!grenade.equipment.valid() || eqip == m_index.end())
                    continue;
                auto data = (*eqip).template data<blam::scn::equipment>(*m_magic);
                m_grenades.emplace_back(
                    data.has_value() ? data.value() : nullptr,
                    grenade.hud_interface.valid() && hud != m_index.end() ? &(*hud) : nullptr);
            }

        /* The player's unit: the multiplayer one on multiplayer maps */
        blam::tagref_t unit_ref{};
        if(auto mp = g.multiplayer.data(*m_magic);
           m_multiplayer && mp.has_value() && !mp.value().empty())
            unit_ref = mp.value()[0].unit;
        else if(auto sp = g.player.data(*m_magic); sp.has_value() && !sp.value().empty())
            unit_ref = sp.value()[0].unit;
        auto biped = m_index.find(unit_ref.tag_id);
        if(!unit_ref.valid() || biped == m_index.end())
            return;
        auto unit = (*biped).template data<blam::scn::unit>(*m_magic);
        if(!unit.has_value())
            return;
        auto huds = unit.value()->hud_interfaces.data(*m_magic);
        if(!huds.has_value() || huds.value().empty())
            return;
        /* The first is drawn full screen, the second in split screen */
        for(size_t i = 0; i < m_unit_huds.size(); i++)
        {
            auto const& hud = huds.value()[std::min(i, huds.value().size() - 1)].hud;
            if(auto tag = m_index.find(hud.tag_id); hud.valid() && tag != m_index.end())
                m_unit_huds[i] = &(*tag);
        }
    }

    static constexpr u32 max_child_depth  = 4;
    static constexpr f32 damage_flash_seconds = .5f;
    /* Bars of a letterbox, and how long they take to come in */
    static constexpr f32 letterbox_height  = .125f;
    static constexpr f32 letterbox_seconds = .5f;
    time_point           m_last{};
    f32                  m_dt{0.f};
    static constexpr i32 checkpoint_done = 45; /*!< In the hudg's item messages */
    u32                  m_saves{0};
    f32                  m_saved_ago{std::numeric_limits<f32>::infinity()};
    f32                  m_blink_time{0.f}; /*!< Clock the hud_blink_* flashes beat to */
    std::shared_ptr<GameEventBus::queue_type<KillFeedEvent>> m_feed_queue;
    std::shared_ptr<GameEventBus::queue_type<ChatLineEvent>> m_chat_queue;
    std::shared_ptr<GameEventBus::queue_type<WorldRestoreEvent>> m_restore_queue;
    std::vector<feed_t>                                      m_feed;
    /* The objectives as last looked at */
    struct seen_t
    {
        bool                                     known{false};
        decltype(GameState::flags)               flags{};
        decltype(GameState::team_scores)         team_scores{};
        std::map<u32, i16>                       scores;  /*!< By player */
        std::set<u32>                            holders; /*!< Of the ball, or who is it */
    } m_seen;
    std::map<u32, f32>                                       m_scored_ago; /*!< Seconds, by player */
    std::optional<u32>                                       m_odd_man; /*!< The last to die */
    std::map<u32, i32>                                       m_targets; /*!< By player here: who they were last told to kill */
    std::vector<std::u16string>                              m_game_text;
    blam::tagref_t                                           m_report{}; /*!< The carnage report's page */
    static constexpr f32 low_ammo_fraction = .25f;
    /* 7.5% in from each edge of 640x480 */
    static inline Vecf2 const safe_inset{48.f, 36.f};

    blam::map_ptr const*                 m_magic{nullptr};
    bool                                 m_crosshair{true}; /*!< hud_show_crosshair */
    bool                                 m_split{false};    /*!< Views share the window */
    blam::tag_index_view<halo_version>   m_index;
    bool                                 m_multiplayer{false};
    std::array<blam::tag_t const*, 2>    m_unit_huds{}; /*!< Full, split screen */
    /* Dims the view and lifts it green */
    static inline Vecf4 const vision_tint{.04f, .22f, .06f, .4f};
    static constexpr f32      teleport_flash_peak    = .8f;
    std::map<u64, warning_t> m_warnings; /*!< Per seat */
    blam::hud_number const*              m_digits{nullptr};
    blam::hud_globals const*             m_hudg{nullptr};
    blam::tagref_t                       m_blip{}; /*!< matg's motion sensor blip */
    blam::tagref_t                       m_sweep{}; /*!< and its sweep's glow */
    std::array<sensor_t, 4>              m_sensors{};
    blam::hud_message_text const*        m_messages{nullptr};        /*!< The scenario's */
    blam::hud_message_text const*        m_global_messages{nullptr}; /*!< The hudg's */
    blam::map_ptr                        m_global_magic{};           /*!< What it resolves with */
    bool                                 m_digit_sprites{false};
    /* Each grenade type's equipment, and the HUD that counts it */
    std::vector<std::pair<blam::scn::equipment const*, blam::tag_t const*>> m_grenades;

    HudScene::view_t* m_view{nullptr};
    PostProcessParameters* m_post{nullptr};
    Vecf4                  m_view_rect{0.f, 0.f, 1.f, 1.f}; /*!< m_view's, see view_rect */
    f32                    m_fov{0.f}; /*!< m_view's, radians */
    Vecf3                  m_view_px{0.f, 0.f, 1.f}; /*!< m_view's top left in window pixels, and pixels per unit */
    f32               m_width{640.f};
};

void alloc_hud(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<HudScene>();
    auto& hud         = e.register_subsystem_inplace<HudSystem>();
    hud.m_feed_queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<KillFeedEvent>(
        0, [&hud](GameEvent&, KillFeedEvent* feed) { hud.m_feed.push_back({.kill = *feed}); });
    hud.m_chat_queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<ChatLineEvent>(
        0, [&hud](GameEvent&, ChatLineEvent* line) { hud.m_feed.push_back({.chat = *line}); });
    hud.m_restore_queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<WorldRestoreEvent>(
        0, [&hud](GameEvent&, WorldRestoreEvent*) { hud.m_saved_ago = std::numeric_limits<f32>::infinity(); });
}

void alloc_objective_provider(compo::EntityContainer& e)
{
    auto& hud       = e.subsystem_cast<HudSystem>();
    auto& cinematic = e.subsystem_cast<CinematicState>();
    e.subsystem_cast<UIDataSource>().bind_text(
        "mission_objective_text", [&hud, &cinematic](std::u16string_view text) {
            if(cinematic.objective.empty())
                return std::u16string(text);
            return hud.objective_text(cinematic.objective);
        });
}
