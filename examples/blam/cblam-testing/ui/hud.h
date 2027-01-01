#pragma once

#include <blam/volta/blam_tag_ref.h>
#include <coffee/components/entity_container.h>
#include <coffee/components/subsystem.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <array>
#include <optional>
#include <string>
#include <vector>

/* The HUD of every local seat this frame, rebuilt by HudSystem and drawn by
 * UIRenderer. Each view is 480 units tall and as wide as its viewport's
 * aspect, so corner anchors reach the viewport's edges. */
struct HudScene : compo::SubsystemBase
{
    using type = HudScene;

    using Vecf2 = typing::vector_types::Vecf2;
    using Vecf4 = typing::vector_types::Vecf4;
    using f32   = libc_types::f32;
    using u16   = libc_types::u16;
    using u32   = libc_types::u32;

    static constexpr f32 height = 480.f;

    /* Colours a texel's red, green and blue weigh, added to the sprite's */
    using layers_t = std::array<Vecf4, 3>;

    /* One image, or a sprite on it */
    struct sprite_t
    {
        Vecf2                 min{};
        Vecf2                 max{};
        blam::tagref_t const* bitmap{nullptr};
        u16                   image{0};
        Vecf4                 uv{0.f, 0.f, 1.f, 1.f}; /* left, top, right, bottom */
        Vecf4                 color{1.f};
        /* Meters: texels with alpha up to `fill` take `color`, the rest
         * `empty`; negative for plain sprites */
        f32   fill{-1.f};
        Vecf4 empty{0.f};
        f32   rotation{0.f}; /*!< radians clockwise about its centre */
        /* Halo 2 and 3: the texel's channels are weights and its alpha the
         * coverage; meters have their ramp in blue */
        std::optional<layers_t> layers;
    };

    /* Messages and help text: runs of glyphs with icons between them,
     * laid out by the renderer in the HUD font */
    struct text_t
    {
        struct run_t
        {
            std::u16string          text; /*!< '\n' starts a line */
            std::optional<sprite_t> icon; /*!< after the text, from the line's top */
            f32                     advance{0.f};
        };
        std::vector<run_t> runs;
        Vecf2              at{}; /*!< top-left of the first line */
        Vecf4              color{1.f};
        bool               below{false}; /*!< under the text before it instead */
    };

    /* A line set in a full typeface rather than the HUD font, for text
     * that font lacks the characters of: chat */
    struct typeset_t
    {
        struct run_t
        {
            std::string text; /*!< UTF-8 */
            Vecf4       color{1.f};
        };
        std::vector<run_t> runs;     /*!< One line, each after the last */
        Vecf2       at{};            /*!< start of its baseline */
        f32         size{12.f};      /*!< em, in HUD units */
        f32         max_width{0.f};  /*!< cut short with "..." past this; 0 = none */
        bool        shadow{false};   /*!< a black copy under it, a unit down and right */
        Vecf4       backing{0.f};    /*!< a box behind it, max_width wide; alpha 0 for none */
        bool        centred{false};  /*!< at is the middle of the line, not its start */
    };

    struct view_t
    {
        u32                    seat{0};
        f32                    width{640.f};
        std::vector<sprite_t>  sprites;
        std::vector<text_t>    texts;
        bool                   menu_font{false}; /*!< The texts are in the menus' font */
        std::vector<typeset_t> typeset;
        /* Screen effect masks, under the rest: a texel's brightness is how
         * dark it turns what is behind; its alpha is the scope's blur */
        std::vector<sprite_t> masks;
        /* Over the whole view, under its HUD; premultiplied */
        Vecf4 tint{0.f};
        bool  tint_in_masks{false}; /*!< Only where the masks leave the view clear: a scope's night vision */
        /* Red at the view's edges towards recent hurts, under its HUD */
        struct glow_t
        {
            Vecf2 dir{}; /*!< On screen, y down; zero all round */
            f32   strength{0.f};
        };
        std::vector<glow_t> glows;
    };

    std::vector<view_t> views;

    /* Under every view, in clip space: a full screen page's panels */
    struct backdrop_t
    {
        Vecf2                 min{}, max{};
        Vecf4                 color{1.f};
        blam::tagref_t const* bitmap{nullptr}; /*!< Drawn in place of the colour, top-left at min */
        Vecf4                 uv{0.f, 0.f, 1.f, 1.f};
    };
    std::vector<backdrop_t> backdrops;

    /* Over every view: a cutscene's fade, and its letterbox bars as a
     * fraction of the height each */
    Vecf4 fade{0.f};
    f32   letterbox{0.f};

    /* The map load it was built for; its tag pointers are from that map */
    u32 generation{0};
};

/* Unit, weapon and grenade HUD interfaces for each local seat */
void alloc_hud(compo::EntityContainer& e);
/* The pause menu's objective text box, from hud_set_objective_text */
void alloc_objective_provider(compo::EntityContainer& e);
