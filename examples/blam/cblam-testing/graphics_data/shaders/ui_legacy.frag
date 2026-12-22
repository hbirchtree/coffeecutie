#version 100

/* ES2 counterpart of ui.frag: one texture per draw, its format a uniform.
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
uniform float     format;      /* texture_source >> 24 */
uniform float     la_textures; /* 1: two-channel images are luminance-alpha */

const float TEX_R8    = 5.0;
const float TEX_RG8   = 6.0;
const float TEX_RGBA4 = 7.0;
const float TEX_RGBA8 = 8.0;
/* Xbox luminance/alpha formats, kept in the R8 bucket */
const float TEX_A8    = 9.0;
const float TEX_Y8    = 10.0;
const float TEX_AY8   = 11.0;
const float TEX_A8Y8  = 12.0;
const float TEX_FONT  = 15.0;

/* frag_params.z: the quad's mode, see ui_legacy.vert */
bool is_mode(float m)
{
    return abs(frag_params.z - m) < 0.5;
}

/* 1 where the uniform format is f: per draw, so no branch per pixel */
float is_format(float f)
{
    return 1.0 - step(0.5, abs(format - f));
}

vec4 sample_color()
{
    vec4  t      = texture2D(source, frag_tex);
    float second = mix(t.g, t.a, la_textures);
    float none   = 1.0 - step(0.5, format);
    float rgba4  = is_format(TEX_RGBA4);
    float rgba8  = is_format(TEX_RGBA8);
    float r8     = is_format(TEX_R8);
    float rg8    = is_format(TEX_RG8);
    float a8     = is_format(TEX_A8);
    float y8     = is_format(TEX_Y8);
    float ay8    = is_format(TEX_AY8);
    float a8y8   = is_format(TEX_A8Y8);
    float font   = is_format(TEX_FONT);
    float other  = 1.0 - (none + rgba4 + rgba8 + r8 + rg8 + a8 + y8 + ay8 + a8y8 + font);
    /* A4R4G4B4 reads as (A, R, G, B), A8R8G8B8 bytes are B, G, R, A */
    return vec4(1.0, 0.0, 1.0, 0.0) * none + t.gbar * rgba4 + t.bgra * rgba8 +
           vec4(t.r, 0.0, 0.0, 1.0) * r8 + vec4(t.r, second, 0.0, 1.0) * rg8 +
           vec4(1.0, 1.0, 1.0, t.r) * a8 + vec4(t.rrr, 1.0) * y8 + t.rrrr * ay8 +
           vec4(t.rrr, second) * a8y8 + vec4(frag_color.rgb, t.r * frag_color.a) * font +
           t * other;
}

void main()
{
    vec4 background = sample_color();
    vec4 color      = frag_color;
    if(is_mode(1.0))
        gl_FragColor = vec4(color.rgb, 1.0) * (color.a * frag_tex.y);
    else if(is_mode(2.0))
        gl_FragColor = color;
    else if(abs(format - TEX_FONT) < 0.5)
        gl_FragColor = background;
    /* Lit where the texel's alpha ramp is under the fill; the shape is in
     * its color channels */
    else if(is_mode(3.0))
    {
        vec4  tint  = background.a <= frag_params.y ? color : frag_empty;
        float shape = max(background.r, max(background.g, background.b));
        gl_FragColor = tint * shape;
    }
    /* HUD: bitmaps carry their coverage in the color channels, and a
     * color's alpha is how much of what is behind it hides; none adds on */
    else if(is_mode(4.0))
    {
        /* A8 keeps its coverage in alpha alone */
        vec3 cover = abs(format - TEX_A8) < 0.5 ? vec3(background.a) : background.rgb;
        gl_FragColor = vec4(color.rgb * cover, color.a * background.a);
    }
    /* Screen effect masks: grey halves what is behind, white blacks it out */
    else if(is_mode(5.0))
        gl_FragColor = vec4(0.0, 0.0, 0.0, max(background.r, max(background.g, background.b)));
    else if(is_mode(6.0))
        gl_FragColor = vec4(color.rgb * background.rgb, background.a * color.a);
    else
        gl_FragColor = vec4(color.rgb * background.rgb, background.a);
}
