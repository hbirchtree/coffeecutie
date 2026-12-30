#version 460 core

/* A blade of grass per instance, standing on terrain whose blend shows grass.
 * The maps are sampled at its root, so it takes the ground's own colour */
layout(location = 0) in vec3 root;
layout(location = 1) in vec4 chance; /* turn, size, tint, share of the blades before it */
layout(location = 2) in vec4 maps;   /* base and detail map, in their atlases */
layout(location = 3) in vec2 light;  /* lightmap */
layout(location = 4) in vec4 layers; /* base, detail, light, GRASS_* */

layout(location = 0) uniform mat4 camera;
layout(location = 1) uniform vec4 eye;    /* and how far grass grows */
layout(location = 2) uniform vec4 blade;  /* rows, height in wu, density, detail map's average mip */
layout(location = 3) uniform vec4 wind;   /* phase in radians, strength */

layout(location = 10, binding = 0) uniform sampler2DArray base_map;
layout(location = 11, binding = 1) uniform sampler2DArray detail_map;
layout(location = 12, binding = 2) uniform sampler2DArray light_map;

layout(location = 0) out vec3 color; /* unlit */
layout(location = 1) out vec3 lit;
layout(location = 2) flat out vec3 ground;

out gl_PerVertex
{
    vec4 gl_Position;
};

const int GRASS_PRIMARY   = 1; /* Grows where the base map's alpha is high, not low */
const int GRASS_MULTIPLY  = 2; /* Detail map functions, else 2x */
const int GRASS_ADD       = 4;
const int GRASS_LIGHT_BGR = 8;

void main()
{
    ivec4 layer = ivec4(layers * 255.0 + 0.5);
    float away  = distance(root, eye.xyz) / eye.w;

    /* Fewer and broader with distance, and none past its end */
    float share = blade.z * mix(1.0, 0.2, smoothstep(0.15, 0.9, away));
    float grown = smoothstep(chance.w, chance.w + 0.08, share) * (1.0 - smoothstep(0.7, 1.0, away));
    vec4  base  = grown > 0.0 ? textureLod(base_map, vec3(maps.xy, layer.x), 0.0) : vec4(0.0);
    float grass = (layer.w & GRASS_PRIMARY) != 0 ? base.a : 1.0 - base.a;
    /* Thins out where the blend turns to rock or sand */
    float edge = 0.45 + 0.35 * fract(chance.z * 7.0 + chance.y);
    grown *= smoothstep(edge, edge + 0.2, grass);
    ground = root;
    if(grown <= 0.0)
    {
        color       = vec3(0.0);
        lit         = vec3(0.0);
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float t      = float(gl_VertexID / 2) / blade.x;
    float height = blade.y * mix(0.55, 1.3, chance.y) * grown;
    float turn   = chance.x * 6.2831853;
    vec2  facing = vec2(cos(turn), sin(turn));
    vec2  side   = vec2(-facing.y, facing.x);
    /* Never quite edge-on */
    vec2  look   = normalize(root.xy - eye.xy + vec2(1e-4)).yx * vec2(-1.0, 1.0);
    side = normalize(side + look * (dot(side, look) < 0.0 ? -0.6 : 0.6));

    const vec2 along = vec2(0.8, 0.6);
    float gust = 0.5 + 0.5 * sin(wind.x * 13.0 - dot(root.xy, along) * 0.8 + sin(root.x * 0.35) * 1.5);
    float sway = 0.25 + 0.6 * gust + 0.12 * sin(wind.x * 71.0 + turn);
    vec2  bend = facing * mix(0.25, 0.7, fract(chance.z * 5.0)) + along * sway * 0.55 * wind.y;
    float over = length(bend);

    float width = blade.y * 0.045 / sqrt(max(share, 0.05)) * (1.0 - t * t);
    vec3  at    = root;
    at.xy += bend * height * t * t;
    at.z  += height * (t - 0.35 * min(over, 1.3) * t * t);
    at.xy += side * width * ((gl_VertexID & 1) == 0 ? -1.0 : 1.0);
    gl_Position = camera * vec4(at, 1.0);

    vec3 detail = textureLod(detail_map, vec3(maps.zw, layer.y), blade.w).rgb;
    vec3 under = (layer.w & GRASS_MULTIPLY) != 0 ? base.rgb * detail
        : (layer.w & GRASS_ADD) != 0              ? base.rgb + detail * 2.0 - 1.0
                                                  : base.rgb * detail * 2.0;
    lit = textureLod(light_map, vec3(light, layer.z), 0.0).rgb;
    if((layer.w & GRASS_LIGHT_BGR) != 0)
        lit = lit.bgr;
    /* Dark between the blades, light through the tips; some blades are dry */
    vec3 tint = mix(vec3(0.9, 1.0, 0.8), vec3(1.25, 1.1, 0.7), chance.z * chance.z);
    color = under * mix(0.6, 2.0, t) * mix(vec3(1.0), tint, t);
}
