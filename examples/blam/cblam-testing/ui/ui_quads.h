#pragma once

#include <coffee/components/subsystem.h>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <vector>

/*! The menus' finished quads, for a renderer other than UIRenderer's own to draw */
struct UIQuads : compo::SubsystemBase
{
    using type  = UIQuads;
    using u32   = libc_types::u32;
    using Vecf2 = typing::vector_types::Vecf2;
    using Vecf4 = typing::vector_types::Vecf4;

    /* Six to a quad */
    struct vertex_t
    {
        Vecf2 position;
        Vecf2 tex_coord;
    };

    struct instance_vertex_t
    {
        Vecf4                        color;
        Vecf4                        tex_scale_offset{};
        typing::vector_types::Vecui4 texture_source{};
        /* x: draw_flags_t; meters: y the empty color as RGBA8, z the fill */
        u32 extra[4] = {};
    };

    enum draw_flags_t : u32
    {
        use_alpha = 0x1, /* the color's alpha fades the texel */
        meter     = 0x2,
        solid     = 0x4, /* the color alone */
        premultiplied = 0x8, /* the texel's color is its coverage, and the
                              * color's alpha how much it covers */
        darken = 0x10, /* the texel's brightness is how dark what is behind turns */
        clear_of = 0x40, /* the color where the texel is dark: a tint inside a mask */
        glow = 0x80, /* solid, its alpha scaled by the vertices' second texture coordinate */
        plasma = 0x20, /* Xbox: noise veins over the texel; y the noise's layer, z/w its atlas rect as halves,
                        * bits 16+ of x the time */
    };

    static constexpr u32 font_source = 15u; /* TEX_FONT, over the font's atlas_layer */

    struct range_t
    {
        typing::vector_types::Matf3 matrix; /*!< Into clip space */
        u32                         offset;
        u32                         count;
    };

    std::vector<vertex_t>          vertices;
    std::vector<instance_vertex_t> quads;
    std::vector<range_t>           ranges;
    u32                            generation{0}; /*!< BitmapCache's, which its images are of */
};
