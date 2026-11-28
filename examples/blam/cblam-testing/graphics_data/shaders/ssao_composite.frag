#version 460 core

/* Half-resolution ambient occlusion blurred over 4x4 texels, weighing out
 * taps at other depths, multiplied into the scene by the blend */
layout(location=0) in vec2 f_uv;

layout(location=1, binding=0) uniform sampler2D ao_map;
/* 1 / the AO texture's size */
layout(location=2) uniform vec2 ao_texel;

layout(location=0) out vec4 out_color;

void main()
{
    vec2  centre = texture(ao_map, f_uv).rg;
    float sum    = 0.0;
    float total  = 0.0;
    for(int y = -2; y < 2; y++)
        for(int x = -2; x < 2; x++)
        {
            vec2  tap = texture(ao_map, f_uv + (vec2(x, y) + 0.5) * ao_texel).rg;
            float w   = 1.0 / (1e-3 + abs(tap.g - centre.g) / max(centre.g * 0.02, 1e-5));
            sum += tap.r * w;
            total += w;
        }
    float ao  = total > 0.0 ? sum / total : 1.0;
    out_color = vec4(vec3(ao), 1.0);
}
