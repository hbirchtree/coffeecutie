#version 460 core
/* Camera-facing particle quads, six vertices an instance, built from the
 * vertex index; no vertex attributes */
layout(location=0) out vec2 f_texcoord;
layout(location=1) out vec4 f_color;

layout(location=0) uniform mat4 camera;
layout(location=1) uniform vec3 right;
layout(location=2) uniform vec3 up;
layout(location=3) uniform int first_instance;
/* Three texels a particle: position and size, colour, rotation */
layout(location=4, binding=0) uniform sampler2D instances;

const vec2 corners[6] = vec2[6](
    vec2(-0.5, -0.5), vec2(0.5, -0.5), vec2(0.5, 0.5),
    vec2(-0.5, -0.5), vec2(0.5, 0.5), vec2(-0.5, 0.5));

vec4 instance_texel(int i)
{
    int width = textureSize(instances, 0).x;
    return texelFetch(instances, ivec2(i % width, i / width), 0);
}

void main()
{
    int  i     = (first_instance + gl_InstanceID) * 3;
    vec4 at    = instance_texel(i);
    vec4 color = instance_texel(i + 1);
    float turn = instance_texel(i + 2).x;
    vec2 k     = corners[gl_VertexID % 6];
    vec2 q     = vec2(k.x * cos(turn) - k.y * sin(turn), k.x * sin(turn) + k.y * cos(turn)) * at.w;
    f_texcoord = vec2(k.x + 0.5, 0.5 - k.y);
    f_color    = color;
    gl_Position = camera * vec4(at.xyz + right * q.x + up * q.y, 1.0);
}
