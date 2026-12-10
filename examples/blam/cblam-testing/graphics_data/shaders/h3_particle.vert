#version 460 core
/* Particle quads, six vertices an instance, built from the vertex index;
 * no vertex attributes */
layout(location=0) out vec2 f_texcoord;
layout(location=1) out vec4 f_color;
/* Its sprite on the sheet (left, right, top, bottom), and alpha black point */
layout(location=2) flat out vec4 f_sprite;
layout(location=3) flat out float f_black_point;
/* On screen, which way the base map's +u and +v run across the quad (distortion) */
layout(location=4) flat out vec4 f_screen_axes;

layout(location=0) uniform mat4 camera;
layout(location=1) uniform vec3 right;
layout(location=2) uniform vec3 up;
layout(location=3) uniform int first_instance;
/* Four texels a particle: position and size, colour, velocity and rotation,
 * sprite pick (0..1) and alpha black point */
layout(location=4, binding=0) uniform sampler2D instances;
layout(location=8) uniform vec3 eye;
/* particles::billboard_t: 2 along its travel, 3 across it, 4 upright, 5 flat;
 * 7 a decal's clipped triangles, a record a vertex */
layout(location=9) uniform int billboard;
/* Lengthening along its travel per unit of speed */
layout(location=10) uniform float stretch;
/* The look's sprites on its sheet; none draws the whole map */
layout(location=16) uniform int sprite_count;
layout(location=17) uniform vec4 sprites[16]; /* 17-32 */
layout(location=36) uniform vec2 screen;

const vec2 corners[6] = vec2[6](
    vec2(-0.5, -0.5), vec2(0.5, -0.5), vec2(0.5, 0.5),
    vec2(-0.5, -0.5), vec2(0.5, 0.5), vec2(-0.5, 0.5));

vec4 instance_texel(int i)
{
    int width = textureSize(instances, 0).x;
    return texelFetch(instances, ivec2(i % width, i / width), 0);
}

void pick_sprite(vec4 extra)
{
    int k         = clamp(int(extra.x * float(sprite_count)), 0, max(sprite_count - 1, 0));
    f_sprite      = sprite_count > 0 ? sprites[k] : vec4(0.0, 1.0, 0.0, 1.0);
    f_black_point = extra.y;
}

void main()
{
    if(billboard == 7)
    {
        int j       = (first_instance + gl_VertexID) * 4;
        pick_sprite(instance_texel(j + 3));
        vec2 uv     = instance_texel(j + 2).xy;
        f_texcoord  = vec2(uv.x, 1.0 - uv.y);
        f_color     = instance_texel(j + 1);
        f_screen_axes = vec4(1.0, 0.0, 0.0, 1.0);
        gl_Position = camera * vec4(instance_texel(j).xyz, 1.0);
        return;
    }
    int  i      = (first_instance + gl_InstanceID) * 4;
    pick_sprite(instance_texel(i + 3));
    vec4 at     = instance_texel(i);
    vec4 color  = instance_texel(i + 1);
    vec4 motion = instance_texel(i + 2);
    float speed = length(motion.xyz);
    vec3 travel = motion.xyz / max(speed, 1e-6);
    vec3 view   = normalize(at.xyz - eye);
    vec2 k      = corners[gl_VertexID % 6];

    vec3 u = right, v = up;
    float length_v = at.w;
    if(billboard == 2)
    {
        /* Along its travel as seen, as wide as its size */
        vec3 along = travel - view * dot(travel, view);
        v = dot(along, along) > 1e-8 ? normalize(along) : up;
        u = normalize(cross(v, view));
        length_v = at.w + speed * stretch;
    } else if(billboard == 3)
    {
        vec3 helper = abs(travel.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
        u = normalize(cross(travel, helper));
        v = cross(travel, u);
    } else if(billboard == 4)
    {
        vec3 flat_right = vec3(right.xy, 0.0);
        u = dot(flat_right, flat_right) > 1e-8 ? normalize(flat_right) : right;
        v = vec3(0.0, 0.0, 1.0);
    } else if(billboard == 5)
    {
        u = vec3(1.0, 0.0, 0.0);
        v = vec3(0.0, 1.0, 0.0);
    }
    float turn = billboard == 2 ? 0.0 : motion.w;
    vec2  q    = vec2(k.x * cos(turn) - k.y * sin(turn), k.x * sin(turn) + k.y * cos(turn));
    f_texcoord = vec2(k.x + 0.5, 0.5 - k.y);
    f_color    = color;
    gl_Position = camera * vec4(at.xyz + u * q.x * at.w + v * q.y * length_v, 1.0);

    /* The quad's turned axes: texcoord u runs along k.x, v against k.y */
    vec3 along_u = u * cos(turn) + v * sin(turn);
    vec3 along_v = -(v * cos(turn) - u * sin(turn));
    vec4 c0      = camera * vec4(at.xyz, 1.0);
    vec4 cu      = camera * vec4(at.xyz + along_u * at.w * 0.1, 1.0);
    vec4 cv      = camera * vec4(at.xyz + along_v * at.w * 0.1, 1.0);
    vec2 su      = (cu.xy / cu.w - c0.xy / c0.w) * screen;
    vec2 sv      = (cv.xy / cv.w - c0.xy / c0.w) * screen;
    f_screen_axes = vec4(length(su) > 1e-6 ? normalize(su) : vec2(1.0, 0.0),
                         length(sv) > 1e-6 ? normalize(sv) : vec2(0.0, 1.0));
}
