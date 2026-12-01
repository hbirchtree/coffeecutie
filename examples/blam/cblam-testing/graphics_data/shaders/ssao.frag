#version 460 core

/* Ambient occlusion of the opaque world, from depth and the normal buffer:
 * the share of a hemisphere of samples around each surface that lies behind
 * what the camera sees there, faded by the fog over it. Red is the open
 * fraction, green 1/(1+distance) for the composite's depth-aware blur */
layout(location=0) in vec2 f_uv;

layout(location=1, binding=0) uniform sampler2D scene_depth;
layout(location=2, binding=1) uniform sampler2D scene_normal;
layout(location=3) uniform mat4 inverse_camera;
layout(location=4) uniform mat4 camera;
layout(location=5) uniform vec3 eye;
/* 1: depth is clip-control 0..1, 0: OpenGL's -1..1 */
layout(location=6) uniform int depth_zero_to_one;
/* Radius in wu, strength */
layout(location=7) uniform vec2 params;

layout(location=0) out vec4 out_ao;

const int   SAMPLES      = 12;
const float GOLDEN_ANGLE = 2.39996323;

vec3 world_at(vec2 uv, float depth)
{
    float z = depth_zero_to_one != 0 ? depth : depth * 2.0 - 1.0;
    vec4  w = inverse_camera * vec4(uv * 2.0 - 1.0, z, 1.0);
    return w.xyz / w.w;
}

vec3 from_octahedral(vec2 e)
{
    e      = e * 2.0 - 1.0;
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if(n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

float hash(vec2 p)
{
    return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453);
}

void main()
{
    /* Positions at full-resolution texel centres: depth belongs there, and
     * off-centre it misplaces sloped surfaces by up to half a texel's slope */
    vec2  size   = vec2(textureSize(scene_depth, 0));
    vec2  at     = (floor(f_uv * size) + 0.5) / size;
    float depth  = texture(scene_depth, at).r;
    vec4  normal = texture(scene_normal, at);
    /* Sky and surfaces without a normal (reversed depth clears to 0) */
    if(depth <= 0.0 || normal.a < 0.5)
    {
        out_ao = vec4(1.0, 0.0, 0.0, 1.0);
        return;
    }

    vec3  P      = world_at(at, depth);
    vec3  N      = from_octahedral(normal.rg);
    float dist   = length(P - eye);
    float radius = params.x;

    vec3 T = normalize(cross(N, abs(N.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0)));
    vec3 B = cross(N, T);

    /* Under a few pixels the samples only find neighbouring texels: skip them */
    vec4  cp   = camera * vec4(P, 1.0);
    vec4  ct   = camera * vec4(P + T * radius, 1.0);
    vec4  cb   = camera * vec4(P + B * radius, 1.0);
    vec2  px   = 0.5 * size;
    float span = max(length((ct.xy / ct.w - cp.xy / cp.w) * px), length((cb.xy / cb.w - cp.xy / cp.w) * px));
    float fade = smoothstep(2.0, 6.0, span);
    if(fade <= 0.0)
    {
        out_ao = vec4(1.0, 1.0 / (1.0 + dist), 0.0, 1.0);
        return;
    }

    float spin     = hash(gl_FragCoord.xy) * 6.2831853;
    float occluded = 0.0;
    for(int i = 0; i < SAMPLES; i++)
    {
        float r   = (float(i) + 0.5) / float(SAMPLES);
        float a   = spin + float(i) * GOLDEN_ANGLE;
        vec3  dir = (T * cos(a) + B * sin(a)) * sqrt(r) + N * sqrt(1.0 - r);
        vec3  S   = P + N * (0.02 * radius) + dir * radius * mix(0.2, 1.0, r * r);

        vec4 clip = camera * vec4(S, 1.0);
        if(clip.w <= 0.0)
            continue;
        vec2 uv = (floor((clip.xy / clip.w * 0.5 + 0.5) * size) + 0.5) / size;
        if(any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
            continue;
        float d = texture(scene_depth, uv).r;
        if(d <= 0.0)
            continue;
        float seen  = length(world_at(uv, d) - eye);
        float range = smoothstep(0.0, 1.0, radius / max(abs(dist - seen), 1e-4));
        occluded += (seen < length(S - eye) - 0.01 * radius ? 1.0 : 0.0) * range;
    }

    /* Fogged surfaces show the fog's colour, not their own occlusion */
    float open = pow(clamp(1.0 - occluded / float(SAMPLES), 0.0, 1.0), params.y);
    open       = mix(1.0, open, normal.b * fade);
    out_ao     = vec4(open, 1.0 / (1.0 + dist), 0.0, 1.0);
}
