#version 460 core
/* A particle's base map by its tint and alpha */
layout(location=0) in vec2 f_texcoord;
layout(location=1) in vec4 f_color;
layout(location=2) flat in vec4 f_sprite;
layout(location=3) flat in float f_black_point;
layout(location=4) flat in vec4 f_screen_axes;

layout(location=0) out vec4 out_color;

layout(location=5) uniform float exposure;
layout(location=6) uniform float diffuse_curve;
layout(location=7, binding=1) uniform sampler2D diffuse;
/* Palettized: the base map's value indexes the palette; the alpha map shapes the billboard */
layout(location=11) uniform int palettized;
layout(location=12, binding=2) uniform sampler2D palette;
layout(location=13, binding=3) uniform sampler2D alpha_map;
/* Multiplied over what is behind, white where it is clear; 2 doubles it, grey neutral */
layout(location=15) uniform int multiply;
/* Above 0: the base map's red and green shift the opaque scene behind it, in hundredths of the screen */
layout(location=34) uniform float distortion;
layout(location=35, binding=4) uniform sampler2D scene;
layout(location=36) uniform vec2 screen;

void main()
{
    if(distortion > 0.0)
    {
        vec4  bend   = texture(diffuse, vec2(mix(f_sprite.x, f_sprite.y, f_texcoord.x), mix(f_sprite.z, f_sprite.w, f_texcoord.y)));
        float amount = clamp((bend.a - f_black_point) / max(1.0 - f_black_point, 1e-3), 0.0, 1.0) * f_color.a;
        /* The map's offsets lie across the quad: turned onto the screen, kept to its aspect */
        vec2  across = bend.rg * 2.0 - 1.0;
        vec2  pixels = (f_screen_axes.xy * across.x + f_screen_axes.zw * across.y) * min(screen.x, screen.y);
        vec2  shift  = pixels / screen * distortion * 0.01 * amount;
        out_color    = vec4(texture(scene, gl_FragCoord.xy / screen + shift).rgb, amount);
        return;
    }
    vec4 base = texture(diffuse, vec2(mix(f_sprite.x, f_sprite.y, f_texcoord.x), mix(f_sprite.z, f_sprite.w, f_texcoord.y)));
    if(palettized != 0)
    {
        /* Mono maps hold the shape in red, alpha-only ones in alpha */
        vec4 shape = texture(alpha_map, f_texcoord);
        base       = texture(palette, vec2(base.r, 0.5)) * vec4(1.0, 1.0, 1.0, min(shape.r, shape.a));
    }
    /* Alpha at or below the black point is clear, the rest stretched to 1 */
    base.a = clamp((base.a - f_black_point) / max(1.0 - f_black_point, 1e-3), 0.0, 1.0);
    vec3 color = pow(max(base.rgb, vec3(0.0)), vec3(diffuse_curve)) * f_color.rgb * exposure;
    if(multiply != 0)
        out_color = vec4(mix(vec3(1.0), float(multiply) * pow(max(base.rgb, vec3(0.0)), vec3(diffuse_curve)) * f_color.rgb, base.a * f_color.a), 1.0);
    else
        out_color = vec4(color, base.a * f_color.a);
}
