#version 100
precision highp float;
precision highp sampler2D;
varying vec2 in_tex;

// Sampling
uniform sampler2D source;
uniform vec2 offset;
uniform vec2 scale;

// Post-processing
uniform float gamma;
uniform float exposure;
uniform vec4  tint;
/* 0 shows the scene as rendered, without the Reinhard curve */
uniform int   tonemap;
uniform float hdr_headroom; /* past 1.0 on an scRGB surface; 0 for SDR */
uniform float hdr_highlights; /* how far near-white brightens toward the headroom */
uniform int   hdr_test;     /* steps from 0.5 to the headroom along the bottom */

uniform int mode;
// 1: Halo 3's final_composite_base.hlsl curve, linear in, the 360's
// piecewise linear gamma out
uniform int tone_curve;
// RGB-defocus/chromatic aberration
// It's only uniform
uniform vec4 rgb_comp_defocus;
// Simulated gaussian blur
uniform vec2 blur_distance;
// Scopes' radial blur: each view's min and size, and how much of the way to
// its centre it smears where its mask is opaque
uniform sampler2D zoom_mask;
uniform vec4      zoom_views[4];
uniform vec4      zoom_spans;
uniform vec4      zoom_masks[4]; /* per view, where the mask lies from its top left, and its size */
uniform int       zoom_count;
// Night vision: each view's min and size, and how strong it is there
uniform vec4 vision_views[4];
uniform vec4 vision_strengths;
uniform int  vision_count;

// Bloom over the world, and how much of it
uniform sampler2D bloom;
uniform float     bloom_strength;

// FXAA: one texel of the source, 0 for off
uniform vec2 fxaa_texel;

// Into 0..1 and back, so that one bright texel does not outweigh the rest
vec3 fxaa_squeeze(vec2 uv)
{
    vec3 c = max(texture2D(source, uv).rgb, vec3(0.0));
    return c / (c + vec3(1.0));
}

float fxaa_luma(vec3 c)
{
    return sqrt(dot(c, vec3(0.299, 0.587, 0.114)));
}

// Blurs along an edge, found by the brightness of the corners around a texel
vec4 fxaa_sample()
{
    vec2  uv  = offset + in_tex * scale;
    vec3  mid = fxaa_squeeze(uv);
    float m   = fxaa_luma(mid);
    float nw  = fxaa_luma(fxaa_squeeze(uv + fxaa_texel * vec2(-1.0, -1.0)));
    float ne  = fxaa_luma(fxaa_squeeze(uv + fxaa_texel * vec2(1.0, -1.0)));
    float sw  = fxaa_luma(fxaa_squeeze(uv + fxaa_texel * vec2(-1.0, 1.0)));
    float se  = fxaa_luma(fxaa_squeeze(uv + fxaa_texel * vec2(1.0, 1.0)));
    float lo  = min(m, min(min(nw, ne), min(sw, se)));
    float hi  = max(m, max(max(nw, ne), max(sw, se)));
    if(hi - lo > max(0.03, hi * 0.1))
    {
        vec2  dir    = vec2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
        float reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
        dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8.0, 8.0) * fxaa_texel;
        vec3  near   = 0.5 * (fxaa_squeeze(uv - dir / 6.0) + fxaa_squeeze(uv + dir / 6.0));
        vec3  far    = 0.5 * near + 0.25 * (fxaa_squeeze(uv - dir * 0.5) + fxaa_squeeze(uv + dir * 0.5));
        float l      = fxaa_luma(far);
        mid          = l < lo || l > hi ? near : far;
    }
    return vec4(mid / max(vec3(1.0) - mid, vec3(1e-4)), texture2D(source, uv).a) * tint;
}

// Creates chromatic aberration
vec4 rgb_defocus()
{
    vec4 color = texture2D(source, offset + in_tex * scale).rrra;
    color.g = texture2D(source, offset + (in_tex + rgb_comp_defocus.xy) * scale).g;
    color.b = texture2D(source, offset + (in_tex + rgb_comp_defocus.zw) * scale).b;
    return color;
}

vec4 box_blur_sample()
{
    vec4 color = vec4(0);
    color += texture2D(source, offset + in_tex * scale + vec2(-blur_distance.x, blur_distance.y)) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2(-blur_distance.x, 0.0            )) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2(-blur_distance.x,-blur_distance.y)) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2(             0.0, blur_distance.y)) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2(             0.0, 0.0            )) * 0.36;
    color += texture2D(source, offset + in_tex * scale + vec2(             0.0,-blur_distance.y)) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2( blur_distance.x, blur_distance.y)) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2( blur_distance.x, 0.0            )) * 0.08;
    color += texture2D(source, offset + in_tex * scale + vec2( blur_distance.x,-blur_distance.y)) * 0.08;
    return color;
}

vec4 gaussian_blur_sample()
{
    const float sigma       = 1.0; // in taps
    const float inv_2_sigma = 1.0 / (2.0 * sigma * sigma);

    vec2  base  = offset + in_tex * scale;
    vec4  color = vec4(0.0);
    float total = 0.0;

    for(int y = -3; y <= 3; y++)
    {
        float fy = float(y);
        float wy = exp(-fy * fy * inv_2_sigma);
        for(int x = -3; x <= 3; x++)
        {
            float fx = float(x);
            float w  = wy * exp(-fx * fx * inv_2_sigma);
            color += texture2D(source, base + blur_distance * vec2(fx, fy)) * w;
            total += w;
        }
    }

    return color / total;
}

// The 360's gamma render target encoding: slopes 4, 2, 1 and 1/2
vec3 pwl_gamma(vec3 x)
{
    return mix(
        mix(x * 4.0, 0.25 + (x - 0.0625) * 2.0, step(0.0625, x)),
        mix(0.375 + (x - 0.125), 0.75 + (x - 0.5) * 0.5, step(0.5, x)),
        step(0.125, x));
}

vec4 zoom_blur(vec4 color)
{
    vec2 uv = offset + in_tex * scale;
    for(int i = 0; i < 4; i++)
    {
        if(i >= zoom_count)
            break;
        vec4 view  = zoom_views[i];
        vec2 local = (uv - view.xy) / view.zw;
        if(local.x < 0.0 || local.y < 0.0 || local.x > 1.0 || local.y > 1.0)
            continue;
        // The mask's first row is the view's top
        vec4  mask  = zoom_masks[i];
        vec2  at    = (vec2(local.x, 1.0 - local.y) - mask.xy) / mask.zw;
        float reach = zoom_spans[i] * texture2D(zoom_mask, at).r;
        if(reach <= 0.0)
            return color;
        vec2 centre = view.xy + view.zw * 0.5;
        vec4 sum    = color;
        for(int t = 1; t < 12; t++)
            sum += texture2D(source, mix(uv, centre, reach * float(t) / 11.0)) * tint;
        return sum / 12.0;
    }
    return color;
}

// On the displayed picture: darks lifted, then an S-curve for contrast
vec4 night_vision(vec4 color)
{
    vec2 uv = offset + in_tex * scale;
    for(int i = 0; i < 4; i++)
    {
        if(i >= vision_count)
            break;
        vec4 view  = vision_views[i];
        vec2 local = (uv - view.xy) / view.zw;
        if(local.x < 0.0 || local.y < 0.0 || local.x > 1.0 || local.y > 1.0)
            continue;
        float s   = vision_strengths[i];
        vec3  x   = clamp(color.rgb, 0.0, 1.0);
        vec3  lit = 1.0 - pow(1.0 - x, vec3(1.0 + 1.5 * s));
        color.rgb = mix(color.rgb, smoothstep(0.0, 1.0, lit), s);
        return color;
    }
    return color;
}

vec4 plain_sample()
{
    return texture2D(source, offset + in_tex * scale).rgba * tint;
}

void main()
{
    vec4 color =
        fxaa_texel.x > 0.0
        ? fxaa_sample()
        : mode == 2
        ? rgb_defocus()
        : mode == 1
          ? gaussian_blur_sample()
          : plain_sample();
    if(bloom_strength > 0.0)
        color.rgb += bloom_strength * texture2D(bloom, offset + in_tex * scale).rgb;
    if(zoom_count > 0)
        color = zoom_blur(color);
    if(tone_curve == 1)
    {
        vec3 x    = clamp(color.rgb, vec3(0.0), vec3(1.4938016));
        color.rgb = pwl_gamma(clamp((1.0041494 - 0.15 * x * x) * x, 0.0, 1.0));
    } else
    {
        if(tonemap != 0)
            color.rgb = color.rgb / (color.rgb + vec3(1.0));
        color.rgb = pow(exposure * color.rgb, vec3(1.0 / gamma));
        if(vision_count > 0)
            color = night_vision(color);
        if(hdr_headroom > 0.0)
        {
            /* scRGB keeps sRGB's encoding past 1.0: near-white brightens by
             * luminance toward the headroom, so hues hold; below the knee the
             * SDR picture stays */
            const float knee = 0.75;
            vec3  c      = max(color.rgb, vec3(0.0));
            float l      = dot(c, vec3(0.2126, 0.7152, 0.0722));
            float t      = clamp((l - knee) / (1.0 - knee), 0.0, 1.0);
            float target = max(l * (1.0 + (hdr_headroom - 1.0) * hdr_highlights * t * t), l);
            color.rgb    = min(c * (target / max(l, 1e-4)), vec3(hdr_headroom));
        }
    }
    if(hdr_test != 0 && in_tex.y < 0.06)
        color.rgb = vec3(mix(0.5, max(hdr_headroom, 1.0), floor(in_tex.x * 8.0) / 7.0));
    gl_FragColor = color;
}
