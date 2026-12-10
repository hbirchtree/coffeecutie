#version 460 core
/* A particle's base map by its tint and alpha */
layout(location=0) in vec2 f_texcoord;
layout(location=1) in vec4 f_color;

layout(location=0) out vec4 out_color;

layout(location=5) uniform float exposure;
layout(location=6) uniform float diffuse_curve;
layout(location=7, binding=1) uniform sampler2D diffuse;
/* Palettized: the base map's value indexes the palette; the alpha map shapes the billboard */
layout(location=11) uniform int palettized;
layout(location=12, binding=2) uniform sampler2D palette;
layout(location=13, binding=3) uniform sampler2D alpha_map;
/* The base map's sprite on its sheet: left, right, top, bottom */
layout(location=14) uniform vec4 sprite;
/* Multiplied over what is behind, white where it is clear; 2 doubles it, grey neutral */
layout(location=15) uniform int multiply;

void main()
{
    vec4 base = texture(diffuse, vec2(mix(sprite.x, sprite.y, f_texcoord.x), mix(sprite.z, sprite.w, f_texcoord.y)));
    if(palettized != 0)
    {
        /* Mono maps hold the shape in red, alpha-only ones in alpha */
        vec4 shape = texture(alpha_map, f_texcoord);
        base       = texture(palette, vec2(base.r, 0.5)) * vec4(1.0, 1.0, 1.0, min(shape.r, shape.a));
    }
    vec3 color = pow(max(base.rgb, vec3(0.0)), vec3(diffuse_curve)) * f_color.rgb * exposure;
    if(multiply != 0)
        out_color = vec4(mix(vec3(1.0), float(multiply) * pow(max(base.rgb, vec3(0.0)), vec3(diffuse_curve)) * f_color.rgb, base.a * f_color.a), 1.0);
    else
        out_color = vec4(color, base.a * f_color.a);
}
