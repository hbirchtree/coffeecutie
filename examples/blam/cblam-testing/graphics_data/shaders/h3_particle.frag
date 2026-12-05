#version 460 core
/* A particle's base map by its tint and alpha */
layout(location=0) in vec2 f_texcoord;
layout(location=1) in vec4 f_color;

layout(location=0) out vec4 out_color;

layout(location=5) uniform float exposure;
layout(location=6) uniform float diffuse_curve;
layout(location=7, binding=1) uniform sampler2D diffuse;

void main()
{
    vec4 base = texture(diffuse, f_texcoord);
    vec3 color = pow(max(base.rgb, vec3(0.0)), vec3(diffuse_curve)) * f_color.rgb * exposure;
    out_color = vec4(color, base.a * f_color.a);
}
