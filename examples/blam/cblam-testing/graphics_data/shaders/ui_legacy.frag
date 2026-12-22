#version 100

/* ES2 counterpart of ui.frag: one texture per draw. FORMAT (texture_source >> 24)
 * and MODE (the quad flags, see ui.cpp) are constants of each program, as
 * branching per pixel cost the SGX530 more than the whole world.
 * highp where offered: Adreno 4xx fails to link this at mediump, without a log */
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#define TEXCOORD_PRECISION highp
#else
precision mediump float;
#define TEXCOORD_PRECISION mediump
#endif

varying TEXCOORD_PRECISION vec2 frag_tex;
varying vec4 frag_color;
varying vec4 frag_params;
varying vec4 frag_empty;

uniform sampler2D source;
uniform float     la_textures; /* 1: two-channel images are luminance-alpha */

#ifndef FORMAT
#define FORMAT 0
#endif
#ifndef MODE
#define MODE 0
#endif

/* FORMAT values: none 0, R8 5, RG8 6, RGBA4 7, RGBA8 8, and the Xbox
 * luminance/alpha formats kept in the R8 bucket: A8 9, Y8 10, AY8 11,
 * A8Y8 12; font 15 */
vec4 sample_color()
{
#if FORMAT == 0
    return vec4(1.0, 0.0, 1.0, 0.0);
#else
    vec4  t      = texture2D(source, frag_tex);
    float second = mix(t.g, t.a, la_textures);
    /* A4R4G4B4 reads as (A, R, G, B), A8R8G8B8 bytes are B, G, R, A */
#if FORMAT == 7
    return t.gbar;
#elif FORMAT == 8
    return t.bgra;
#elif FORMAT == 5
    return vec4(t.r, 0.0, 0.0, 1.0);
#elif FORMAT == 6
    return vec4(t.r, second, 0.0, 1.0);
#elif FORMAT == 9
    return vec4(1.0, 1.0, 1.0, t.r);
#elif FORMAT == 10
    return vec4(t.rrr, 1.0);
#elif FORMAT == 11
    return t.rrrr;
#elif FORMAT == 12
    return vec4(t.rrr, second);
#elif FORMAT == 15
    return vec4(frag_color.rgb, t.r * frag_color.a);
#else
    return t;
#endif
#endif
}

void main()
{
    vec4 background = sample_color();
    vec4 color      = frag_color;
#if MODE == 1
    gl_FragColor = vec4(color.rgb, 1.0) * (color.a * frag_tex.y);
#elif MODE == 2
    gl_FragColor = color;
#elif FORMAT == 15
    gl_FragColor = background;
#elif MODE == 3
    /* Lit where the texel's alpha ramp is under the fill; the shape is in
     * its color channels */
    vec4  tint   = background.a <= frag_params.y ? color : frag_empty;
    float shape  = max(background.r, max(background.g, background.b));
    gl_FragColor = tint * shape;
#elif MODE == 4
    /* HUD: bitmaps carry their coverage in the color channels, and a
     * color's alpha is how much of what is behind it hides; none adds on.
     * A8 keeps its coverage in alpha alone */
#if FORMAT == 9
    vec3 cover = vec3(background.a);
#else
    vec3 cover = background.rgb;
#endif
    gl_FragColor = vec4(color.rgb * cover, color.a * background.a);
#elif MODE == 5
    /* Screen effect masks: grey halves what is behind, white blacks it out */
    gl_FragColor = vec4(0.0, 0.0, 0.0, max(background.r, max(background.g, background.b)));
#elif MODE == 6
    gl_FragColor = vec4(color.rgb * background.rgb, background.a * color.a);
#else
    gl_FragColor = vec4(color.rgb * background.rgb, background.a);
#endif
}
